#include "ffx_fsr.h"
#include "core/config.h"
#include "core/logger.h"

#include <fsr4/ffx_api_compat.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <vector>
#include <windows.h>

namespace fs = std::filesystem;

namespace ss {

namespace {

using PfnFfxConfigure      = ffxReturnCode_t(__cdecl*)(ffxContext*, const ffxConfigureDescHeader*);
using PfnFfxCreateContext  = ffxReturnCode_t(__cdecl*)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
using PfnFfxDestroyContext = ffxReturnCode_t(__cdecl*)(ffxContext*, const ffxAllocationCallbacks*);
using PfnFfxDispatch       = ffxReturnCode_t(__cdecl*)(ffxContext*, const ffxDispatchDescHeader*);
using PfnFfxQuery          = ffxReturnCode_t(__cdecl*)(ffxContext*, ffxQueryDescHeader*);

PfnFfxCreateContext  pfnFfxCreateContext  = nullptr;
PfnFfxDestroyContext pfnFfxDestroyContext = nullptr;
PfnFfxDispatch       pfnFfxDispatch       = nullptr;
PfnFfxQuery          pfnFfxQuery          = nullptr;

uint32_t DxgiToFfxFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32_FLOAT:       return FFX_API_SURFACE_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R11G11B10_FLOAT:    return FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
        case DXGI_FORMAT_R16G16_FLOAT:       return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:          return FFX_API_SURFACE_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_FLOAT:          return FFX_API_SURFACE_FORMAT_R16_FLOAT;
        case DXGI_FORMAT_R8_UNORM:           return FFX_API_SURFACE_FORMAT_R8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM:     return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:return FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB;
        default:                             return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

FfxApiResource MakeFfxResource(ID3D12Resource* res, uint32_t ffxState) {
    FfxApiResource out = {};
    if (!res) return out;
    D3D12_RESOURCE_DESC d = res->GetDesc();
    out.resource = res;
    out.state = ffxState;
    out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    out.description.format = DxgiToFfxFormat(d.Format);
    out.description.width = static_cast<uint32_t>(d.Width);
    out.description.height = d.Height;
    out.description.depth = d.DepthOrArraySize;
    out.description.mipCount = d.MipLevels;
    out.description.flags = 0u;
    out.description.usage = (ffxState == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS) ? (1u << 1) : 0u;
    return out;
}

std::wstring FindFfxDllPath() {
    // 1. Check explicit environment variable override
    wchar_t envBuf[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableW(L"SINKING_STAR_FFX_DLL", envBuf, MAX_PATH);
    if (len > 0 && len < MAX_PATH && fs::exists(envBuf)) return envBuf;

    // 2. Check explicit INI [Upscaler] ffx_dll_path
    {
        auto& st = State();
        std::lock_guard<std::mutex> lock(st.mtx);
        if (!st.startup_ini.ffx_dll_path.empty()) {
            const std::string& p8 = st.startup_ini.ffx_dll_path;
            int wlen = MultiByteToWideChar(CP_UTF8, 0, p8.c_str(), -1, nullptr, 0);
            if (wlen > 1) {
                std::wstring wp(static_cast<size_t>(wlen - 1), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, p8.c_str(), -1, wp.data(), wlen);
                if (fs::exists(wp)) return wp;
            }
        }
    }

    // 3. Check next to dxgi.dll (self module directory)
    if (HMODULE selfMod = State().self_module) {
        wchar_t modPath[MAX_PATH] = {};
        if (GetModuleFileNameW(selfMod, modPath, MAX_PATH) > 0) {
            fs::path baseDir = fs::path(modPath).parent_path();
            const wchar_t* names[] = {
                L"amd_fidelityfx_upscaler_dx12.dll",
                L"amd_fidelityfx_dx12.dll",
            };
            for (const auto* nm : names) {
                fs::path p = baseDir / nm;
                if (fs::exists(p)) return p.wstring();
            }
        }
    }

    // 4. Check next to game exe
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        fs::path exeDir = fs::path(exePath).parent_path();
        const wchar_t* names[] = {
            L"amd_fidelityfx_upscaler_dx12.dll",
            L"amd_fidelityfx_dx12.dll",
        };
        for (const auto* nm : names) {
            fs::path p = exeDir / nm;
            if (fs::exists(p)) return p.wstring();
        }
    }

    return L"";
}

} // namespace

bool FfxFsr::Init(ID3D12Device* device) {
    if (ffx_mod_ || !device) return (fsr31_ver_id_ != 0 || fsr4_ver_id_ != 0);
    device_ = device;

    std::wstring dllPath = FindFfxDllPath();
    if (dllPath.empty()) {
        SS_LOG_WARN("FfxFsr: amd_fidelityfx_upscaler_dx12.dll not found");
        return false;
    }

    ffx_mod_ = LoadLibraryW(dllPath.c_str());
    if (!ffx_mod_) {
        SS_LOG_ERR("FfxFsr: LoadLibraryW failed err=%lu", GetLastError());
        return false;
    }

    pfnFfxCreateContext  = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(ffx_mod_, "ffxCreateContext"));
    pfnFfxDestroyContext = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(ffx_mod_, "ffxDestroyContext"));
    pfnFfxDispatch       = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(ffx_mod_, "ffxDispatch"));
    pfnFfxQuery          = reinterpret_cast<PfnFfxQuery>(GetProcAddress(ffx_mod_, "ffxQuery"));

    if (!pfnFfxCreateContext || !pfnFfxDispatch || !pfnFfxQuery || !pfnFfxDestroyContext) {
        SS_LOG_ERR("FfxFsr: missing FFX API v2 exports");
        return false;
    }

    uint64_t count = 0;
    ffxQueryDescGetVersions qv = {};
    qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qv.device = device_;
    qv.outputCount = &count;

    if (pfnFfxQuery(nullptr, &qv.header) != FFX_API_RETURN_OK || count == 0) {
        SS_LOG_ERR("FfxFsr: ffxQuery(GET_VERSIONS) count query failed");
        return false;
    }

    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    qv.versionIds = ids.data();
    qv.versionNames = names.data();
    if (pfnFfxQuery(nullptr, &qv.header) != FFX_API_RETURN_OK) {
        SS_LOG_ERR("FfxFsr: ffxQuery(GET_VERSIONS) list query failed");
        return false;
    }

    for (uint64_t i = 0; i < count; ++i) {
        std::string nm = names[i] ? names[i] : "";
        SS_LOG_INFO("FfxFsr provider[%llu]: id=0x%016llx name='%s'",
            (unsigned long long)i, (unsigned long long)ids[i], nm.c_str());
        if (nm.rfind("4.", 0) == 0 && fsr4_ver_id_ == 0) {
            fsr4_ver_id_ = ids[i];
            fsr4_ver_name_ = nm;
        } else if (nm.rfind("3.1", 0) == 0 && fsr31_ver_id_ == 0) {
            fsr31_ver_id_ = ids[i];
            fsr31_ver_name_ = nm;
        }
    }

    return (fsr31_ver_id_ != 0 || fsr4_ver_id_ != 0);
}

