#include "engine_hooks.h"
#include "config.h"
#include "engine_resolver.h"
#include "engine_rvas.h"
#include "gpu_profiler.h"
#include "ini_config.h"
#include "logger.h"
#include "trampoline.h"
#include "upscaler/upscaler_manager.h"

#include <algorithm>
#include <cmath>

namespace ss {

namespace {

JaiHook g_hookComputeGfx;
JaiHook g_hookBindViewpoint;
JaiHook g_hookRenderFrame;
JaiHook g_hookEvalCamera;
JaiHook g_hookMenuAddItem;
JaiHook g_hookMenuLeftRight;
JaiHook g_hookMenuUpDown;
JaiHook g_hookMenuConfirm;

struct EngineMenuItem {
    JaiString label;       // +0x00 (16B)
    int32_t   id;          // +0x10
    int32_t   _pad0;       // +0x14
    double    slider_val;  // +0x18 (-1.0 for choice items)
    uint8_t   enabled;     // +0x20 (1)
    uint8_t   selectable;  // +0x21 (1)
    uint8_t   is_disabled; // +0x22 (0=normal, 1=dimmed)
    uint8_t   _pad1[5];    // +0x23..0x27
};
static_assert(sizeof(EngineMenuItem) == 40, "EngineMenuItem size mismatch");

using PfnComputeGraphicsSettings = void(*)(void* ctx, uint8_t mode, int64_t msaaMode, int64_t rtW, int64_t rtH, GraphicsSettings* outSettings);
using PfnSwitchGraphicsSettings  = void(*)(void* ctx, int64_t rtW, int64_t rtH, uint8_t mode, int64_t msaaMode);
using PfnPopulateBindViewpointC  = void(*)(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                           uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                           uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12);
using PfnRenderFrame             = void(*)(uint64_t a1, uint64_t a2);
using PfnEvaluateCameraPose      = void(*)(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);
using PfnLoadLevelWrapper        = void(*)(void* ctx, void* em, const JaiString* levelName);
using PfnArrayAddMenuItem        = void(*)(void* ctx, void* arr, const EngineMenuItem* item);
using PfnHandleMenuLeftRight     = void(*)(void* ctx, int64_t delta);
using PfnHandleMenuUpDown        = void(*)(void* ctx, int64_t delta);
using PfnHandleMenuConfirm       = void(*)(void* ctx);

PfnComputeGraphicsSettings g_origComputeGfx = nullptr;
PfnPopulateBindViewpointC  g_origBindViewpoint = nullptr;
PfnRenderFrame             g_origRenderFrame = nullptr;
PfnEvaluateCameraPose      g_origEvalCamera = nullptr;
PfnArrayAddMenuItem        g_origMenuAddItem = nullptr;
PfnHandleMenuLeftRight     g_origMenuLeftRight = nullptr;
PfnHandleMenuUpDown        g_origMenuUpDown = nullptr;
PfnHandleMenuConfirm       g_origMenuConfirm = nullptr;

// Static storage for menu item UTF-8 labels (main UI thread only, valid through draw_menu_list)
std::string g_menuUpscalerLabel;
std::string g_menuScaleLabel;

constexpr const char* kScaleTiers[5] = {
    "native", "ultra_quality", "quality", "balanced", "performance"
};

int FindScaleTierIndex(const std::string& tier) {
    std::string l = LowerStr(tier);
    if (l == "dlaa" || l == "native") return 0;
    if (l == "ultra_quality" || l == "uq") return 1;
    if (l == "quality" || l == "q") return 2;
    if (l == "balanced" || l == "b") return 3;
    if (l == "performance" || l == "p" || l == "ultra_performance" || l == "up") return 4;
    return 2; // default: quality
}

std::string FormatFsr4DisplayName(const std::string& rawVer) {
    if (rawVer.empty()) return "FSR 4";
    if (rawVer.find("4.1.2l") != std::string::npos) return "FSR 4.1.2 Lite";
    if (rawVer.find("4.1.2") != std::string::npos)  return "FSR 4.1.2";
    if (rawVer.find("FSR") != std::string::npos)    return rawVer;
    return "FSR " + rawVer;
}

void ApplyMenuUpscalerChange(UpscalerBackend newBackend, const std::string& newTier) {
    auto& st = State();
    const auto& offs = Offsets();
    auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
    auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
    int64_t dispW = (dwPtr && *dwPtr > 0) ? *dwPtr : 1920;
    int64_t dispH = (dhPtr && *dhPtr > 0) ? *dhPtr : 1080;

    int32_t rw = 0, rh = 0;
    if (newBackend != UpscalerBackend::Off) {
        ComputeQualityResolution(newTier, dispW, dispH, rw, rh);
    }

    HMODULE selfMod = nullptr;
    std::string dlssPreset;
    float sharpness = 0.0f, mipBias = 0.0f, reactScale = 1.5f, depthReactScale = 3.0f;
    bool autoMip = true, hotkeysOn = true;
    int8_t curGfxMode = -1;
    if (auto* pGs = ExePtrOrNull<uint8_t>(offs.active_graphics_settings)) {
        if (offs.gs_layout.mode >= 0) curGfxMode = static_cast<int8_t>(pGs[offs.gs_layout.mode]);
    }

    {
        std::lock_guard<std::mutex> lock(st.mtx);
        st.upscaler.backend = newBackend;
        st.upscaler.quality_tier = newTier;
        st.upscaler.render_w = (newBackend != UpscalerBackend::Off) ? rw : 0;
        st.upscaler.render_h = (newBackend != UpscalerBackend::Off) ? rh : 0;
        st.upscaler.jitter_enabled = (newBackend != UpscalerBackend::Off);
        st.upscaler.reset_pending = true;
        st.startup_ini.quality_tier = newTier;
        st.startup_ini.render_w = 0;
        st.startup_ini.render_h = 0;

        if (newBackend != UpscalerBackend::Off) {
            st.gfx_overrides.msaa = false;
            st.gfx_overrides.enable_fxaa = false;
            st.req_msaa_mode = 2; // Off
            st.req_render_w = rw;
            st.req_render_h = rh;
            st.req_restore_native_res = false;
        } else {
            st.gfx_overrides.msaa.reset();
            st.gfx_overrides.enable_fxaa.reset();
            st.req_msaa_mode = 0; // Auto
            st.req_restore_native_res = true;
        }
        st.switch_pending = true;

        selfMod = st.self_module;
        dlssPreset = st.upscaler.dlss_preset;
        sharpness = st.upscaler.sharpness;
        autoMip = st.upscaler.auto_mip_bias;
        mipBias = st.upscaler.mip_lod_bias;
        reactScale = st.upscaler.reactive_scale;
        depthReactScale = st.upscaler.depth_reactive_scale;
        hotkeysOn = st.startup_ini.hotkeys_enabled;
    }

    SaveUpscalerIniConfig(selfMod, newBackend, newTier, dlssPreset, sharpness,
        autoMip, mipBias, reactScale, depthReactScale, curGfxMode, hotkeysOn);
    SS_LOG_INFO("GraphicsMenu updated: backend=%d tier=%s rt=%dx%d",
        (int)newBackend, newTier.c_str(), rw, rh);
}

void CycleMenuItemAction(int64_t selectedId, int64_t delta) {
    auto& st = State();
    bool dlssAvail = false, fsr4Avail = false;
    UpscalerBackend curB = UpscalerBackend::Off;
    std::string curTier = "quality";
    {
        std::lock_guard<std::mutex> lock(st.mtx);
        dlssAvail = st.dlss_available;
        fsr4Avail = st.fsr4_available;
        curB = st.upscaler.backend;
        curTier = st.upscaler.quality_tier.empty() ? st.startup_ini.quality_tier : st.upscaler.quality_tier;
    }
    if (!dlssAvail && !fsr4Avail) return;

    int step = (delta < 0) ? -1 : 1;
    if (selectedId == 5) {
        std::vector<UpscalerBackend> choices;
        if (dlssAvail) choices.push_back(UpscalerBackend::DLSS);
        if (fsr4Avail) choices.push_back(UpscalerBackend::FSR4);
        choices.push_back(UpscalerBackend::Off);
        int idx = static_cast<int>(choices.size()) - 1;
        for (int i = 0; i < static_cast<int>(choices.size()); ++i) {
            if (choices[i] == curB) { idx = i; break; }
        }
        int nextIdx = (idx + step + static_cast<int>(choices.size())) % static_cast<int>(choices.size());
        ApplyMenuUpscalerChange(choices[nextIdx], curTier);
    } else if (selectedId == 6) {
        if (curB == UpscalerBackend::Off) return;
        int idx = FindScaleTierIndex(curTier);
        int nextIdx = (idx + step + 5) % 5;
        ApplyMenuUpscalerChange(curB, kScaleTiers[nextIdx]);
    }
}

void Detour_ArrayAddMenuItem(void* ctx, void* arr, const EngineMenuItem* item) {
    if (!item || !g_origMenuAddItem) {
        if (g_origMenuAddItem) g_origMenuAddItem(ctx, arr, item);
        return;
    }
    const auto& offs = Offsets();
    auto* pagePtr = ExePtrOrNull<int64_t>(offs.current_menu_page);
    if (offs.menu_ready && pagePtr && *pagePtr == offs.gfx_page_id && item->id == 5) {
        auto& st = State();
        bool dlssAvail = false, fsr4Avail = false;
        UpscalerBackend curB = UpscalerBackend::Off;
        std::string curTier, dlssPreset, activeVer;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            dlssAvail = st.dlss_available;
            fsr4Avail = st.fsr4_available;
            curB = st.upscaler.backend;
            curTier = st.upscaler.quality_tier.empty() ? st.startup_ini.quality_tier : st.upscaler.quality_tier;
            dlssPreset = st.upscaler.dlss_preset.empty() ? "M" : st.upscaler.dlss_preset;
            activeVer = st.active_upscaler_version;
        }

        if (dlssAvail || fsr4Avail) {
            // Read active UI language directly from the dynamically resolved `the_language` global
            // (0=EN, 9=ZH-TW, 10=ZH-CN; matches game's own font selection so glyphs always render cleanly!)
            auto* langPtr = ExePtrOrNull<uint16_t>(offs.ui_language);
            uint16_t langId = langPtr ? *langPtr : 0;
            bool isZhCn = (langId == 10);
            bool isZhTw = (langId == 9);

            auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
            auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
            int64_t dispW = (dwPtr && *dwPtr > 0) ? *dwPtr : 1920;
            int64_t dispH = (dhPtr && *dhPtr > 0) ? *dhPtr : 1080;

            std::string availHint;
            if (dlssAvail && fsr4Avail) availHint = "DLSS 4.5 / FSR 4";
            else if (dlssAvail)         availHint = "DLSS 4.5";
            else                        availHint = "FSR 4";

            if (curB == UpscalerBackend::DLSS) {
                if (isZhCn)      g_menuUpscalerLabel = "\xE8\xB6\x85\xE5\x88\x86\xE8\xBE\xA8\xE7\x8E\x87\xEF\xBC\x9A" "DLSS 4.5\xEF\xBC\x88Preset " + dlssPreset + "\xEF\xBC\x89";
                else if (isZhTw) g_menuUpscalerLabel = "\xE8\xB6\x85\xE8\xA7\xA3\xE6\x9E\x90\xE5\xBA\xA6\xEF\xBC\x9A" "DLSS 4.5\xEF\xBC\x88Preset " + dlssPreset + "\xEF\xBC\x89";
                else             g_menuUpscalerLabel = "Upscaling: DLSS 4.5 (Preset " + dlssPreset + ")";
            } else if (curB == UpscalerBackend::FSR4) {
                std::string fsrName = FormatFsr4DisplayName(activeVer);
                if (isZhCn)      g_menuUpscalerLabel = "\xE8\xB6\x85\xE5\x88\x86\xE8\xBE\xA8\xE7\x8E\x87\xEF\xBC\x9A" + fsrName;
                else if (isZhTw) g_menuUpscalerLabel = "\xE8\xB6\x85\xE8\xA7\xA3\xE6\x9E\x90\xE5\xBA\xA6\xEF\xBC\x9A" + fsrName;
                else             g_menuUpscalerLabel = "Upscaling: " + fsrName;
            } else {
                if (isZhCn)      g_menuUpscalerLabel = "\xE8\xB6\x85\xE5\x88\x86\xE8\xBE\xA8\xE7\x8E\x87\xEF\xBC\x9A\xE5\x85\xB3\xE9\x97\xAD\xEF\xBC\x88\xE5\x8E\x9F\xE7\x94\x9F / " + availHint + "\xEF\xBC\x89";
                else if (isZhTw) g_menuUpscalerLabel = "\xE8\xB6\x85\xE8\xA7\xA3\xE6\x9E\x90\xE5\xBA\xA6\xEF\xBC\x9A\xE9\x97\x9C\xE9\x96\x89\xEF\xBC\x88\xE5\x8E\x9F\xE7\x94\x9F / " + availHint + "\xEF\xBC\x89";
                else             g_menuUpscalerLabel = "Upscaling: Off (Native / " + availHint + ")";
            }

            EngineMenuItem modItem = *item;
            modItem.label.count = static_cast<int64_t>(g_menuUpscalerLabel.size());
            modItem.label.data  = g_menuUpscalerLabel.c_str();
            g_origMenuAddItem(ctx, arr, &modItem);

            // Append Row id=6: Render Scale right below Row id=5!
            int tierIdx = FindScaleTierIndex(curTier);
            int32_t rw = 0, rh = 0;
            ComputeQualityResolution(kScaleTiers[tierIdx], dispW, dispH, rw, rh);
            char resBuf[64];
            std::snprintf(resBuf, sizeof(resBuf), "%dx%d", rw, rh);

            static constexpr const char* kPctStr[5]   = { "100%", "77%", "67%", "58%", "50%" };
            static constexpr const char* kEnNames[5]  = { "Native AA", "Ultra Quality", "Quality", "Balanced", "Performance" };
            static constexpr const char* kCnNames[5]  = {
                "\xE5\x8E\x9F\xE7\x94\x9F AA",                     // 原生 AA
                "\xE8\xB6\x85\xE9\xAB\x98\xE8\xB4\xA8\xE9\x87\x8F", // 超高质量
                "\xE8\xB4\xA8\xE9\x87\x8F",                        // 质量
                "\xE5\xB9\xB3\xE8\xA1\xA1",                        // 平衡
                "\xE6\x80\xA7\xE8\x83\xBD"                         // 性能
            };
            static constexpr const char* kTwNames[5]  = {
                "\xE5\x8E\x9F\xE7\x94\x9F AA",                     // 原生 AA
                "\xE8\xB6\x85\xE9\xAB\x98\xE7\x95\xAB\xE8\xB3\xAA", // 超高畫質
                "\xE7\x95\xAB\xE8\xB3\xAA",                        // 畫質
                "\xE5\xB9\xB3\xE8\xA1\xA1",                        // 平衡
                "\xE6\x95\x88\xE8\x83\xBD"                         // 效能
            };

            if (curB != UpscalerBackend::Off) {
                if (isZhCn) {
                    g_menuScaleLabel = std::string("\xE6\xB8\xB2\xE6\x9F\x93\xE6\xAF\x94\xE4\xBE\x8B\xEF\xBC\x9A") +
                        kCnNames[tierIdx] + "\xEF\xBC\x88" + kPctStr[tierIdx] + " \xC2\xB7 " + resBuf + "\xEF\xBC\x89";
                } else if (isZhTw) {
                    g_menuScaleLabel = std::string("\xE6\xB8\xB2\xE6\x9F\x93\xE6\xAF\x94\xE4\xBE\x8B\xEF\xBC\x9A") +
                        kTwNames[tierIdx] + "\xEF\xBC\x88" + kPctStr[tierIdx] + " \xC2\xB7 " + resBuf + "\xEF\xBC\x89";
                } else {
                    g_menuScaleLabel = std::string("Render Scale: ") +
                        kEnNames[tierIdx] + " (" + kPctStr[tierIdx] + " - " + resBuf + ")";
                }
            } else {
                if (isZhCn)      g_menuScaleLabel = "\xE6\xB8\xB2\xE6\x9F\x93\xE6\xAF\x94\xE4\xBE\x8B\xEF\xBC\x9A\xE5\x8E\x9F\xE7\x94\x9F\xEF\xBC\x88" "100% \xC2\xB7 \xE6\x9C\xAA\xE5\xBC\x80\xE5\x90\xAF\xE8\xB6\x85\xE5\x88\x86\xEF\xBC\x89";
                else if (isZhTw) g_menuScaleLabel = "\xE6\xB8\xB2\xE6\x9F\x93\xE6\xAF\x94\xE4\xBE\x8B\xEF\xBC\x9A\xE5\x8E\x9F\xE7\x94\x9F\xEF\xBC\x88" "100% \xC2\xB7 \xE6\x9C\xAA\xE9\x96\x8B\xE5\x95\x9F\xE8\xB6\x85\xE5\x88\x86\xEF\xBC\x89";
                else             g_menuScaleLabel = "Render Scale: Native (100% - Upscaling Off)";
            }

            EngineMenuItem scaleItem = *item;
            scaleItem.label.count = static_cast<int64_t>(g_menuScaleLabel.size());
            scaleItem.label.data  = g_menuScaleLabel.c_str();
            scaleItem.id          = 6;
            scaleItem.slider_val  = -1.0;
            scaleItem.enabled     = 1;
            scaleItem.selectable  = 1;
            scaleItem.is_disabled = (curB == UpscalerBackend::Off) ? 1 : 0;
            g_origMenuAddItem(ctx, arr, &scaleItem);
            return;
        }
    }
    g_origMenuAddItem(ctx, arr, item);
}

void Detour_HandleMenuUpDown(void* ctx, int64_t delta) {
    const auto& offs = Offsets();
    auto* pagePtr = ExePtrOrNull<int64_t>(offs.current_menu_page);
    auto* selPtr  = ExePtrOrNull<int64_t>(offs.gfx_selected_id);
    auto* maskPtr = ExePtrOrNull<uint32_t>(offs.gfx_visible_mask);
    if (offs.menu_ready && pagePtr && selPtr && maskPtr && *pagePtr == offs.gfx_page_id && (delta == 1 || delta == -1)) {
        auto& st = State();
        bool dlssAvail = false, fsr4Avail = false, upscalerOn = false;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            dlssAvail = st.dlss_available;
            fsr4Avail = st.fsr4_available;
            upscalerOn = (st.upscaler.backend != UpscalerBackend::Off);
        }
        if (dlssAvail || fsr4Avail) {
            uint32_t mask = (*maskPtr) | (upscalerOn ? 0x40u : 0x00u);
            if (mask != 0) {
                int64_t sel = *selPtr;
                for (int tries = 0; tries < 7; ++tries) {
                    sel = (sel + delta + 7) % 7;
                    if (mask & (1u << sel)) {
                        *selPtr = sel;
                        return;
                    }
                }
            }
        }
    }
    if (g_origMenuUpDown) g_origMenuUpDown(ctx, delta);
}

