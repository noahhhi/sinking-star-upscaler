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

struct GraphicsSettingsLayout {
    int32_t mode = 0x00;
    int32_t ocean_count = 0x08;
    int32_t volumetric_fog_size = 0x10;
    int32_t reflection_width = 0x20;
    int32_t reflection_height = 0x28;
    int32_t reflection_count = 0x30;
    int32_t omni_shadow_resolution = 0x38;
    int32_t spot_shadow_resolution = 0x40;
    int32_t soft_shadows = 0x48;
    int32_t msaa = 0x49;
    int32_t evsm_size = 0x4c;
    int32_t shadow_size = 0x50;
    int32_t shore_and_fft_size = 0x54;
    int32_t shore_dilate_radius = -1; // -1 if absent in older build
    int32_t enable_ao = 0x5c;
    int32_t enable_local_shadows = 0x5d;
    int32_t enable_bloom = 0x5e;
    int32_t enable_fxaa = 0x5f;
    bool    reflected = false;
};

struct ResolvedOffsets {
    bool        resolved = false;
    bool        core_ready = false;
    bool        menu_ready = false;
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

    // Native Graphics Menu integration (100% dynamically resolved via "menu_msaa_mode_%")
    uintptr_t fn_array_add_menu_item       = 0;
    uintptr_t fn_handle_menu_left_right    = 0;
    uintptr_t fn_handle_menu_up_down       = 0;
    uintptr_t fn_handle_menu_confirm       = 0;
    uintptr_t current_menu_page            = 0;
    uintptr_t gfx_selected_id              = 0;
    uintptr_t gfx_visible_mask             = 0;
    uintptr_t ui_language                  = 0; // uint16_t: 0=EN, 9=ZH-TW, 10=ZH-CN
    int64_t   gfx_page_id                  = 1;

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