void FfxFsr::DestroyContext() {
    if (context_ && pfnFfxDestroyContext) {
        pfnFfxDestroyContext(&context_, nullptr);
        context_ = nullptr;
    }
    cur_max_rw_ = cur_max_rh_ = cur_out_w_ = cur_out_h_ = 0;
}

void FfxFsr::Shutdown() {
    DestroyContext();
}

bool FfxFsr::EnsureContext(
    bool wantFsr4,
    uint32_t maxRenderW, uint32_t maxRenderH,
    uint32_t outputW, uint32_t outputH,
    bool autoExposure)
{
    uint64_t verId = wantFsr4 ? fsr4_ver_id_ : fsr31_ver_id_;
    if (verId == 0 || !device_ || !pfnFfxCreateContext) return false;

    if (context_ &&
        cur_is_fsr4_ == wantFsr4 &&
        cur_max_rw_ == maxRenderW && cur_max_rh_ == maxRenderH &&
        cur_out_w_ == outputW && cur_out_h_ == outputH &&
        cur_auto_exp_ == autoExposure) {
        return true;
    }

    DestroyContext();

    ffxOverrideVersion ov = {};
    ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    ov.versionId = verId;

    ffxCreateBackendDX12Desc backend = {};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.header.pNext = &ov.header;
    backend.device = device_;

    ffxCreateContextDescUpscale up = {};
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    up.header.pNext = &backend.header;
    up.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    if (autoExposure) {
        up.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    }
    up.maxRenderSize = { maxRenderW, maxRenderH };
    up.maxUpscaleSize = { outputW, outputH };

    ffxReturnCode_t rc = pfnFfxCreateContext(&context_, &up.header, nullptr);
    if (rc != FFX_API_RETURN_OK || !context_) {
        SS_LOG_ERR("FfxFsr: ffxCreateContext(fsr4=%d, %ux%u->%ux%u) FAILED rc=%d",
            wantFsr4 ? 1 : 0, maxRenderW, maxRenderH, outputW, outputH, (int)rc);
        return false;
    }

    cur_is_fsr4_ = wantFsr4;
    cur_max_rw_ = maxRenderW;
    cur_max_rh_ = maxRenderH;
    cur_out_w_ = outputW;
    cur_out_h_ = outputH;
    cur_auto_exp_ = autoExposure;
    active_ver_str_ = wantFsr4 ? ("FSR " + fsr4_ver_name_) : ("FSR " + fsr31_ver_name_);
    SS_LOG_INFO("FfxFsr: Created context '%s' (%ux%u -> %ux%u, autoExp=%d)",
        active_ver_str_.c_str(), maxRenderW, maxRenderH, outputW, outputH, autoExposure ? 1 : 0);
    return true;
}