void Detour_HandleMenuLeftRight(void* ctx, int64_t delta) {
    const auto& offs = Offsets();
    auto* pagePtr = ExePtrOrNull<int64_t>(offs.current_menu_page);
    auto* selPtr  = ExePtrOrNull<int64_t>(offs.gfx_selected_id);
    if (offs.menu_ready && pagePtr && selPtr && *pagePtr == offs.gfx_page_id && (*selPtr == 5 || *selPtr == 6)) {
        auto& st = State();
        bool hasDl = false;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            hasDl = st.dlss_available || st.fsr4_available;
        }
        if (hasDl) {
            CycleMenuItemAction(*selPtr, delta);
            return;
        }
    }
    if (g_origMenuLeftRight) g_origMenuLeftRight(ctx, delta);
}

void Detour_HandleMenuConfirm(void* ctx) {
    const auto& offs = Offsets();
    auto* pagePtr = ExePtrOrNull<int64_t>(offs.current_menu_page);
    auto* selPtr  = ExePtrOrNull<int64_t>(offs.gfx_selected_id);
    if (offs.menu_ready && pagePtr && selPtr && *pagePtr == offs.gfx_page_id && (*selPtr == 5 || *selPtr == 6)) {
        auto& st = State();
        bool hasDl = false;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            hasDl = st.dlss_available || st.fsr4_available;
        }
        if (hasDl) {
            CycleMenuItemAction(*selPtr, +1);
            return;
        }
    }
    if (g_origMenuConfirm) g_origMenuConfirm(ctx);
}

