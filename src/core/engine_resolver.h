#pragma once

#include "engine_rvas.h"
#include "logger.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>
#include <windows.h>

namespace ss {

struct ResolvedOffsets {
    bool        resolved = false;
    bool        core_ready = false;
    uint32_t    pe_timestamp = 0;
    std::string mode = "uninitialized"; // "exact_27506648" | "dynamic_aob_xref" | "fallback_passthrough"

    // Core functions (required for upscaling + performance switching)
    uintptr_t fn_compute_graphics_settings = 0;
    uintptr_t fn_switch_graphics_settings  = 0;
    uintptr_t fn_compute_rt_resolution     = 0;
    uintptr_t fn_populate_bind_viewpoint_c = 0;
    uintptr_t fn_render_frame              = 0;

    // Optional automation/telemetry functions
    uintptr_t fn_evaluate_camera_pose      = 0;
    uintptr_t fn_load_level_wrapper        = 0;

    // Core globals
    uintptr_t active_graphics_settings     = 0;
    uintptr_t main_color_target            = 0;
    uintptr_t main_depth_target            = 0;
    uintptr_t context3                     = 0;
    uintptr_t d3d_context_ptr              = 0; // context3 + 0x80
    uintptr_t current_window_ptr           = 0; // context3 + 0x68 (or kMainWindowPtr)

    // Resolution / viewport globals
    uintptr_t render_resolution_override   = 0;
    uintptr_t custom_render_width          = 0;
    uintptr_t custom_render_height         = 0;
    uintptr_t display_width                = 0;
    uintptr_t display_height               = 0;
    uintptr_t viewport_width               = 0;
    uintptr_t viewport_height              = 0;
    uintptr_t viewport_offset_x            = 0;
    uintptr_t viewport_offset_y            = 0;

    // Optional globals
    uintptr_t menu_msaa_mode               = 0;
    uintptr_t gameplay_em_ptr              = 0;
    uintptr_t menu_em_ptr                  = 0;
    uintptr_t frame_index                  = 0;
    uintptr_t scene_luminance              = 0;
    uintptr_t main_window_ptr              = 0;
};

inline ResolvedOffsets& Offsets() {
    static ResolvedOffsets o;
    return o;
}

template <typename T>
inline T* ExePtrOrNull(uintptr_t rvaOffset) {
    if (rvaOffset == 0) return nullptr;
    uintptr_t base = GetExeBase();
    if (!base) return nullptr;
    return reinterpret_cast<T*>(base + rvaOffset);
}

namespace detail {

struct PeView {
    const uint8_t* base = nullptr;
    uint32_t pe_timestamp = 0;

    uintptr_t text_va = 0, text_sz = 0;
    uintptr_t rdata_va = 0, rdata_sz = 0;
    uintptr_t data_va = 0, data_sz = 0;
    uintptr_t pdata_va = 0, pdata_sz = 0;

    struct FuncRange { uint32_t begin; uint32_t end; };
    std::vector<FuncRange> pfuncs;
    std::unordered_set<uint32_t> fn_starts;

    bool Parse(uintptr_t modBase) {
        if (!modBase) return false;
        base = reinterpret_cast<const uint8_t*>(modBase);
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        pe_timestamp = nt->FileHeader.TimeDateStamp;

        auto* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            char name[9] = {};
            std::memcpy(name, sec[i].Name, 8);
            uintptr_t va = sec[i].VirtualAddress;
            uintptr_t sz = std::max<uintptr_t>(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
            if (std::strcmp(name, ".text") == 0)  { text_va = va;  text_sz = sz; }
            else if (std::strcmp(name, ".rdata") == 0) { rdata_va = va; rdata_sz = sz; }
            else if (std::strcmp(name, ".data") == 0)  { data_va = va;  data_sz = sz; }
            else if (std::strcmp(name, ".pdata") == 0) { pdata_va = va; pdata_sz = sz; }
        }
        if (!text_va || !rdata_va || !data_va || !pdata_va) return false;

        // Parse .pdata RUNTIME_FUNCTION entries
        const uint8_t* p = base + pdata_va;
        size_t count = pdata_sz / 12;
        pfuncs.reserve(count);
        fn_starts.reserve(count * 2);
        for (size_t i = 0; i < count; ++i) {
            uint32_t b = 0, e = 0;
            std::memcpy(&b, p + i * 12, 4);
            std::memcpy(&e, p + i * 12 + 4, 4);
            if (b == 0 && e == 0) break;
            if (e > b) {
                pfuncs.push_back({b, e});
                fn_starts.insert(b);
            }
        }
        std::sort(pfuncs.begin(), pfuncs.end(),
            [](const FuncRange& a, const FuncRange& b) { return a.begin < b.begin; });
        return !pfuncs.empty();
    }

