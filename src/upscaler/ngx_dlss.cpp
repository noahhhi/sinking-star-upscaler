#include "ngx_dlss.h"
#include "core/logger.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <windows.h>

namespace fs = std::filesystem;

namespace ss {

namespace {

constexpr int      kNgxSdkVersion       = 0x0000015;
constexpr uint32_t kNgxResultSuccess    = 0x1u;
constexpr int      kNgxFeatureDLSS      = 1;
constexpr int      kNgxEngineCustom     = 0;
constexpr const char* kGenericProjectId = "24480451-f00d-face-1304-0308dabad187";

// Verified MSVC reversed-overload vtable for NVSDK_NGX_Parameter in _nvngx.dll (RTX 5090 D live verified)
struct NgxParameterVtbl {
    void     (__cdecl* SetVoidPointer)  (void* self, const char* name, void* val);               // [0]
    void     (__cdecl* SetD3d12Resource)(void* self, const char* name, ID3D12Resource* val);     // [1]
    void     (__cdecl* SetD3d11Resource)(void* self, const char* name, void* val);               // [2]
    void     (__cdecl* SetI)            (void* self, const char* name, int val);                 // [3]
    void     (__cdecl* SetUI)           (void* self, const char* name, unsigned int val);        // [4]
    void     (__cdecl* SetD)            (void* self, const char* name, double val);              // [5]
    void     (__cdecl* SetF)            (void* self, const char* name, float val);               // [6]
    void     (__cdecl* SetULL)          (void* self, const char* name, unsigned long long val);  // [7]

    uint32_t (__cdecl* GetVoidPointer)  (const void* self, const char* name, void** out);               // [8]
    uint32_t (__cdecl* GetD3d12Resource)(const void* self, const char* name, ID3D12Resource** out);     // [9]
    uint32_t (__cdecl* GetD3d11Resource)(const void* self, const char* name, void** out);               // [10]
    uint32_t (__cdecl* GetI)            (const void* self, const char* name, int* out);                 // [11]
    uint32_t (__cdecl* GetUI)           (const void* self, const char* name, unsigned int* out);        // [12]
    uint32_t (__cdecl* GetD)            (const void* self, const char* name, double* out);              // [13]
    uint32_t (__cdecl* GetF)            (const void* self, const char* name, float* out);               // [14]
    uint32_t (__cdecl* GetULL)          (const void* self, const char* name, unsigned long long* out);  // [15]

    void     (__cdecl* Reset)           (void* self);                                                   // [16]
};

struct NgxParameterABI {
    const NgxParameterVtbl* vtbl;

    void Set(const char* k, void* v)               { vtbl->SetVoidPointer(this, k, v); }
    void Set(const char* k, ID3D12Resource* v)     { vtbl->SetD3d12Resource(this, k, v); }
    void Set(const char* k, int v)                 { vtbl->SetI(this, k, v); }
    void Set(const char* k, unsigned int v)        { vtbl->SetUI(this, k, v); }
    void Set(const char* k, double v)              { vtbl->SetD(this, k, v); }
    void Set(const char* k, float v)               { vtbl->SetF(this, k, v); }
    void Set(const char* k, unsigned long long v)  { vtbl->SetULL(this, k, v); }

    uint32_t Get(const char* k, int* v) const      { return vtbl->GetI(this, k, v); }
    uint32_t Get(const char* k, unsigned int* v) const { return vtbl->GetUI(this, k, v); }
    void Reset()                                   { vtbl->Reset(this); }
};

struct NgxHandle { unsigned int Id; };

// Verified _nvngx.dll PE export signatures (InSDKVersion BEFORE InFeatureInfo; 2-arg Shutdown1)
using PFN_InitProjectID  = uint32_t(__cdecl*)(const char*, int, const char*, const wchar_t*, ID3D12Device*, int, const void*);
using PFN_GetCapParams   = uint32_t(__cdecl*)(NgxParameterABI**);
using PFN_AllocParams    = uint32_t(__cdecl*)(NgxParameterABI**);
using PFN_DestroyParams  = uint32_t(__cdecl*)(NgxParameterABI*);
using PFN_CreateFeature  = uint32_t(__cdecl*)(ID3D12GraphicsCommandList*, int, NgxParameterABI*, NgxHandle**);
using PFN_EvalFeature    = uint32_t(__cdecl*)(ID3D12GraphicsCommandList*, const NgxHandle*, const NgxParameterABI*, void*);
using PFN_ReleaseFeature = uint32_t(__cdecl*)(NgxHandle*);
using PFN_Shutdown1      = uint32_t(__cdecl*)(ID3D12Device*, unsigned int*);

PFN_InitProjectID  pfnInitProjectID  = nullptr;
PFN_GetCapParams   pfnGetCapParams   = nullptr;
PFN_AllocParams    pfnAllocParams    = nullptr;
PFN_DestroyParams  pfnDestroyParams  = nullptr;
PFN_CreateFeature  pfnCreateFeature  = nullptr;
PFN_EvalFeature    pfnEvalFeature    = nullptr;
PFN_ReleaseFeature pfnReleaseFeature = nullptr;
PFN_Shutdown1      pfnShutdown1      = nullptr;

std::wstring QueryRegistryStr(HKEY root, const wchar_t* subkey, const wchar_t* valueName) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) return L"";
    wchar_t buf[1024] = {};
    DWORD sz = sizeof(buf);
    DWORD type = 0;
    std::wstring res;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        res = buf;
    }
    RegCloseKey(hKey);
    return res;
}