uint32_t g_lastMainViewEngineFrame = 0xFFFFFFFFu;
bool g_hasCurrMainView = false;

float Halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= float(base);
        r += f * float(index % base);
        index /= base;
    }
    return r;
}

ID3D12GraphicsCommandList* GetActiveEngineCmdList() {
    auto* d3dCtxPtr = ExePtrOrNull<uint8_t*>(Offsets().d3d_context_ptr);
    if (!d3dCtxPtr || !*d3dCtxPtr) return nullptr;
    return *reinterpret_cast<ID3D12GraphicsCommandList**>(*d3dCtxPtr + Offsets().d3d_cmdlist_offset);
}

Vector4 QuatMul(const Vector4& a, const Vector4& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

Vector4 QuatFromAxisAngle(float ax, float ay, float az, float rad) {
    float h = 0.5f * rad;
    float s = std::sin(h);
    return { ax * s, ay * s, az * s, std::cos(h) };
}

void ApplyCameraOverrideToActiveEM() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mtx);
    if (!st.camera.enabled) return;

    auto* gpEmPtr = ExePtrOrNull<uint8_t*>(Offsets().gameplay_em_ptr);
    auto* menuEmPtr = ExePtrOrNull<uint8_t*>(Offsets().menu_em_ptr);
    uint8_t* gpEm = gpEmPtr ? *gpEmPtr : nullptr;
    uint8_t* menuEm = menuEmPtr ? *menuEmPtr : nullptr;
    uint8_t* em = (st.camera.use_menu_em || !gpEm) ? menuEm : gpEm;
    if (!em) return;

    auto* cam = reinterpret_cast<EngineCamera*>(em + 0x3d98);

    if (st.camera.sweep_active) {
        // Compute deterministic pose strictly from current_step / total_frames
        float t = 0.0f;
        if (st.camera.warmup_done >= st.camera.warmup_frames && st.camera.total_frames > 1) {
            t = float(st.camera.current_step) / float(st.camera.total_frames - 1);
        }
        float phase = t * 2.0f * 3.1415926535f;
        Vector3 pos = st.camera.center_pos;
        Vector4 q = st.camera.base_quat;

        if (st.camera.sweep_mode == "pan_yaw") {
            float angle = st.camera.amplitude * std::sin(phase);
            // Z-up in Thekla engine (verify live; yaw around Z)
            q = QuatMul(QuatFromAxisAngle(0.f, 0.f, 1.f, angle), q);
        } else if (st.camera.sweep_mode == "strafe") {
            pos.x += st.camera.amplitude * std::sin(phase);
            pos.y += 0.35f * st.camera.amplitude * (1.0f - std::cos(phase));
        } else if (st.camera.sweep_mode == "orbit") {
            float angle = st.camera.amplitude * t;
            pos.x += std::sin(angle) * 4.0f;
            pos.y += (std::cos(angle) - 1.0f) * 4.0f;
            q = QuatMul(QuatFromAxisAngle(0.f, 0.f, 1.f, -angle * 0.5f), q);
        } else if (st.camera.sweep_mode == "zoom") {
            pos.z += st.camera.amplitude * std::sin(phase);
        }

        st.camera.pos = pos;
        st.camera.quat = q;
        st.camera.fov = st.camera.sweep_fov;
    }

    cam->follow_player = 0;
    cam->position = st.camera.pos;
    cam->orientation = st.camera.quat;
    cam->fov_vertical = st.camera.fov;
}