    bool IsInData(uintptr_t rva) const {
        return rva >= data_va && rva < data_va + data_sz;
    }

    bool FindFuncBounds(uintptr_t rva, uintptr_t& outBegin, uintptr_t& outEnd) const {
        size_t lo = 0, hi = pfuncs.size();
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (rva < pfuncs[mid].begin) hi = mid;
            else if (rva >= pfuncs[mid].end) lo = mid + 1;
            else {
                outBegin = pfuncs[mid].begin;
                outEnd = pfuncs[mid].end;
                return true;
            }
        }
        return false;
    }

    uintptr_t FindRdataString(const char* needle) const {
        size_t nlen = std::strlen(needle);
        if (nlen == 0 || nlen > rdata_sz) return 0;
        const uint8_t* hay = base + rdata_va;
        const uint8_t* end = hay + rdata_sz - nlen;
        for (const uint8_t* p = hay; p <= end; ++p) {
            if (*p == static_cast<uint8_t>(needle[0]) && std::memcmp(p, needle, nlen) == 0) {
                return rdata_va + static_cast<uintptr_t>(p - hay);
            }
        }
        return 0;
    }

    // Find LEA reg, [rip + disp32] (48/4C 8D modrm disp32) targeting strRva in [startRva, endRva)
    std::vector<uintptr_t> FindStringXrefs(const char* needle, uintptr_t startRva = 0, uintptr_t endRva = 0) const {
        std::vector<uintptr_t> out;
        uintptr_t strRva = FindRdataString(needle);
        if (!strRva) return out;

        uintptr_t s = (startRva >= text_va) ? startRva : text_va;
        uintptr_t e = (endRva > s && endRva <= text_va + text_sz) ? endRva : (text_va + text_sz);
        if (e < s + 7) return out;

        for (uintptr_t rva = s; rva + 7 <= e; ++rva) {
            uint8_t rex = base[rva];
            if ((rex == 0x48 || rex == 0x4C) && base[rva + 1] == 0x8D && (base[rva + 2] & 0xC7) == 0x05) {
                int32_t disp = 0;
                std::memcpy(&disp, base + rva + 3, 4);
                uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
                if (tgt == strRva) {
                    out.push_back(rva);
                }
            }
        }
        return out;
    }

    uintptr_t FindFuncByString(const char* needle, uintptr_t* outBegin = nullptr, uintptr_t* outEnd = nullptr) const {
        auto hits = FindStringXrefs(needle);
        if (hits.empty()) return 0;
        uintptr_t b = 0, e = 0;
        if (!FindFuncBounds(hits[0], b, e)) return 0;
        if (outBegin) *outBegin = b;
        if (outEnd) *outEnd = e;
        return b;
    }

    uintptr_t FindLeaDataAfter(uintptr_t fromRva, size_t maxBytes, uint8_t matchRex = 0, uint8_t matchModRm = 0) const {
        uintptr_t end = std::min<uintptr_t>(text_va + text_sz, fromRva + maxBytes);
        for (uintptr_t rva = fromRva; rva + 7 <= end; ++rva) {
            uint8_t rex = base[rva];
            if ((rex == 0x48 || rex == 0x4C) && base[rva + 1] == 0x8D && (base[rva + 2] & 0xC7) == 0x05) {
                if (matchRex && rex != matchRex) continue;
                if (matchModRm && base[rva + 2] != matchModRm) continue;
                int32_t disp = 0;
                std::memcpy(&disp, base + rva + 3, 4);
                uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
                if (IsInData(tgt)) return tgt;
            }
        }
        return 0;
    }

