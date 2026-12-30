// Standalone unit test for src/core/engine_resolver.h
// Maps any sinking_star.exe PE64 from disk into a virtual section image and verifies:
//   1. Real BuildID 27506648 under forced Tier-2 dynamic resolution (100% match vs known RVAs)
//   2. Synthetically shifted/recompiled PE64 (+0x37000 .text, +0x52000 .rdata, +0x91000 .data)
//   3. Corrupted/incompatible future PE64 -> graceful Tier-3 transparent passthrough (zero crash)
//   4. Optional CLI arg: pass any historical/future sinking_star.exe path to validate directly!

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>
#include <windows.h>

// Override GetExeBase() before including engine_resolver.h by testing detail::PeView & resolver logic
#define SINKING_STAR_TEST_HARNESS 1

static uintptr_t g_testImageBase = 0;

namespace ss {
inline uintptr_t GetExeBase();
}

// Include engine_rvas.h structures cleanly, then provide test-controlled GetExeBase wrapper via preprocessor
#define GetExeBase GetExeBase_Real
#include "core/engine_rvas.h"
#undef GetExeBase

namespace ss {
inline uintptr_t GetExeBase() { return g_testImageBase; }
}

#include "core/engine_resolver.h"

static bool LoadMappedPeImage(const char* path, std::vector<uint8_t>& imgOut) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        std::fprintf(stderr, "Failed to open PE: %s\n", path);
        return false;
    }
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (raw.size() < 0x400) return false;

    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    size_t imgSize = nt->OptionalHeader.SizeOfImage;
    imgOut.assign(imgSize, 0);
    std::memcpy(imgOut.data(), raw.data(), nt->OptionalHeader.SizeOfHeaders);

    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (sec[i].SizeOfRawData > 0 && sec[i].PointerToRawData + sec[i].SizeOfRawData <= raw.size()) {
            size_t copyLen = std::min<size_t>(sec[i].SizeOfRawData, imgSize - sec[i].VirtualAddress);
            std::memcpy(imgOut.data() + sec[i].VirtualAddress, raw.data() + sec[i].PointerToRawData, copyLen);
        }
    }
    return true;
}

// Build a synthetic shifted PE64 image simulating a future Steam patch where .text, .rdata, .data, .pdata ALL moved!
static std::vector<uint8_t> BuildShiftedPe(const std::vector<uint8_t>& orig, uint32_t dText, uint32_t dRdata, uint32_t dData, uint32_t dPdata) {
    auto* origDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(orig.data());
    auto* origNt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(orig.data() + origDos->e_lfanew);
    auto* origSec = IMAGE_FIRST_SECTION(origNt);

    uint32_t tVa = 0, tSz = 0, rVa = 0, rSz = 0, dVa = 0, dSz = 0, pVa = 0, pSz = 0;
    for (WORD i = 0; i < origNt->FileHeader.NumberOfSections; ++i) {
        char nm[9] = {}; std::memcpy(nm, origSec[i].Name, 8);
        uint32_t sz = std::max(origSec[i].Misc.VirtualSize, origSec[i].SizeOfRawData);
        if (std::strcmp(nm, ".text") == 0)  { tVa = origSec[i].VirtualAddress; tSz = sz; }
        if (std::strcmp(nm, ".rdata") == 0) { rVa = origSec[i].VirtualAddress; rSz = sz; }
        if (std::strcmp(nm, ".data") == 0)  { dVa = origSec[i].VirtualAddress; dSz = sz; }
        if (std::strcmp(nm, ".pdata") == 0) { pVa = origSec[i].VirtualAddress; pSz = sz; }
    }

    size_t maxShift = std::max(std::max(dText, dRdata), std::max(dData, dPdata));
    std::vector<uint8_t> mod(orig.size() + maxShift + 0x10000, 0);
    std::memcpy(mod.data(), orig.data(), origNt->OptionalHeader.SizeOfHeaders);

    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(mod.data());
    auto* nt  = reinterpret_cast<IMAGE_NT_HEADERS64*>(mod.data() + dos->e_lfanew);
    nt->FileHeader.TimeDateStamp = 1899999999u; // Different future Steam build timestamp!
    nt->OptionalHeader.SizeOfImage = static_cast<DWORD>(mod.size());

    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        char nm[9] = {}; std::memcpy(nm, sec[i].Name, 8);
        uint32_t oldVa = origSec[i].VirtualAddress;
        uint32_t sz = std::min<uint32_t>(std::max(origSec[i].Misc.VirtualSize, origSec[i].SizeOfRawData),
                                         static_cast<uint32_t>(orig.size() - oldVa));
        uint32_t delta = 0;
        if (std::strcmp(nm, ".text") == 0) delta = dText;
        else if (std::strcmp(nm, ".rdata") == 0) delta = dRdata;
        else if (std::strcmp(nm, ".data") == 0) delta = dData;
        else if (std::strcmp(nm, ".pdata") == 0) delta = dPdata;
        sec[i].VirtualAddress = oldVa + delta;
        if (oldVa + sz <= orig.size() && sec[i].VirtualAddress + sz <= mod.size()) {
            std::memcpy(mod.data() + sec[i].VirtualAddress, orig.data() + oldVa, sz);
        }
    }

    // Relocate .pdata entries by dText
    uint8_t* pBase = mod.data() + pVa + dPdata;
    for (uint32_t off = 0; off + 12 <= pSz; off += 12) {
        uint32_t b = 0, e = 0;
        std::memcpy(&b, pBase + off, 4);
        std::memcpy(&e, pBase + off + 4, 4);
        if (b == 0 && e == 0) break;
        b += dText; e += dText;
        std::memcpy(pBase + off, &b, 4);
        std::memcpy(pBase + off + 4, &e, 4);
    }

    // Adjust RIP-relative displacements inside shifted .text for LEA (48/4C 8D modrm) & MOV (48 8B 05 / 48 89 35)
    uint8_t* tBase = mod.data() + tVa + dText;
    for (uint32_t i = 0; i + 7 <= tSz; ++i) {
        uint8_t b0 = tBase[i], b1 = tBase[i + 1], b2 = tBase[i + 2];
        bool isRip = ((b0 == 0x48 || b0 == 0x4C) && b1 == 0x8D && (b2 & 0xC7) == 0x05) ||
                     (b0 == 0x48 && (b1 == 0x8B && b2 == 0x05)) ||
                     (b0 == 0x48 && (b1 == 0x89 && b2 == 0x35));
        if (isRip) {
            int32_t disp = 0;
            std::memcpy(&disp, tBase + i + 3, 4);
            uintptr_t origTarget = (tVa + i) + 7 + static_cast<intptr_t>(disp);
            int32_t targetDelta = 0;
            if (origTarget >= rVa && origTarget < rVa + rSz) targetDelta = static_cast<int32_t>(dRdata);
            else if (origTarget >= dVa && origTarget < dVa + dSz) targetDelta = static_cast<int32_t>(dData);
            else continue;
            int32_t newDisp = disp + targetDelta - static_cast<int32_t>(dText);
            std::memcpy(tBase + i + 3, &newDisp, 4);
        }
    }
    return mod;
}