void Detour_ComputeGraphicsSettings(
    void* ctx, uint8_t mode, int64_t msaaMode, int64_t rtW, int64_t rtH, GraphicsSettings* outSettings)
{
    g_origComputeGfx(ctx, mode, msaaMode, rtW, rtH, outSettings);
    if (!outSettings) return;

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mtx);
    const auto& ov = st.gfx_overrides;
    const auto& L = Offsets().gs_layout;
    auto* base = reinterpret_cast<uint8_t*>(outSettings);
    auto wrI64 = [&](int32_t off, int64_t v)  { if (off >= 0) std::memcpy(base + off, &v, 8); };
    auto wrI32 = [&](int32_t off, int32_t v)  { if (off >= 0) std::memcpy(base + off, &v, 4); };
    auto wrU8  = [&](int32_t off, uint8_t v)  { if (off >= 0) std::memcpy(base + off, &v, 1); };
    auto rdI64 = [&](int32_t off) -> int64_t  { int64_t v = 0; if (off >= 0) std::memcpy(&v, base + off, 8); return v; };
    auto rdI32 = [&](int32_t off) -> int32_t  { int32_t v = 0; if (off >= 0) std::memcpy(&v, base + off, 4); return v; };
    auto rdU8  = [&](int32_t off) -> uint8_t  { uint8_t v = 0; if (off >= 0) std::memcpy(&v, base + off, 1); return v; };

    if (ov.ocean_count)            wrI64(L.ocean_count, *ov.ocean_count);
    if (ov.volumetric_fog_size && L.volumetric_fog_size >= 0)
        std::memcpy(base + L.volumetric_fog_size, &(*ov.volumetric_fog_size), sizeof(Vector3i));
    if (ov.reflection_width)       wrI64(L.reflection_width, *ov.reflection_width);
    if (ov.reflection_height)      wrI64(L.reflection_height, *ov.reflection_height);
    if (ov.reflection_count)       wrI64(L.reflection_count, *ov.reflection_count);
    if (ov.omni_shadow_resolution) wrI64(L.omni_shadow_resolution, *ov.omni_shadow_resolution);
    if (ov.spot_shadow_resolution) wrI64(L.spot_shadow_resolution, *ov.spot_shadow_resolution);
    if (ov.soft_shadows)           wrU8(L.soft_shadows, *ov.soft_shadows ? 1 : 0);
    if (ov.msaa)                   wrU8(L.msaa, *ov.msaa ? 1 : 0);
    if (ov.evsm_size)              wrI32(L.evsm_size, *ov.evsm_size);
    if (ov.shadow_size)            wrI32(L.shadow_size, *ov.shadow_size);
    if (ov.shore_and_fft_size)     wrI32(L.shore_and_fft_size, *ov.shore_and_fft_size);
    if (ov.enable_ao)              wrU8(L.enable_ao, *ov.enable_ao ? 1 : 0);
    if (ov.enable_local_shadows)   wrU8(L.enable_local_shadows, *ov.enable_local_shadows ? 1 : 0);
    if (ov.enable_bloom)           wrU8(L.enable_bloom, *ov.enable_bloom ? 1 : 0);
    if (ov.enable_fxaa)            wrU8(L.enable_fxaa, *ov.enable_fxaa ? 1 : 0);

    Vector3i fog = {};
    if (L.volumetric_fog_size >= 0) std::memcpy(&fog, base + L.volumetric_fog_size, sizeof(fog));
    SS_LOG_INFO("ComputeGraphicsSettings(mode=%u, rt=%lldx%lld, rtti=%d) -> msaa=%u fxaa=%u refl=%lldx%lldx%lld fog=%dx%dx%d shadow=%d evsm=%d fft=%d ocean=%lld",
        (unsigned)mode, (long long)rtW, (long long)rtH, L.reflected ? 1 : 0,
        (unsigned)rdU8(L.msaa), (unsigned)rdU8(L.enable_fxaa),
        (long long)rdI64(L.reflection_width), (long long)rdI64(L.reflection_height),
        (long long)rdI64(L.reflection_count),
        fog.x, fog.y, fog.z,
        rdI32(L.shadow_size), rdI32(L.evsm_size), rdI32(L.shore_and_fft_size),
        (long long)rdI64(L.ocean_count));
}