    std::vector<uintptr_t> FindCallsInRange(uintptr_t startRva, uintptr_t endRva, uint32_t minCalleeSize = 0) const {
        std::vector<uintptr_t> out;
        uintptr_t s = std::max<uintptr_t>(startRva, text_va);
        uintptr_t e = std::min<uintptr_t>(endRva, text_va + text_sz);
        for (uintptr_t rva = s; rva + 5 <= e; ++rva) {
            if (base[rva] == 0xE8) {
                int32_t disp = 0;
                std::memcpy(&disp, base + rva + 1, 4);
                uintptr_t tgt = rva + 5 + static_cast<intptr_t>(disp);
                if (tgt < 0xFFFFFFFFu && fn_starts.count(static_cast<uint32_t>(tgt))) {
                    if (minCalleeSize > 0) {
                        uintptr_t cb = 0, ce = 0;
                        if (!FindFuncBounds(tgt, cb, ce) || (ce - cb) < minCalleeSize) continue;
                    }
                    out.push_back(tgt);
                }
            }
        }
        return out;
    }

    bool ValidateHookPrologue(uintptr_t fnRva) const {
        if (fnRva < text_va || fnRva + 24 > text_va + text_sz) return false;
        // Sanity: reject trivial 1-byte RET/INT3 stubs within first 17 bytes
        for (size_t i = 0; i < 16; ++i) {
            if (base[fnRva + i] == 0xCC) return false;
        }
        return true;
    }
};

} // namespace detail