    // Dynamically reflected struct layouts (populated via Jai Type_Info_Struct!)
    GraphicsSettingsLayout gs_layout;
    int32_t d3d_cmdlist_offset = 0x20;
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
    uintptr_t preferred_image_base = 0;
    uintptr_t image_size = 0;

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
        preferred_image_base = static_cast<uintptr_t>(nt->OptionalHeader.ImageBase);
        image_size = static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage);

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

    bool IsInRdata(uintptr_t rva) const {
        return rva >= rdata_va && rva < rdata_va + rdata_sz;
    }

    // Converts a 64-bit pointer embedded inside .rdata (relocated at runtime OR preferred base offline) to RVA
    bool PtrToRva(uint64_t ptr, uintptr_t& outRva) const {
        uintptr_t liveBase = reinterpret_cast<uintptr_t>(base);
        if (ptr >= liveBase && ptr < liveBase + image_size) {
            outRva = static_cast<uintptr_t>(ptr - liveBase);
            return true;
        }
        if (preferred_image_base && ptr >= preferred_image_base && ptr < preferred_image_base + image_size) {
            outRva = static_cast<uintptr_t>(ptr - preferred_image_base);
            return true;
        }
        return false;
    }

    // Generic Jai Type_Info_Struct reflection: reads exact member byte offsets directly from the binary!
    // Jai Type_Info_Struct layout: +0x00 tag(u32==7), +0x08 runtime_size(s64), +0x10 name(JaiString),
    // +0x40 members.count(s64), +0x48 members.data(*Member, 64-byte stride: {JaiString name, Type_Info*, s64 offset}).
    bool ReflectJaiStruct(const char* structName, std::vector<std::pair<std::string, int32_t>>& outFields) const {
        outFields.clear();
        size_t nlen = std::strlen(structName);
        if (nlen == 0 || rdata_sz < 0x60) return false;

        // Scan 8-byte-aligned positions in .rdata for Type_Info_Struct matching structName
        for (uintptr_t rva = rdata_va; rva + 0x50 <= rdata_va + rdata_sz; rva += 8) {
            uint32_t tagLo = 0;
            std::memcpy(&tagLo, base + rva, 4);
            if (tagLo != 7u) continue; // Type_Info_Tag.STRUCT == 7

            int64_t nameCnt = 0;
            uint64_t namePtr = 0;
            std::memcpy(&nameCnt, base + rva + 0x10, 8);
            if (static_cast<size_t>(nameCnt) != nlen) continue;
            std::memcpy(&namePtr, base + rva + 0x18, 8);

            uintptr_t nameRva = 0;
            if (!PtrToRva(namePtr, nameRva) || nameRva + nlen > image_size) continue;
            if (std::memcmp(base + nameRva, structName, nlen) != 0) continue;

            int64_t memCnt = 0;
            uint64_t memPtr = 0;
            std::memcpy(&memCnt, base + rva + 0x40, 8);
            std::memcpy(&memPtr, base + rva + 0x48, 8);
            if (memCnt <= 0 || memCnt > 256) continue;

            uintptr_t memRva = 0;
            if (!PtrToRva(memPtr, memRva) || memRva + static_cast<size_t>(memCnt) * 64 > image_size) continue;

            for (int64_t i = 0; i < memCnt; ++i) {
                uintptr_t m = memRva + static_cast<size_t>(i) * 64;
                int64_t fCnt = 0, fOff = 0;
                uint64_t fPtr = 0;
                std::memcpy(&fCnt, base + m + 0x00, 8);
                std::memcpy(&fPtr, base + m + 0x08, 8);
                std::memcpy(&fOff, base + m + 0x18, 8);
                uintptr_t fRva = 0;
                if (fCnt > 0 && fCnt <= 128 && fOff >= 0 && fOff < 0x100000 &&
                    PtrToRva(fPtr, fRva) && fRva + static_cast<size_t>(fCnt) <= image_size) {
                    outFields.emplace_back(
                        std::string(reinterpret_cast<const char*>(base + fRva), static_cast<size_t>(fCnt)),
                        static_cast<int32_t>(fOff));
                }
            }
            if (!outFields.empty()) return true;
        }
        return false;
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

inline void ResolveJaiReflectionAndMenu(const detail::PeView& pe, ResolvedOffsets& o) {
    // A. Generic Jai Type_Info_Struct reflection for Graphics_Settings (zero hardcoded field offsets!)
    std::vector<std::pair<std::string, int32_t>> gsFields;
    if (pe.ReflectJaiStruct("Graphics_Settings", gsFields)) {
        o.gs_layout.shore_dilate_radius = -1;
        for (const auto& [name, off] : gsFields) {
            if      (name == "mode")                   o.gs_layout.mode = off;
            else if (name == "ocean_count")            o.gs_layout.ocean_count = off;
            else if (name == "volumetric_fog_size")    o.gs_layout.volumetric_fog_size = off;
            else if (name == "reflection_width")       o.gs_layout.reflection_width = off;
            else if (name == "reflection_height")      o.gs_layout.reflection_height = off;
            else if (name == "reflection_count")       o.gs_layout.reflection_count = off;
            else if (name == "omni_shadow_resolution") o.gs_layout.omni_shadow_resolution = off;
            else if (name == "spot_shadow_resolution") o.gs_layout.spot_shadow_resolution = off;
            else if (name == "soft_shadows")           o.gs_layout.soft_shadows = off;
            else if (name == "msaa")                   o.gs_layout.msaa = off;
            else if (name == "evsm_size")              o.gs_layout.evsm_size = off;
            else if (name == "shadow_size")            o.gs_layout.shadow_size = off;
            else if (name == "shore_and_fft_size")     o.gs_layout.shore_and_fft_size = off;
            else if (name == "shore_dilate_radius")    o.gs_layout.shore_dilate_radius = off;
            else if (name == "enable_ao")              o.gs_layout.enable_ao = off;
            else if (name == "enable_local_shadows")   o.gs_layout.enable_local_shadows = off;
            else if (name == "enable_bloom")           o.gs_layout.enable_bloom = off;
            else if (name == "enable_fxaa")            o.gs_layout.enable_fxaa = off;
        }
        o.gs_layout.reflected = true;
        SS_LOG_INFO("EngineResolver(JaiRTTI): Graphics_Settings reflected (%zu fields): msaa=+0x%x enable_ao=+0x%x enable_fxaa=+0x%x",
            gsFields.size(), o.gs_layout.msaa, o.gs_layout.enable_ao, o.gs_layout.enable_fxaa);
    }

    std::vector<std::pair<std::string, int32_t>> d3dFields;
    if (pe.ReflectJaiStruct("Render_Context_D3D", d3dFields)) {
        for (const auto& [name, off] : d3dFields) {
            if (name == "command_list_allocation") {
                o.d3d_cmdlist_offset = off;
                break;
            }
        }
    }

    // B. Generic Native Graphics Menu Resolver (anchored solely to .rdata string "menu_msaa_mode_%")
    auto msaaHits = pe.FindStringXrefs("menu_msaa_mode_%");
    if (msaaHits.empty()) return;
    uintptr_t msaaXref = msaaHits[0];
    uintptr_t dmB = 0, dmE = 0;
    if (!pe.FindFuncBounds(msaaXref, dmB, dmE)) return;

    // 1. Scan backwards <=0x40 bytes for menu_msaa_mode (48 8B 05) and gfx_visible_mask (8B 05)
    uintptr_t backStart = (msaaXref > dmB + 0x40) ? (msaaXref - 0x40) : dmB;
    for (uintptr_t rva = backStart; rva + 7 <= msaaXref; ++rva) {
        if (pe.base[rva] == 0x48 && pe.base[rva + 1] == 0x8B && pe.base[rva + 2] == 0x05) {
            int32_t disp = 0;
            std::memcpy(&disp, pe.base + rva + 3, 4);
            uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
            if (pe.IsInData(tgt)) o.menu_msaa_mode = tgt;
        } else if (pe.base[rva] == 0x8B && pe.base[rva + 1] == 0x05 &&
                   (rva == 0 || (pe.base[rva - 1] != 0x48 && pe.base[rva - 1] != 0x4C && pe.base[rva - 1] != 0x44))) {
            int32_t disp = 0;
            std::memcpy(&disp, pe.base + rva + 2, 4);
            uintptr_t tgt = rva + 6 + static_cast<intptr_t>(disp);
            if (pe.IsInData(tgt)) o.gfx_visible_mask = tgt;
        }
    }

    // 2. Scan forwards from msaaXref for `mov dword [rsp+disp32], 5` (C7 84 24 xx xx xx xx 05 00 00 00)
    //    followed by `call array_add_menu_item` and `mov r9d/eax, [rip+gfx_selected_id]`
    uintptr_t fwdEnd = std::min<uintptr_t>(dmE, msaaXref + 0x480);
    for (uintptr_t rva = msaaXref + 0x120; rva + 16 <= fwdEnd; ++rva) {
        if (pe.base[rva] == 0xC7 && pe.base[rva + 1] == 0x84 && pe.base[rva + 2] == 0x24 &&
            pe.base[rva + 7] == 0x05 && pe.base[rva + 8] == 0x00 && pe.base[rva + 9] == 0x00 && pe.base[rva + 10] == 0x00) {
            for (uintptr_t r2 = rva + 11; r2 + 12 <= std::min<uintptr_t>(fwdEnd, rva + 0x60); ++r2) {
                if (pe.base[r2] == 0xE8) {
                    int32_t rel = 0;
                    std::memcpy(&rel, pe.base + r2 + 1, 4);
                    uintptr_t tgt = r2 + 5 + static_cast<intptr_t>(rel);
                    if (pe.fn_starts.count(static_cast<uint32_t>(tgt))) {
                        o.fn_array_add_menu_item = tgt;
                        uintptr_t r3 = r2 + 5;
                        if (pe.base[r3] == 0x44 && pe.base[r3 + 1] == 0x8B && pe.base[r3 + 2] == 0x0D) {
                            int32_t disp = 0;
                            std::memcpy(&disp, pe.base + r3 + 3, 4);
                            uintptr_t sel = r3 + 7 + static_cast<intptr_t>(disp);
                            if (pe.IsInData(sel)) o.gfx_selected_id = sel;
                        } else if (pe.base[r3] == 0x8B && pe.base[r3 + 1] == 0x05) {
                            int32_t disp = 0;
                            std::memcpy(&disp, pe.base + r3 + 2, 4);
                            uintptr_t sel = r3 + 6 + static_cast<intptr_t>(disp);
                            if (pe.IsInData(sel)) o.gfx_selected_id = sel;
                        }
                        break;
                    }
                }
            }
            if (o.fn_array_add_menu_item) break;
        }
    }

    if (!o.fn_array_add_menu_item || !o.gfx_selected_id || !o.gfx_visible_mask || !o.menu_msaa_mode) {
        return;
    }

    // 3. Find all functions (other than draw_menus) referencing gfx_selected_id
    std::vector<std::pair<uintptr_t, uintptr_t>> selFuncs;
    std::unordered_set<uintptr_t> seenFns;
    uintptr_t textEnd = pe.text_va + pe.text_sz;
    for (uintptr_t rva = pe.text_va; rva + 7 <= textEnd; ++rva) {
        uint8_t b0 = pe.base[rva], b1 = pe.base[rva + 1], b2 = pe.base[rva + 2];
        if ((b0 == 0x48 || b0 == 0x4C || b0 == 0x44) && (b1 == 0x8B || b1 == 0x89) && (b2 & 0xC7) == 0x05) {
            int32_t disp = 0;
            std::memcpy(&disp, pe.base + rva + 3, 4);
            if (rva + 7 + static_cast<intptr_t>(disp) == o.gfx_selected_id) {
                uintptr_t fb = 0, fe = 0;
                if (pe.FindFuncBounds(rva, fb, fe) && fb != dmB && seenFns.insert(fb).second) {
                    selFuncs.emplace_back(fb, fe);
                }
            }
        }
    }

    for (const auto& [fb, fe] : selFuncs) {
        bool hasMsaa = false, hasMask = false;
        uintptr_t selRefRva = 0;
        for (uintptr_t rva = fb; rva + 7 <= fe; ++rva) {
            uint8_t b0 = pe.base[rva], b1 = pe.base[rva + 1], b2 = pe.base[rva + 2];
            if ((b0 == 0x48 || b0 == 0x4C) && (b1 == 0x8B || b1 == 0x89) && (b2 & 0xC7) == 0x05) {
                int32_t disp = 0;
                std::memcpy(&disp, pe.base + rva + 3, 4);
                uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
                if (tgt == o.menu_msaa_mode) hasMsaa = true;
                if (tgt == o.gfx_selected_id && !selRefRva) selRefRva = rva;
            }
            if (b0 == 0x85 && b1 == 0x05) {
                int32_t disp = 0;
                std::memcpy(&disp, pe.base + rva + 2, 4);
                if (rva + 6 + static_cast<intptr_t>(disp) == o.gfx_visible_mask) hasMask = true;
            } else if (b0 == 0x83 && b1 == 0x3D) {
                int32_t disp = 0;
                std::memcpy(&disp, pe.base + rva + 2, 4);
                if (rva + 7 + static_cast<intptr_t>(disp) == o.gfx_visible_mask) hasMask = true;
            }
        }
        if (hasMsaa) {
            o.fn_handle_menu_left_right = fb;
            // Decode current_menu_page and gfx_page_id straight from the function's own switch jump table!
            for (uintptr_t rva = fb; rva + 7 <= std::min<uintptr_t>(fe, fb + 0x50); ++rva) {
                if (pe.base[rva] == 0x48 && pe.base[rva + 1] == 0x8B && pe.base[rva + 2] == 0x05) {
                    int32_t disp = 0;
                    std::memcpy(&disp, pe.base + rva + 3, 4);
                    uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
                    if (pe.IsInData(tgt)) o.current_menu_page = tgt;
                }
                if (pe.base[rva] == 0x4C && pe.base[rva + 1] == 0x8D && pe.base[rva + 2] == 0x05 && selRefRva) {
                    int32_t disp = 0;
                    std::memcpy(&disp, pe.base + rva + 3, 4);
                    uintptr_t jtab = rva + 7 + static_cast<intptr_t>(disp);
                    if (pe.IsInRdata(jtab) && jtab + 24 <= pe.rdata_va + pe.rdata_sz) {
                        for (int idx = 0; idx < 6; ++idx) {
                            int32_t jrel = 0;
                            std::memcpy(&jrel, pe.base + jtab + idx * 4, 4);
                            uintptr_t jtgt = jtab + static_cast<intptr_t>(jrel);
                            if (jtgt >= selRefRva - 4 && jtgt <= selRefRva + 4) {
                                o.gfx_page_id = idx;
                                break;
                            }
                        }
                    }
                }
            }
            // Also resolve ui_language (first `movzwl [rip+disp32], eax` = 0F B7 05 inside fn_lr prologue)
            for (uintptr_t rva = fb; rva + 7 <= std::min<uintptr_t>(fe, fb + 0x90); ++rva) {
                if (pe.base[rva] == 0x0F && pe.base[rva + 1] == 0xB7 && pe.base[rva + 2] == 0x05) {
                    int32_t disp = 0;
                    std::memcpy(&disp, pe.base + rva + 3, 4);
                    uintptr_t tgt = rva + 7 + static_cast<intptr_t>(disp);
                    if (pe.IsInData(tgt)) {
                        o.ui_language = tgt;
                        break;
                    }
                }
            }
        } else if (hasMask) {
            o.fn_handle_menu_up_down = fb;
        }
    }

    // Optional: identify handle_menu_confirm (remaining func referencing both gfx_selected_id and current_menu_page)
    if (o.current_menu_page) {
        for (const auto& [fb, fe] : selFuncs) {
            if (fb == o.fn_handle_menu_left_right || fb == o.fn_handle_menu_up_down) continue;
            for (uintptr_t rva = fb; rva + 7 <= std::min<uintptr_t>(fe, fb + 0x80); ++rva) {
                if (pe.base[rva] == 0x48 && pe.base[rva + 1] == 0x8B && pe.base[rva + 2] == 0x05) {
                    int32_t disp = 0;
                    std::memcpy(&disp, pe.base + rva + 3, 4);
                    if (rva + 7 + static_cast<intptr_t>(disp) == o.current_menu_page) {
                        o.fn_handle_menu_confirm = fb;
                        break;
                    }
                }
            }
            if (o.fn_handle_menu_confirm) break;
        }
    }

    o.menu_ready =
        pe.ValidateHookPrologue(o.fn_array_add_menu_item) &&
        pe.ValidateHookPrologue(o.fn_handle_menu_left_right) &&
        pe.ValidateHookPrologue(o.fn_handle_menu_up_down) &&
        o.current_menu_page != 0 && o.gfx_selected_id != 0 && o.gfx_visible_mask != 0;

    SS_LOG_INFO("EngineResolver(Menu): ready=%d pageVar=0x%llx(gfxId=%lld) mask=0x%llx sel=0x%llx | addItem=0x%llx lr=0x%llx ud=0x%llx confirm=0x%llx",
        o.menu_ready ? 1 : 0,
        (unsigned long long)o.current_menu_page, (long long)o.gfx_page_id,
        (unsigned long long)o.gfx_visible_mask, (unsigned long long)o.gfx_selected_id,
        (unsigned long long)o.fn_array_add_menu_item, (unsigned long long)o.fn_handle_menu_left_right,
        (unsigned long long)o.fn_handle_menu_up_down, (unsigned long long)o.fn_handle_menu_confirm);
}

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
        ResolveJaiReflectionAndMenu(pe, o);
        SS_LOG_INFO("EngineResolver: Tier-1 exact match (timestamp=%u, mode=%s, menu=%d)", o.pe_timestamp, o.mode.c_str(), o.menu_ready ? 1 : 0);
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
                // Do not guess viewport_* relative to display_height (layout varies across versions);
                // UpscalerManager uses exact SwapChain (0, 0, displayW, displayH) cleanly!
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

    // 6b. Generic Jai Type_Info_Struct reflection + dynamic Native Graphics Menu discovery
    ResolveJaiReflectionAndMenu(pe, o);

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