void Detour_PopulateBindViewpointC(
    uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
    uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
    uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12)
{
    auto* vp = reinterpret_cast<ViewpointCPU*>(a1);
    auto* cmdList = GetActiveEngineCmdList();

    bool appliedJitter = false;
    Matrix4 savedProj = {};
    Matrix4 savedViewProj = {};

    if (vp) {
        ViewKind vk = static_cast<ViewKind>(vp->type);
        State().in_main_view.store(vk == ViewKind::MainView, std::memory_order_release);
        if (cmdList) {
            if (vk == ViewKind::ShadowMapDynamic || vk == ViewKind::ShadowMapStatic ||
                vk == ViewKind::SpotShadowMap || vk == ViewKind::CubeShadowMap) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::Shadows);
            } else if (vk == ViewKind::Reflection) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::Reflections);
            } else if (vk == ViewKind::ShoreMap) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::OceanFFT);
            } else if (vk == ViewKind::MainView) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::DepthPrePass);
            }
        }

        if (vk == ViewKind::MainView) {
            auto& st = State();
            const auto& offs = Offsets();
            auto* framePtr = ExePtrOrNull<uint32_t>(offs.frame_index);
            uint32_t engineFrame = framePtr ? *framePtr : static_cast<uint32_t>(st.frame_counter.load());
            auto* mainColor = ExePtrOrNull<ColorTarget>(offs.main_color_target);
            int32_t rtW = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->width : 0;
            int32_t rtH = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->height : 0;
            auto* dispWPtr = ExePtrOrNull<int64_t>(offs.display_width);
            int64_t dispW = dispWPtr ? *dispWPtr : 0;

            std::lock_guard<std::mutex> lock(st.mtx);
            if (engineFrame != g_lastMainViewEngineFrame) {
                g_lastMainViewEngineFrame = engineFrame;
                if (g_hasCurrMainView) {
                    st.prev_view_proj = st.curr_view_proj;
                    st.prev_cam_origin = st.curr_cam_origin;
                    st.prev_cam_dir = st.curr_cam_dir;
                    st.prev_z_near = st.curr_z_near;
                    st.prev_z_far = st.curr_z_far;
                    st.prev_jitter_x = st.curr_jitter_x;
                    st.prev_jitter_y = st.curr_jitter_y;
                    st.has_prev_view = true;
                } else {
                    st.has_prev_view = false;
                    g_hasCurrMainView = true;
                }

                st.curr_view = vp->view_matrix;
                st.curr_proj = vp->proj_matrix;
                st.curr_view_proj = vp->view_proj_matrix;
                st.curr_cam_origin = vp->origin;
                // Normalize camera direction at verified offset +0x020
                Vector3 d = vp->direction;
                float dLen = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
                if (dLen > 1e-5f) { d.x /= dLen; d.y /= dLen; d.z /= dLen; }
                st.curr_cam_dir = d;
                st.curr_z_near = vp->z_near;
                st.curr_z_far = vp->z_far;
                st.curr_fov_v = vp->fov_vertical;

                // Advance Halton jitter sequence (phase length = ceil(8 * scale^2))
                if (st.upscaler.backend != UpscalerBackend::Off && st.upscaler.jitter_enabled && rtW > 0 && dispW > 0) {
                    float scale = float(dispW) / float(rtW);
                    uint32_t phaseCount = std::max<uint32_t>(8u, static_cast<uint32_t>(std::ceil(8.0f * scale * scale)));
                    uint32_t idx = (st.jitter_phase_index % phaseCount) + 1;
                    st.jitter_phase_index++;
                    float jx = 0.0f, jy = 0.0f;
                    ComputeHaltonJitter(idx, jx, jy);
                    st.curr_jitter_x = jx * st.upscaler.jitter_sign_x;
                    st.curr_jitter_y = jy * st.upscaler.jitter_sign_y;
                } else {
                    st.curr_jitter_x = 0.0f;
                    st.curr_jitter_y = 0.0f;
                }
            }

            if (st.upscaler.backend != UpscalerBackend::Off && st.upscaler.jitter_enabled && rtW > 0 && rtH > 0) {
                // Exact verified Jai row-major jitter injection:
                //   d_ndc_x =  2.0 * jx / rtW
                //   d_ndc_y = -2.0 * jy / rtH
                //   Row0 += d_ndc_x * Row3, Row1 += d_ndc_y * Row3
                // Applies identically to proj_matrix and view_proj_matrix!
                savedProj = vp->proj_matrix;
                savedViewProj = vp->view_proj_matrix;

                float dNdcX = (2.0f * st.curr_jitter_x) / float(rtW);
                float dNdcY = (-2.0f * st.curr_jitter_y) / float(rtH);
                for (int c = 0; c < 4; ++c) {
                    vp->proj_matrix.m[0 * 4 + c]      += dNdcX * vp->proj_matrix.m[3 * 4 + c];
                    vp->proj_matrix.m[1 * 4 + c]      += dNdcY * vp->proj_matrix.m[3 * 4 + c];
                    vp->view_proj_matrix.m[0 * 4 + c] += dNdcX * vp->view_proj_matrix.m[3 * 4 + c];
                    vp->view_proj_matrix.m[1 * 4 + c] += dNdcY * vp->view_proj_matrix.m[3 * 4 + c];
                }
                appliedJitter = true;
            }
        }
    }

    g_origBindViewpoint(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);

    if (appliedJitter && vp) {
        vp->proj_matrix = savedProj;
        vp->view_proj_matrix = savedViewProj;
    }
}