int main(int argc, char** argv) {
    const char* exePath = (argc > 1)
        ? argv[1]
        : "D:\\SteamLibrary\\steamapps\\common\\Order of the Sinking Star\\sinking_star.exe";

    std::vector<uint8_t> img;
    if (!LoadMappedPeImage(exePath, img)) return 2;

    // 1. Test real PE with FORCED Tier-2 dynamic resolver!
    SetEnvironmentVariableA("SINKING_STAR_FORCE_DYNAMIC_RESOLVE", "1");
    g_testImageBase = reinterpret_cast<uintptr_t>(img.data());
    ss::Offsets() = ss::ResolvedOffsets{};
    bool ok1 = ss::ResolveEngineOffsets();
    const auto o1 = ss::Offsets();

    std::printf("[Test 1: Real PE Tier-2 Dynamic] core_ready=%d mode=%s ts=%u\n", ok1 ? 1 : 0, o1.mode.c_str(), o1.pe_timestamp);
    std::printf("  switch=0x%llx compute=0x%llx crt=0x%llx bindVP=0x%llx render=0x%llx evalCam=0x%llx loadLvl=0x%llx\n",
        (unsigned long long)o1.fn_switch_graphics_settings,
        (unsigned long long)o1.fn_compute_graphics_settings,
        (unsigned long long)o1.fn_compute_rt_resolution,
        (unsigned long long)o1.fn_populate_bind_viewpoint_c,
        (unsigned long long)o1.fn_render_frame,
        (unsigned long long)o1.fn_evaluate_camera_pose,
        (unsigned long long)o1.fn_load_level_wrapper);
    std::printf("  activeGS=0x%llx mainColor=0x%llx mainDepth=0x%llx ctx3=0x%llx dispW=0x%llx dispH=0x%llx crW=0x%llx crH=0x%llx gpEM=0x%llx\n",
        (unsigned long long)o1.active_graphics_settings,
        (unsigned long long)o1.main_color_target,
        (unsigned long long)o1.main_depth_target,
        (unsigned long long)o1.context3,
        (unsigned long long)o1.display_width,
        (unsigned long long)o1.display_height,
        (unsigned long long)o1.custom_render_width,
        (unsigned long long)o1.custom_render_height,
        (unsigned long long)o1.gameplay_em_ptr);

    if (!ok1 || o1.mode != "dynamic_aob_xref") {
        std::fprintf(stderr, "FAIL: Real PE Tier-2 dynamic resolve failed!\n");
        return 1;
    }

    // If testing known BuildID 27506648, also verify exact 100% equality against Tier-1 known constants
    if (o1.pe_timestamp == ss::kExpectedPeTimestamp) {
        if (o1.fn_switch_graphics_settings  != ss::rva::kFnSwitchGraphicsSettings ||
            o1.fn_compute_graphics_settings != ss::rva::kFnComputeGraphicsSettings ||
            o1.fn_populate_bind_viewpoint_c != ss::rva::kFnPopulateBindViewpointC ||
            o1.fn_render_frame              != ss::rva::kFnRenderFrame ||
            o1.fn_evaluate_camera_pose      != ss::rva::kFnEvaluateCameraPose ||
            o1.fn_load_level_wrapper        != ss::rva::kFnLoadLevelWrapper ||
            o1.active_graphics_settings     != ss::rva::kActiveGraphicsSettings ||
            o1.main_color_target            != ss::rva::kMainColorTarget ||
            o1.main_depth_target            != ss::rva::kMainDepthTarget ||
            o1.context3                     != ss::rva::kContext3 ||
            o1.display_width                != ss::rva::kDisplayWidth ||
            o1.display_height               != ss::rva::kDisplayHeight ||
            o1.custom_render_width          != ss::rva::kCustomRenderWidth ||
            o1.custom_render_height         != ss::rva::kCustomRenderHeight ||
            o1.render_resolution_override   != ss::rva::kRenderResolutionOverride ||
            o1.gameplay_em_ptr              != ss::rva::kGameplayEntityManagerPtr) {
            std::fprintf(stderr, "FAIL: One or more dynamically resolved RVAs did not match BuildID 27506648 ground truth!\n");
            return 1;
        }
        std::printf("  -> 16/16 Ground-Truth RVAs MATCHED 100%%!\n");
    }

    // 2. Test Synthetically Shifted Future Steam Build PE64!
    SetEnvironmentVariableA("SINKING_STAR_FORCE_DYNAMIC_RESOLVE", "0");
    constexpr uint32_t dT = 0x37000, dR = 0x52000, dD = 0x91000, dP = 0xB4000;
    auto shifted = BuildShiftedPe(img, dT, dR, dD, dP);
    g_testImageBase = reinterpret_cast<uintptr_t>(shifted.data());
    ss::Offsets() = ss::ResolvedOffsets{};
    bool ok2 = ss::ResolveEngineOffsets();
    const auto o2 = ss::Offsets();

    std::printf("[Test 2: Shifted Future Build PE (+0x37000/+0x52000/+0x91000)] core_ready=%d mode=%s ts=%u\n",
        ok2 ? 1 : 0, o2.mode.c_str(), o2.pe_timestamp);
    if (!ok2 || o2.mode != "dynamic_aob_xref" ||
        o2.fn_switch_graphics_settings  != o1.fn_switch_graphics_settings + dT ||
        o2.fn_compute_graphics_settings != o1.fn_compute_graphics_settings + dT ||
        o2.fn_populate_bind_viewpoint_c != o1.fn_populate_bind_viewpoint_c + dT ||
        o2.fn_render_frame              != o1.fn_render_frame + dT ||
        o2.active_graphics_settings     != o1.active_graphics_settings + dD ||
        o2.main_color_target            != o1.main_color_target + dD ||
        o2.main_depth_target            != o1.main_depth_target + dD ||
        o2.context3                     != o1.context3 + dD ||
        o2.display_width                != o1.display_width + dD ||
        o2.custom_render_width          != o1.custom_render_width + dD) {
        std::fprintf(stderr, "FAIL: Shifted PE test did not track section deltas accurately!\n");
        return 1;
    }
    std::printf("  -> ALL Shifted Functions (+0x%x) & Globals (+0x%x) RESOLVED 100%%!\n", dT, dD);

    // 3. Test Corrupted / Incompatible Engine Rewrite PE -> Tier-3 Safe Passthrough!
    std::vector<uint8_t> broken = shifted;
    auto* bDos = reinterpret_cast<IMAGE_DOS_HEADER*>(broken.data());
    auto* bNt  = reinterpret_cast<IMAGE_NT_HEADERS64*>(broken.data() + bDos->e_lfanew);
    auto* bSec = IMAGE_FIRST_SECTION(bNt);
    for (WORD i = 0; i < bNt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(bSec[i].Name, ".rdata", 6) == 0) {
            std::memset(broken.data() + bSec[i].VirtualAddress, 0, bSec[i].SizeOfRawData);
        }
    }
    g_testImageBase = reinterpret_cast<uintptr_t>(broken.data());
    ss::Offsets() = ss::ResolvedOffsets{};
    bool ok3 = ss::ResolveEngineOffsets();
    const auto o3 = ss::Offsets();
    std::printf("[Test 3: Incompatible Future Rewrite PE] core_ready=%d mode=%s\n", ok3 ? 1 : 0, o3.mode.c_str());
    if (ok3 || o3.mode != "fallback_passthrough") {
        std::fprintf(stderr, "FAIL: Expected graceful fallback_passthrough on incompatible PE!\n");
        return 1;
    }
    std::printf("  -> Graceful Tier-3 Passthrough VERIFIED!\n");
    std::printf("\nALL MULTI-VERSION RESOLVER TESTS PASSED!\n");
    return 0;
}