bool FfxFsr::Evaluate(ID3D12GraphicsCommandList* cmdList, const FsrEvalParams& ep) {
    if (!context_ || !pfnFfxDispatch || !cmdList) return false;

    ffxDispatchDescUpscale d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = cmdList;
    d.color = MakeFfxResource(ep.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.depth = MakeFfxResource(ep.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = MakeFfxResource(ep.motion_vectors, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    if (ep.exposure_tex) {
        d.exposure = MakeFfxResource(ep.exposure_tex, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    }
    if (ep.reactive_mask) {
        d.reactive = MakeFfxResource(ep.reactive_mask, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    }
    d.output = MakeFfxResource(ep.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

    d.jitterOffset = { ep.jitter_x, ep.jitter_y };
    d.motionVectorScale = { ep.mv_scale_x, ep.mv_scale_y };
    d.renderSize = { ep.render_w, ep.render_h };
    d.upscaleSize = { ep.output_w, ep.output_h };
    d.enableSharpening = (ep.sharpness > 0.001f);
    d.sharpness = std::clamp(ep.sharpness, 0.0f, 1.0f);
    d.frameTimeDelta = std::max(1.0f, ep.frame_time_ms);
    d.preExposure = std::max(1e-4f, ep.pre_exposure);
    d.reset = ep.reset;
    // AMD FFX Reversed-Z contract: swap cameraNear (far) and cameraFar (near)
    d.cameraNear = std::max(ep.camera_near, ep.camera_far);
    d.cameraFar  = std::min(ep.camera_near, ep.camera_far);
    d.cameraFovAngleVertical = (ep.camera_fov_v > 0.05f) ? ep.camera_fov_v : 0.61f;
    d.viewSpaceToMetersFactor = 1.0f;
    d.flags = 0;

    ffxReturnCode_t rc = pfnFfxDispatch(&context_, &d.header);
    if (rc != FFX_API_RETURN_OK) {
        SS_LOG_ERR("FfxFsr: ffxDispatch failed rc=%d", (int)rc);
        return false;
    }
    return true;
}

} // namespace ss