void Detour_EvaluateCameraPose(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    g_origEvalCamera(a1, a2, a3, a4);
    ApplyCameraOverrideToActiveEM();
}

void Detour_RenderFrame(uint64_t a1, uint64_t a2) {
    // Process graphics switch / level load safely at the exact frame boundary BEFORE rendering starts!
    ProcessPendingMainThreadCommands(nullptr);
    ApplyCameraOverrideToActiveEM();
    UpscalerManager::Instance().OnBeginFrame();

    auto* cmdList = GetActiveEngineCmdList();
    if (cmdList) {
        EnsureCommandListHooked(cmdList);
        GpuProfiler::Instance().BeginFrame(cmdList);
    }

    g_origRenderFrame(a1, a2);

    cmdList = GetActiveEngineCmdList();
    if (cmdList) {
        GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::UI);
    }
}

} // namespace

void ComputeHaltonJitter(uint32_t index, float& outX, float& outY) {
    outX = Halton(index, 2) - 0.5f;
    outY = Halton(index, 3) - 0.5f;
}

bool InstallEngineHooks() {
    auto& st = State();
    bool coreOk = ResolveEngineOffsets();
    const auto& offs = Offsets();
    st.build_verified = coreOk;
    st.pe_timestamp = offs.pe_timestamp;
    st.resolution_mode = offs.mode;
    SS_LOG_INFO("InstallEngineHooks: core_ready=%d mode=%s timestamp=%u (expected=%u)",
        coreOk ? 1 : 0, offs.mode.c_str(), offs.pe_timestamp, kExpectedPeTimestamp);
    if (!coreOk) {
        SS_LOG_WARN("Engine core offsets unresolved; running in transparent DXGI passthrough mode");
        return false;
    }

    bool ok1 = g_hookComputeGfx.Install(
        ExePtrOrNull<void>(offs.fn_compute_graphics_settings),
        reinterpret_cast<void*>(&Detour_ComputeGraphicsSettings),
        reinterpret_cast<void**>(&g_origComputeGfx));
    bool ok2 = g_hookBindViewpoint.Install(
        ExePtrOrNull<void>(offs.fn_populate_bind_viewpoint_c),
        reinterpret_cast<void*>(&Detour_PopulateBindViewpointC),
        reinterpret_cast<void**>(&g_origBindViewpoint));
    bool ok3 = false;
    if (offs.fn_evaluate_camera_pose) {
        ok3 = g_hookEvalCamera.Install(
            ExePtrOrNull<void>(offs.fn_evaluate_camera_pose),
            reinterpret_cast<void*>(&Detour_EvaluateCameraPose),
            reinterpret_cast<void**>(&g_origEvalCamera));
    }
    bool ok4 = g_hookRenderFrame.Install(
        ExePtrOrNull<void>(offs.fn_render_frame),
        reinterpret_cast<void*>(&Detour_RenderFrame),
        reinterpret_cast<void**>(&g_origRenderFrame));

    bool okMenuAdd = false, okMenuLR = false, okMenuUD = false, okMenuConf = false;
    if (offs.menu_ready) {
        okMenuAdd = g_hookMenuAddItem.Install(
            ExePtrOrNull<void>(offs.fn_array_add_menu_item),
            reinterpret_cast<void*>(&Detour_ArrayAddMenuItem),
            reinterpret_cast<void**>(&g_origMenuAddItem));
        okMenuLR = g_hookMenuLeftRight.Install(
            ExePtrOrNull<void>(offs.fn_handle_menu_left_right),
            reinterpret_cast<void*>(&Detour_HandleMenuLeftRight),
            reinterpret_cast<void**>(&g_origMenuLeftRight));
        okMenuUD = g_hookMenuUpDown.Install(
            ExePtrOrNull<void>(offs.fn_handle_menu_up_down),
            reinterpret_cast<void*>(&Detour_HandleMenuUpDown),
            reinterpret_cast<void**>(&g_origMenuUpDown));
        if (offs.fn_handle_menu_confirm) {
            okMenuConf = g_hookMenuConfirm.Install(
                ExePtrOrNull<void>(offs.fn_handle_menu_confirm),
                reinterpret_cast<void*>(&Detour_HandleMenuConfirm),
                reinterpret_cast<void**>(&g_origMenuConfirm));
        }
        if (!okMenuAdd || !okMenuLR || !okMenuUD) {
            g_hookMenuConfirm.Uninstall();
            g_hookMenuUpDown.Uninstall();
            g_hookMenuLeftRight.Uninstall();
            g_hookMenuAddItem.Uninstall();
            SS_LOG_WARN("Native Graphics Menu hooks partially failed; disabled menu integration gracefully");
        }
    }

    SS_LOG_INFO("EngineHooks installed: compute_gfx=%d bind_vp=%d eval_cam=%d render_frame=%d | menu(add=%d lr=%d ud=%d conf=%d)",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0,
        okMenuAdd ? 1 : 0, okMenuLR ? 1 : 0, okMenuUD ? 1 : 0, okMenuConf ? 1 : 0);
    if (!ok1 || !ok2 || !ok4) {
        SS_LOG_ERR("Core hook installation failed; uninstalling all hooks for safe passthrough");
        UninstallEngineHooks();
        st.build_verified = false;
        st.resolution_mode = "fallback_passthrough";
        return false;
    }
    return true;
}

void UninstallEngineHooks() {
    g_hookMenuConfirm.Uninstall();
    g_hookMenuUpDown.Uninstall();
    g_hookMenuLeftRight.Uninstall();
    g_hookMenuAddItem.Uninstall();
    g_hookRenderFrame.Uninstall();
    g_hookEvalCamera.Uninstall();
    g_hookBindViewpoint.Uninstall();
    g_hookComputeGfx.Uninstall();
}