inline bool ResolveEngineOffsets() {
    auto& o = Offsets();
    if (o.resolved) return o.core_ready;
    o.resolved = true;

    uintptr_t modBase = GetExeBase();
    detail::PeView pe;
    if (!pe.Parse(modBase)) {
        o.mode = "fallback_passthrough";
        SS_LOG_ERR("EngineResolver: Failed to parse sinking_star.exe PE headers");
        return false;
    }
    o.pe_timestamp = pe.pe_timestamp;

    bool forceDynamic = false;
    char envBuf[32] = {};
    if (GetEnvironmentVariableA("SINKING_STAR_FORCE_DYNAMIC_RESOLVE", envBuf, sizeof(envBuf)) > 0) {
        if (envBuf[0] == '1' || envBuf[0] == 't' || envBuf[0] == 'T') forceDynamic = true;
    }

    // Tier 1: Exact verified BuildID 27506648 fast path
    if (!forceDynamic && pe.pe_timestamp == kExpectedPeTimestamp) {
        o.mode                         = "exact_27506648";
        o.fn_compute_graphics_settings = rva::kFnComputeGraphicsSettings;
        o.fn_switch_graphics_settings  = rva::kFnSwitchGraphicsSettings;
        o.fn_compute_rt_resolution     = 0x001d81f0;
        o.fn_populate_bind_viewpoint_c = rva::kFnPopulateBindViewpointC;
        o.fn_render_frame              = rva::kFnRenderFrame;
        o.fn_evaluate_camera_pose      = rva::kFnEvaluateCameraPose;
        o.fn_load_level_wrapper        = rva::kFnLoadLevelWrapper;

        o.active_graphics_settings     = rva::kActiveGraphicsSettings;
        o.main_color_target            = rva::kMainColorTarget;
        o.main_depth_target            = rva::kMainDepthTarget;
        o.context3                     = rva::kContext3;
        o.d3d_context_ptr              = rva::kD3DContextPtr;
        o.current_window_ptr           = rva::kContext3 + 0x68;

        o.render_resolution_override   = rva::kRenderResolutionOverride;
        o.custom_render_width          = rva::kCustomRenderWidth;
        o.custom_render_height         = rva::kCustomRenderHeight;
        o.display_width                = rva::kDisplayWidth;
        o.display_height               = rva::kDisplayHeight;
        o.viewport_width               = rva::kViewportWidth;
        o.viewport_height              = rva::kViewportHeight;
        o.viewport_offset_x            = rva::kViewportOffsetX;
        o.viewport_offset_y            = rva::kViewportOffsetY;

        o.menu_msaa_mode               = rva::kMenuMsaaMode;
        o.gameplay_em_ptr              = rva::kGameplayEntityManagerPtr;
        o.menu_em_ptr                  = rva::kMenuEntityManagerPtr;
        o.frame_index                  = rva::kFrameIndex;
        o.scene_luminance              = rva::kSceneLuminance;
        o.main_window_ptr              = rva::kMainWindowPtr;

        o.core_ready = true;
        SS_LOG_INFO("EngineResolver: Tier-1 exact match (timestamp=%u, mode=%s)", o.pe_timestamp, o.mode.c_str());
        return true;
    }

    // Tier 2: Multi-version dynamic resolver via .rdata string xrefs + .pdata + RIP-relative decoding
    SS_LOG_INFO("EngineResolver: Running Tier-2 dynamic multi-version resolver (timestamp=%u, forceDynamic=%d)",
        pe.pe_timestamp, forceDynamic ? 1 : 0);

    // 1. SwitchGraphicsSettings + ComputeGraphicsSettings + ActiveGraphicsSettings + MainColor/Depth targets
    uintptr_t swB = 0, swE = 0;
    auto swHits = pe.FindStringXrefs("[Graphics] Switched settings: %");
    if (!swHits.empty() && pe.FindFuncBounds(swHits[0], swB, swE)) {
        o.fn_switch_graphics_settings = swB;
        auto calls = pe.FindCallsInRange(swB, swHits[0], 0x200);
        if (!calls.empty()) {
            o.fn_compute_graphics_settings = calls.back();
        }
        o.active_graphics_settings = pe.FindLeaDataAfter(swB, 0x100);

        auto mctHits = pe.FindStringXrefs("main_color_target", swB, swE);
        if (!mctHits.empty()) {
            o.main_color_target = pe.FindLeaDataAfter(mctHits[0], 0x48, 0x48, 0x15);
            if (!o.main_color_target) o.main_color_target = pe.FindLeaDataAfter(mctHits[0], 0x48);
        }
        auto mdtHits = pe.FindStringXrefs("main_depth_target", swB, swE);
        if (!mdtHits.empty()) {
            o.main_depth_target = pe.FindLeaDataAfter(mdtHits[0], 0x48, 0x48, 0x15);
            if (!o.main_depth_target) o.main_depth_target = pe.FindLeaDataAfter(mdtHits[0], 0x48);
        }
    }

    // 2. InitGraphics -> Context3 + D3DContextPtr + fallback ComputeGraphicsSettings
    uintptr_t igB = 0, igE = 0;
    auto igHits = pe.FindStringXrefs("[Graphics] Startup settings: %");
    if (!igHits.empty() && pe.FindFuncBounds(igHits[0], igB, igE)) {
        o.context3 = pe.FindLeaDataAfter(igB, 0x220, 0x48, 0x35);
        if (o.context3) {
            o.d3d_context_ptr = o.context3 + 0x80;
            o.current_window_ptr = o.context3 + 0x68;
        }
        if (!o.fn_compute_graphics_settings) {
            auto calls = pe.FindCallsInRange(igB, igHits[0], 0x200);
            if (!calls.empty()) o.fn_compute_graphics_settings = calls.back();
        }
    }

    // 3. ComputeRenderTargetResolution -> custom_render_w/h, display_w/h, viewport_*
    auto rzHits = pe.FindStringXrefs("Render target resolution: % x %");
    if (!rzHits.empty()) {
        auto calls = pe.FindCallsInRange(rzHits[0] > 0x240 ? rzHits[0] - 0x240 : pe.text_va, rzHits[0], 0x550);
        if (!calls.empty()) {
            uintptr_t crtB = 0, crtE = 0;
            if (pe.FindFuncBounds(calls.front(), crtB, crtE)) {
                o.fn_compute_rt_resolution = crtB;
                std::vector<uintptr_t> movRaxData;
                uintptr_t scanEnd = std::min<uintptr_t>(crtE, crtB + 0x120);
                for (uintptr_t rva = crtB; rva + 7 <= scanEnd; ++rva) {
                    if (pe.base[rva] == 0x48 && pe.base[rva + 1] == 0x8B && pe.base[rva + 2] == 0x05) {
                        int32_t disp = 0;
                        std::memcpy(&disp, pe.base + rva + 3, 4);
                        uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
                        if (pe.IsInData(tgt)) movRaxData.push_back(tgt);
                    }
                }
                if (movRaxData.size() >= 2 && movRaxData[1] == movRaxData[0] + 8) {
                    o.custom_render_width = movRaxData[0];
                    o.custom_render_height = movRaxData[1];
                    o.render_resolution_override = movRaxData[0] - 9;
                }
                o.display_height = pe.FindLeaDataAfter(crtB, 0x120, 0x48, 0x05);
                o.display_width  = pe.FindLeaDataAfter(crtB, 0x120, 0x48, 0x0D);
                if (o.display_height && o.display_width == o.display_height + 8) {
                    o.viewport_offset_x = o.display_height - 0x08;
                    o.viewport_offset_y = o.display_height - 0x0C;
                    o.viewport_width    = o.display_height - 0x10;
                    o.viewport_height   = o.display_height - 0x14;
                }
            }
        }
    }

    // 4. PopulateBindViewpointC
    o.fn_populate_bind_viewpoint_c = pe.FindFuncByString("Failed to invert frame_reflected_world_to_proj_m");
    if (!o.fn_populate_bind_viewpoint_c) {
        o.fn_populate_bind_viewpoint_c = pe.FindFuncByString("vp_framebuffer_color");
    }

    // 5. RenderFrame
    o.fn_render_frame = pe.FindFuncByString("Trying to render % ocean materials at once, but ");
    if (!o.fn_render_frame) {
        o.fn_render_frame = pe.FindFuncByString("There were % Ocean_Maps that will share the fina");
    }

    // 6. Optional automation hooks: EvaluateCameraPose & LoadLevelWrapper
    o.fn_evaluate_camera_pose = pe.FindFuncByString("Tried to camera_z_lock to %, but that entity doe");
    uintptr_t llB = 0, llE = 0;
    if (pe.FindFuncByString("Unable to load level '%'!\n", &llB, &llE)) {
        o.fn_load_level_wrapper = llB;
        uintptr_t scanEnd = std::min<uintptr_t>(llE, llB + 0x80);
        for (uintptr_t rva = llB; rva + 7 <= scanEnd; ++rva) {
            if (pe.base[rva] == 0x48 && pe.base[rva + 1] == 0x89 && pe.base[rva + 2] == 0x35) {
                int32_t disp = 0;
                std::memcpy(&disp, pe.base + rva + 3, 4);
                uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
                if (pe.IsInData(tgt)) {
                    o.gameplay_em_ptr = tgt;
                    break;
                }
            }
        }
    }

    bool coreFuncsOk =
        pe.ValidateHookPrologue(o.fn_compute_graphics_settings) &&
        pe.ValidateHookPrologue(o.fn_switch_graphics_settings) &&
        pe.ValidateHookPrologue(o.fn_populate_bind_viewpoint_c) &&
        pe.ValidateHookPrologue(o.fn_render_frame);
    bool coreGlobalsOk =
        o.active_graphics_settings != 0 &&
        o.main_color_target != 0 &&
        o.main_depth_target != 0 &&
        o.context3 != 0;

    if (coreFuncsOk && coreGlobalsOk) {
        o.core_ready = true;
        o.mode = "dynamic_aob_xref";
        SS_LOG_INFO(
            "EngineResolver: Tier-2 dynamic resolve OK! switch=0x%llx compute=0x%llx bindVP=0x%llx render=0x%llx "
            "evalCam=0x%llx loadLvl=0x%llx | activeGS=0x%llx mainColor=0x%llx mainDepth=0x%llx ctx3=0x%llx dispW=0x%llx gpEM=0x%llx",
            (unsigned long long)o.fn_switch_graphics_settings,
            (unsigned long long)o.fn_compute_graphics_settings,
            (unsigned long long)o.fn_populate_bind_viewpoint_c,
            (unsigned long long)o.fn_render_frame,
            (unsigned long long)o.fn_evaluate_camera_pose,
            (unsigned long long)o.fn_load_level_wrapper,
            (unsigned long long)o.active_graphics_settings,
            (unsigned long long)o.main_color_target,
            (unsigned long long)o.main_depth_target,
            (unsigned long long)o.context3,
            (unsigned long long)o.display_width,
            (unsigned long long)o.gameplay_em_ptr);
        return true;
    }

    // Tier 3: Safe pass-through fallback (never crash game on incompatible future build!)
    o.core_ready = false;
    o.mode = "fallback_passthrough";
    SS_LOG_WARN(
        "EngineResolver: Incompatible sinking_star.exe build (timestamp=%u). Running in safe transparent DXGI passthrough! "
        "(switch=0x%llx compute=0x%llx bindVP=0x%llx render=0x%llx activeGS=0x%llx mainColor=0x%llx mainDepth=0x%llx ctx3=0x%llx)",
        pe.pe_timestamp,
        (unsigned long long)o.fn_switch_graphics_settings,
        (unsigned long long)o.fn_compute_graphics_settings,
        (unsigned long long)o.fn_populate_bind_viewpoint_c,
        (unsigned long long)o.fn_render_frame,
        (unsigned long long)o.active_graphics_settings,
        (unsigned long long)o.main_color_target,
        (unsigned long long)o.main_depth_target,
        (unsigned long long)o.context3);
    return false;
}

} // namespace ss