std::wstring FindNvngxDllPath() {
    std::wstring p = QueryRegistryStr(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath");
    if (!p.empty()) {
        fs::path fp = fs::path(p) / L"_nvngx.dll";
        if (fs::exists(fp)) return fp.wstring();
        if (fs::exists(p) && fs::is_regular_file(p)) return p;
    }
    p = QueryRegistryStr(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath");
    if (!p.empty()) {
        fs::path fp = fs::path(p) / L"_nvngx.dll";
        if (fs::exists(fp)) return fp.wstring();
    }
    return L"";
}

unsigned int PresetStrToEnum(const std::string& preset) {
    if (preset == "E" || preset == "e") return 5u;
    if (preset == "F" || preset == "f") return 6u;
    if (preset == "J" || preset == "j") return 10u;
    if (preset == "K" || preset == "k") return 11u;
    if (preset == "L" || preset == "l") return 12u;
    if (preset == "M" || preset == "m") return 13u;
    if (preset == "latest" || preset == "LATEST") return 0x00FFFFFFu;
    if (preset == "default" || preset == "DEFAULT") return 0u;
    return 11u; // Default to K (1st-gen Transformer stability baseline)
}

int SelectPerfQualityValue(uint32_t renderW, uint32_t outputW) {
    if (outputW == 0 || renderW >= outputW) return 5; // DLAA
    float ratio = float(renderW) / float(outputW);
    if (ratio >= 0.63f) return 2; // MaxQuality (66.7%)
    if (ratio >= 0.55f) return 1; // Balanced (58%)
    if (ratio >= 0.45f) return 0; // MaxPerf (50%)
    return 3;                     // UltraPerformance (33%)
}

} // namespace

bool NgxDlss::Init(ID3D12Device* device) {
    if (initialized_ || !device) return available_;
    device_ = device;

    std::wstring dllPath = FindNvngxDllPath();
    if (dllPath.empty()) {
        SS_LOG_WARN("NgxDlss: _nvngx.dll not found via registry");
        return false;
    }

    ngx_mod_ = LoadLibraryW(dllPath.c_str());
    if (!ngx_mod_) {
        SS_LOG_ERR("NgxDlss: LoadLibraryW failed for _nvngx.dll err=%lu", GetLastError());
        return false;
    }

    pfnInitProjectID  = reinterpret_cast<PFN_InitProjectID>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_Init_ProjectID"));
    pfnGetCapParams   = reinterpret_cast<PFN_GetCapParams>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
    pfnAllocParams    = reinterpret_cast<PFN_AllocParams>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_AllocateParameters"));
    pfnDestroyParams  = reinterpret_cast<PFN_DestroyParams>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_DestroyParameters"));
    pfnCreateFeature  = reinterpret_cast<PFN_CreateFeature>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_CreateFeature"));
    pfnEvalFeature    = reinterpret_cast<PFN_EvalFeature>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_EvaluateFeature"));
    pfnReleaseFeature = reinterpret_cast<PFN_ReleaseFeature>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_ReleaseFeature"));
    pfnShutdown1      = reinterpret_cast<PFN_Shutdown1>(GetProcAddress(ngx_mod_, "NVSDK_NGX_D3D12_Shutdown1"));

    if (!pfnInitProjectID || !pfnGetCapParams || !pfnAllocParams || !pfnCreateFeature || !pfnEvalFeature) {
        SS_LOG_ERR("NgxDlss: missing required _nvngx.dll exports");
        return false;
    }

    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring ngxDataDir = std::wstring(tempDir) + L"SinkingStarNGX";
    CreateDirectoryW(ngxDataDir.c_str(), nullptr);

    uint32_t res = pfnInitProjectID(
        kGenericProjectId, kNgxEngineCustom, "1.0.0",
        ngxDataDir.c_str(), device_, kNgxSdkVersion, nullptr);
    if (res != kNgxResultSuccess) {
        SS_LOG_ERR("NgxDlss: NVSDK_NGX_D3D12_Init_ProjectID failed res=0x%08X", res);
        return false;
    }

    NgxParameterABI* caps = nullptr;
    res = pfnGetCapParams(&caps);
    if (res != kNgxResultSuccess || !caps) {
        SS_LOG_ERR("NgxDlss: GetCapabilityParameters failed res=0x%08X", res);
        return false;
    }
    cap_params_ = caps;

    int ssAvail = 0;
    caps->Get("SuperSampling.Available", &ssAvail);
    unsigned int needsUpdate = 0;
    caps->Get("SuperSampling.NeedsUpdatedDriver", &needsUpdate);

    NgxParameterABI* evalP = nullptr;
    if (pfnAllocParams(&evalP) != kNgxResultSuccess || !evalP) {
        SS_LOG_ERR("NgxDlss: AllocateParameters failed");
        return false;
    }
    eval_params_ = evalP;

    initialized_ = true;
    available_ = (ssAvail != 0);
    version_str_ = "DLSS 4.5 (NGX Driver OTA)";
    SS_LOG_INFO("NgxDlss initialized: SuperSampling.Available=%d NeedsUpdatedDriver=%u", ssAvail, needsUpdate);
    return available_;
}

void NgxDlss::ReleaseFeature() {
    if (feature_handle_ && pfnReleaseFeature) {
        pfnReleaseFeature(static_cast<NgxHandle*>(feature_handle_));
        feature_handle_ = nullptr;
    }
    cur_render_w_ = cur_render_h_ = cur_output_w_ = cur_output_h_ = 0;
}

void NgxDlss::Shutdown() {
    ReleaseFeature();
    if (eval_params_ && pfnDestroyParams) {
        pfnDestroyParams(static_cast<NgxParameterABI*>(eval_params_));
        eval_params_ = nullptr;
    }
    if (cap_params_ && pfnDestroyParams) {
        pfnDestroyParams(static_cast<NgxParameterABI*>(cap_params_));
        cap_params_ = nullptr;
    }
    if (initialized_ && pfnShutdown1 && device_) {
        unsigned int rem = 0;
        pfnShutdown1(device_, &rem);
        initialized_ = false;
    }
    available_ = false;
}

bool NgxDlss::EnsureFeature(
    ID3D12GraphicsCommandList* cmdList,
    uint32_t renderW, uint32_t renderH,
    uint32_t outputW, uint32_t outputH,
    const std::string& preset,
    bool autoExposure)
{
    if (!available_ || !cmdList || !eval_params_) return false;
    if (feature_handle_ &&
        cur_render_w_ == renderW && cur_render_h_ == renderH &&
        cur_output_w_ == outputW && cur_output_h_ == outputH &&
        cur_preset_ == preset && cur_auto_exp_ == autoExposure) {
        return true;
    }

    ReleaseFeature();

    auto* p = static_cast<NgxParameterABI*>(eval_params_);
    p->Reset();

    int pqVal = SelectPerfQualityValue(renderW, outputW);
    unsigned int presetVal = PresetStrToEnum(preset);

    // Hint Transformer preset for ALL quality tiers before CreateFeature
    p->Set("DLSS.Hint.Render.Preset.DLAA",             presetVal);
    p->Set("DLSS.Hint.Render.Preset.Quality",          presetVal);
    p->Set("DLSS.Hint.Render.Preset.Balanced",         presetVal);
    p->Set("DLSS.Hint.Render.Preset.Performance",      presetVal);
    p->Set("DLSS.Hint.Render.Preset.UltraPerformance", presetVal);
    p->Set("DLSS.Hint.Render.Preset.UltraQuality",     presetVal);

    int createFlags = (1 << 0) | // IsHDR (pre-tonemap linear HDR)
                      (1 << 1) | // MVLowRes (render-resolution MVs)
                      (1 << 3);  // DepthInverted (Reversed-Z [1..0])
    if (autoExposure) {
        createFlags |= (1 << 6); // AutoExposure
    }

    p->Set("CreationNodeMask", 1u);
    p->Set("VisibilityNodeMask", 1u);
    p->Set("Width", renderW);
    p->Set("Height", renderH);
    p->Set("OutWidth", outputW);
    p->Set("OutHeight", outputH);
    p->Set("PerfQualityValue", pqVal);
    p->Set("DLSS.Feature.Create.Flags", createFlags);
    p->Set("DLSS.Enable.Output.Subrects", 0);

    NgxHandle* handle = nullptr;
    uint32_t res = pfnCreateFeature(cmdList, kNgxFeatureDLSS, p, &handle);
    if (res != kNgxResultSuccess || !handle) {
        SS_LOG_ERR("NgxDlss: CreateFeature(%ux%u -> %ux%u, pq=%d, preset=%s[%u], flags=0x%x) FAILED res=0x%08X",
            renderW, renderH, outputW, outputH, pqVal, preset.c_str(), presetVal, createFlags, res);
        return false;
    }

    feature_handle_ = handle;
    cur_render_w_ = renderW;
    cur_render_h_ = renderH;
    cur_output_w_ = outputW;
    cur_output_h_ = outputH;
    cur_preset_ = preset;
    cur_auto_exp_ = autoExposure;
    version_str_ = "DLSS 4.5 Preset " + preset;
    SS_LOG_INFO("NgxDlss: CreateFeature OK (%ux%u -> %ux%u, pq=%d, preset=%s[%u], autoExp=%d)",
        renderW, renderH, outputW, outputH, pqVal, preset.c_str(), presetVal, autoExposure ? 1 : 0);
    return true;
}

bool NgxDlss::Evaluate(ID3D12GraphicsCommandList* cmdList, const DlssEvalParams& ep) {
    if (!available_ || !feature_handle_ || !eval_params_ || !cmdList) return false;
    auto* p = static_cast<NgxParameterABI*>(eval_params_);

    p->Set("Color", ep.color);
    p->Set("Output", ep.output);
    p->Set("Depth", ep.depth);
    p->Set("MotionVectors", ep.motion_vectors);
    if (ep.reactive_mask) {
        p->Set("DLSS.Input.Bias.Current.Color.Mask", ep.reactive_mask);
    } else {
        p->Set("DLSS.Input.Bias.Current.Color.Mask", static_cast<ID3D12Resource*>(nullptr));
    }
    if (ep.exposure_tex) {
        p->Set("ExposureTexture", ep.exposure_tex);
    } else {
        p->Set("ExposureTexture", static_cast<ID3D12Resource*>(nullptr));
    }

    p->Set("Jitter.Offset.X", ep.jitter_x);
    p->Set("Jitter.Offset.Y", ep.jitter_y);
    p->Set("MV.Scale.X", ep.mv_scale_x);
    p->Set("MV.Scale.Y", ep.mv_scale_y);
    p->Set("Reset", ep.reset ? 1 : 0);
    p->Set("DLSS.Render.Subrect.Dimensions.Width", ep.render_w);
    p->Set("DLSS.Render.Subrect.Dimensions.Height", ep.render_h);
    p->Set("DLSS.Input.Color.Subrect.Base.X", 0u);
    p->Set("DLSS.Input.Color.Subrect.Base.Y", 0u);
    p->Set("DLSS.Input.Depth.Subrect.Base.X", 0u);
    p->Set("DLSS.Input.Depth.Subrect.Base.Y", 0u);
    p->Set("DLSS.Input.MV.Subrect.Base.X", 0u);
    p->Set("DLSS.Input.MV.Subrect.Base.Y", 0u);
    p->Set("DLSS.Output.Subrect.Base.X", 0u);
    p->Set("DLSS.Output.Subrect.Base.Y", 0u);
    p->Set("DLSS.Pre.Exposure", ep.pre_exposure);
    p->Set("DLSS.Exposure.Scale", 1.0f);
    p->Set("FrameTimeDeltaInMsec", ep.frame_time_ms);

    uint32_t res = pfnEvalFeature(cmdList, static_cast<const NgxHandle*>(feature_handle_), p, nullptr);
    if (res != kNgxResultSuccess) {
        SS_LOG_ERR("NgxDlss: EvaluateFeature failed res=0x%08X", res);
        return false;
    }
    return true;
}

} // namespace ss