void ProcessPendingMainThreadCommands(ID3D12CommandQueue* /*queue*/) {
    auto& st = State();
    if (!st.build_verified) return;

    // 0. Auto-apply startup INI configuration once engine finishes startup frames
    {
        bool needApplyIni = false;
        StartupIniConfig iniCopy;
        uint64_t curFrame = st.frame_counter.load();
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            if (st.startup_ini.loaded && st.startup_ini.enabled && !st.startup_ini.applied &&
                curFrame >= static_cast<uint64_t>(st.startup_ini.apply_delay_frames)) {
                st.startup_ini.applied = true;
                needApplyIni = true;
                iniCopy = st.startup_ini;
            }
        }
        if (needApplyIni) {
            const auto& offs = Offsets();
            auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
            auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
            int64_t dispW = dwPtr ? *dwPtr : 0;
            int64_t dispH = dhPtr ? *dhPtr : 0;
            if (dispW <= 0 || dispH <= 0) { dispW = 1920; dispH = 1080; }

            int32_t rw = iniCopy.render_w;
            int32_t rh = iniCopy.render_h;
            if (iniCopy.backend != UpscalerBackend::Off && (rw <= 0 || rh <= 0)) {
                ComputeQualityResolution(iniCopy.quality_tier, dispW, dispH, rw, rh);
            }

            std::lock_guard<std::mutex> lock(st.mtx);
            st.upscaler.backend = iniCopy.backend;
            st.upscaler.quality_tier = iniCopy.quality_tier.empty() ? "quality" : iniCopy.quality_tier;
            st.upscaler.render_w = (iniCopy.backend != UpscalerBackend::Off) ? rw : 0;
            st.upscaler.render_h = (iniCopy.backend != UpscalerBackend::Off) ? rh : 0;
            st.upscaler.dlss_preset = iniCopy.dlss_preset;
            st.upscaler.sharpness = iniCopy.sharpness;
            st.upscaler.auto_mip_bias = iniCopy.auto_mip_bias;
            st.upscaler.mip_lod_bias = iniCopy.mip_lod_bias;
            st.upscaler.reactive_scale = iniCopy.reactive_scale;
            st.upscaler.depth_reactive_scale = iniCopy.depth_reactive_scale;
            st.upscaler.jitter_enabled = (iniCopy.backend != UpscalerBackend::Off);
            st.upscaler.reset_pending = true;

            if (iniCopy.backend != UpscalerBackend::Off) {
                st.gfx_overrides.msaa = (iniCopy.msaa_override == 1);
                st.gfx_overrides.enable_fxaa = (iniCopy.fxaa_override == 1);
                st.req_msaa_mode = (iniCopy.msaa_override == 1) ? 1 : 2;
                st.req_render_w = rw;
                st.req_render_h = rh;
                st.req_restore_native_res = false;
            } else {
                if (iniCopy.msaa_override >= 0) {
                    st.gfx_overrides.msaa = (iniCopy.msaa_override == 1);
                    st.req_msaa_mode = (iniCopy.msaa_override == 1) ? 1 : 2;
                }
                if (iniCopy.fxaa_override >= 0) {
                    st.gfx_overrides.enable_fxaa = (iniCopy.fxaa_override == 1);
                }
                st.req_restore_native_res = true;
            }
            if (iniCopy.gfx_mode >= 1 && iniCopy.gfx_mode <= 4) {
                st.req_mode = iniCopy.gfx_mode;
            }
            st.switch_pending = true;
            SS_LOG_INFO("IniConfig auto-applied at frame=%llu: backend=%d rt=%dx%d gfxMode=%d preset=%s",
                (unsigned long long)curFrame, (int)iniCopy.backend, rw, rh, (int)iniCopy.gfx_mode, iniCopy.dlss_preset.c_str());
        }
    }

    // 0b. Optional live hotkeys (F10: Toggle Upscaler On/Off, F11: Cycle available DL upscalers DLSS -> FSR 4 -> Off)
    {
        static bool prevF10 = false;
        static bool prevF11 = false;
        static UpscalerBackend lastActiveBackend = UpscalerBackend::DLSS;
        bool hotkeysOn = false;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            hotkeysOn = st.startup_ini.loaded && st.startup_ini.hotkeys_enabled;
        }
        if (hotkeysOn) {
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid == GetCurrentProcessId()) {
                bool curF10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
                bool curF11 = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
                if (curF10 && !prevF10) {
                    const auto& offs = Offsets();
                    auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
                    auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
                    int64_t dispW = dwPtr ? *dwPtr : 0;
                    int64_t dispH = dhPtr ? *dhPtr : 0;
                    std::lock_guard<std::mutex> lock(st.mtx);
                    if (st.upscaler.backend != UpscalerBackend::Off) {
                        lastActiveBackend = st.upscaler.backend;
                        st.upscaler.backend = UpscalerBackend::Off;
                        st.upscaler.jitter_enabled = false;
                        st.gfx_overrides.msaa.reset();
                        st.gfx_overrides.enable_fxaa.reset();
                        st.req_msaa_mode = 1;
                        st.req_restore_native_res = true;
                        st.switch_pending = true;
                        SS_LOG_INFO("Hotkey F10: Upscaler OFF (Native)");
                    } else {
                        st.upscaler.backend = (lastActiveBackend != UpscalerBackend::Off) ? lastActiveBackend : UpscalerBackend::DLSS;
                        int32_t rw = st.startup_ini.render_w, rh = st.startup_ini.render_h;
                        if (rw <= 0 || rh <= 0) ComputeQualityResolution(st.startup_ini.quality_tier, dispW > 0 ? dispW : 3840, dispH > 0 ? dispH : 2160, rw, rh);
                        st.upscaler.render_w = rw;
                        st.upscaler.render_h = rh;
                        st.upscaler.jitter_enabled = true;
                        st.gfx_overrides.msaa = false;
                        st.gfx_overrides.enable_fxaa = false;
                        st.req_msaa_mode = 2;
                        st.req_render_w = rw;
                        st.req_render_h = rh;
                        st.req_restore_native_res = false;
                        st.switch_pending = true;
                        SS_LOG_INFO("Hotkey F10: Upscaler ON (backend=%d rt=%dx%d)", (int)st.upscaler.backend, rw, rh);
                    }
                } else if (curF11 && !prevF11) {
                    const auto& offs = Offsets();
                    auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
                    auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
                    int64_t dispW = dwPtr ? *dwPtr : 0;
                    int64_t dispH = dhPtr ? *dhPtr : 0;
                    std::lock_guard<std::mutex> lock(st.mtx);
                    // Cycle strictly across available deep-learning upscalers: DLSS -> FSR 4 -> Off
                    UpscalerBackend order[3] = { UpscalerBackend::DLSS, UpscalerBackend::FSR4, UpscalerBackend::Off };
                    int curIdx = 2;
                    for (int i = 0; i < 3; ++i) {
                        if (order[i] == st.upscaler.backend) { curIdx = i; break; }
                    }
                    UpscalerBackend nextB = UpscalerBackend::Off;
                    for (int step = 1; step <= 3; ++step) {
                        UpscalerBackend cand = order[(curIdx + step) % 3];
                        if (cand == UpscalerBackend::DLSS && !st.dlss_available) continue;
                        if (cand == UpscalerBackend::FSR4 && !st.fsr4_available) continue;
                        nextB = cand;
                        break;
                    }

                    st.upscaler.backend = nextB;
                    if (nextB == UpscalerBackend::Off) {
                        st.upscaler.jitter_enabled = false;
                        st.gfx_overrides.msaa.reset();
                        st.gfx_overrides.enable_fxaa.reset();
                        st.req_msaa_mode = 1;
                        st.req_restore_native_res = true;
                    } else {
                        lastActiveBackend = nextB;
                        int32_t rw = st.startup_ini.render_w, rh = st.startup_ini.render_h;
                        if (rw <= 0 || rh <= 0) ComputeQualityResolution(st.startup_ini.quality_tier, dispW > 0 ? dispW : 3840, dispH > 0 ? dispH : 2160, rw, rh);
                        st.upscaler.render_w = rw;
                        st.upscaler.render_h = rh;
                        st.upscaler.jitter_enabled = true;
                        st.upscaler.sharpness = (nextB == UpscalerBackend::FSR31) ? 0.30f : 0.0f;
                        st.gfx_overrides.msaa = false;
                        st.gfx_overrides.enable_fxaa = false;
                        st.req_msaa_mode = 2;
                        st.req_render_w = rw;
                        st.req_render_h = rh;
                        st.req_restore_native_res = false;
                    }
                    st.switch_pending = true;
                    SS_LOG_INFO("Hotkey F11: Cycled upscaler -> backend=%d", (int)nextB);
                }
                prevF10 = curF10;
                prevF11 = curF11;
            }
        }
    }

    // 1. Pending switch_graphics_settings
    bool doSwitch = false;
    int8_t reqMode = -1;
    int64_t reqMsaa = -1;
    int32_t reqW = 0, reqH = 0;
    bool restoreNative = false;
    HANDLE switchEv = nullptr;

    {
        std::lock_guard<std::mutex> lock(st.mtx);
        if (st.switch_pending) {
            doSwitch = true;
            reqMode = st.req_mode;
            reqMsaa = st.req_msaa_mode;
            reqW = st.req_render_w;
            reqH = st.req_render_h;
            restoreNative = st.req_restore_native_res;
            switchEv = st.switch_done_event;
            st.switch_pending = false;
            st.req_mode = -1;
            st.req_msaa_mode = -1;
            st.req_render_w = 0;
            st.req_render_h = 0;
            st.req_restore_native_res = false;
        }
    }

    if (doSwitch) {
        const auto& offs = Offsets();
        auto* activeGs = ExePtrOrNull<GraphicsSettings>(offs.active_graphics_settings);
        uint8_t mode = (reqMode >= 1 && reqMode <= 4) ? static_cast<uint8_t>(reqMode) : (activeGs ? static_cast<uint8_t>(activeGs->mode) : 4);
        if (mode < 1 || mode > 4) mode = 4;

        auto* msaaPtr = ExePtrOrNull<int64_t>(offs.menu_msaa_mode);
        int64_t msaaMode = (reqMsaa >= 0 && reqMsaa <= 2) ? reqMsaa : (msaaPtr ? *msaaPtr : 0);
        if (reqMsaa >= 0 && reqMsaa <= 2 && msaaPtr) {
            *msaaPtr = reqMsaa;
        }

        auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
        auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
        int64_t dispW = dwPtr ? *dwPtr : 0;
        int64_t dispH = dhPtr ? *dhPtr : 0;
        auto* mainColor = ExePtrOrNull<ColorTarget>(offs.main_color_target);
        int64_t curRtW = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->width : dispW;
        int64_t curRtH = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->height : dispH;
        if (dispW <= 0) dispW = curRtW;
        if (dispH <= 0) dispH = curRtH;

        int64_t targetW = curRtW;
        int64_t targetH = curRtH;

        auto* resOvrPtr = ExePtrOrNull<int8_t>(offs.render_resolution_override);
        auto* crwPtr = ExePtrOrNull<int64_t>(offs.custom_render_width);
        auto* crhPtr = ExePtrOrNull<int64_t>(offs.custom_render_height);
        if (restoreNative) {
            if (resOvrPtr) *resOvrPtr = int8_t(RenderResolution::DisplaySize);
            targetW = dispW;
            targetH = dispH;
        } else if (reqW > 0 && reqH > 0) {
            if (resOvrPtr) *resOvrPtr = int8_t(RenderResolution::CustomScreenshot);
            if (crwPtr) *crwPtr = reqW;
            if (crhPtr) *crhPtr = reqH;
            targetW = reqW;
            targetH = reqH;
        }

        SS_LOG_INFO("MainThread calling switch_graphics_settings(rt=%lldx%lld, mode=%u, msaa=%lld)",
            (long long)targetW, (long long)targetH, (unsigned)mode, (long long)msaaMode);
        auto fnSwitch = ExePtrOrNull<void>(offs.fn_switch_graphics_settings);
        auto ctx3 = ExePtrOrNull<void>(offs.context3);
        if (fnSwitch && ctx3 && targetW > 0 && targetH > 0) {
            reinterpret_cast<PfnSwitchGraphicsSettings>(fnSwitch)(ctx3, targetW, targetH, mode, msaaMode);
        }

        // Ensure MipLODBias auto calculation updates
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            if (st.upscaler.auto_mip_bias && dispW > 0 && targetW > 0) {
                st.upscaler.mip_lod_bias = std::log2(float(targetW) / float(dispW)) + st.upscaler.mip_bias_extra;
            }
            st.upscaler.reset_pending = true;
            st.has_prev_view = false;
            g_hasCurrMainView = false;
        }

        if (switchEv) SetEvent(switchEv);
    }

    // 2. Pending load_level
    bool doLoad = false;
    std::string lvlName;
    HANDLE loadEv = nullptr;
    {
        std::lock_guard<std::mutex> lock(st.mtx);
        if (st.load_level_pending) {
            doLoad = true;
            lvlName = st.req_level_name;
            loadEv = st.load_level_done_event;
            st.load_level_pending = false;
        }
    }
    if (doLoad && !lvlName.empty()) {
        const auto& offs = Offsets();
        auto* gpEmPtr = ExePtrOrNull<uint8_t*>(offs.gameplay_em_ptr);
        uint8_t* gpEm = gpEmPtr ? *gpEmPtr : nullptr;
        auto fnLoad = ExePtrOrNull<void>(offs.fn_load_level_wrapper);
        auto ctx3 = ExePtrOrNull<void>(offs.context3);
        if (gpEm && fnLoad && ctx3) {
            JaiString js = { static_cast<int64_t>(lvlName.size()), lvlName.c_str() };
            SS_LOG_INFO("MainThread calling load_level('%s')", lvlName.c_str());
            reinterpret_cast<PfnLoadLevelWrapper>(fnLoad)(ctx3, gpEm, &js);
        } else {
            SS_LOG_WARN("load_level skipped: gameplay Entity_Manager or load_level offset unavailable");
        }
        if (loadEv) SetEvent(loadEv);
    }
}

} // namespace ss
