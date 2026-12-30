#pragma once

#include <cstdint>
#include <cstring>
#include <windows.h>

namespace ss {

// Clean, generic x86-64 prologue hook installer for Jai / Win64 functions.
// Decodes standard Win64 prologue instructions (push, sub rsp, mov reg/stack, mov eax imm32,
// sub rsp rax, and relocates `call rel32` e.g. __chkstk with ZERO clobbered registers!)
// up to >= 14 bytes, then patches a 14-byte absolute indirect jump (FF 25 00 00 00 00 <addr64>).
struct JaiHook {
    void*    target = nullptr;
    void*    trampoline = nullptr;
    uint8_t  orig_bytes[32] = {};
    size_t   patch_len = 0;
    bool     installed = false;

    static size_t DecodePrologueInsn(const uint8_t* p, bool& outIsCallRel32) {
        outIsCallRel32 = false;
        uint8_t b0 = p[0];

        // 1-byte push r64 (50..57) or nop (90)
        if ((b0 >= 0x50 && b0 <= 0x57) || b0 == 0x90) return 1;
        // REX.B push r8..r15 (41 50..57)
        if (b0 == 0x41 && p[1] >= 0x50 && p[1] <= 0x57) return 2;
        // mov eax, imm32 (B8 imm32)
        if (b0 == 0xB8) return 5;
        // call rel32 (E8 rel32, e.g. __chkstk)
        if (b0 == 0xE8) { outIsCallRel32 = true; return 5; }
        // REX.W (48 / 49 / 4C / 4D) common prologue ops
        if (b0 == 0x48 || b0 == 0x49 || b0 == 0x4C || b0 == 0x4D) {
            uint8_t op = p[1];
            uint8_t modrm = p[2];
            // sub rsp, imm8 (48 83 EC imm8)
            if (b0 == 0x48 && op == 0x83 && modrm == 0xEC) return 4;
            // sub rsp, imm32 (48 81 EC imm32)
            if (b0 == 0x48 && op == 0x81 && modrm == 0xEC) return 7;
            // mov reg, reg / sub reg, reg (89 / 8B / 29 with mod == 11)
            if ((op == 0x89 || op == 0x8B || op == 0x29) && (modrm & 0xC0) == 0xC0) return 3;
            // mov [rsp + disp8], reg  (48/4C 89 modrm 24 disp8) where mod==01, rm==100 (SIB=0x24)
            if (op == 0x89 && (modrm & 0xC7) == 0x44 && p[3] == 0x24) return 5;
            // mov [rsp + disp32], reg (48/4C 89 modrm 24 disp32) where mod==10, rm==100 (SIB=0x24)
            if (op == 0x89 && (modrm & 0xC7) == 0x84 && p[3] == 0x24) return 8;
        }
        return 0;
    }

    static bool CanHookPrologue(const void* targetAddr) {
        if (!targetAddr) return false;
        const auto* p = static_cast<const uint8_t*>(targetAddr);
        size_t off = 0;
        while (off < 14 && off < 30) {
            bool isCall = false;
            size_t len = DecodePrologueInsn(p + off, isCall);
            if (len == 0) return false;
            off += len;
        }
        return off >= 14 && off <= 30;
    }

    bool Install(void* targetAddr, void* detourAddr, void** outOriginal) {
        if (installed || !targetAddr || !detourAddr) return false;

        const auto* src = static_cast<const uint8_t*>(targetAddr);
        size_t stolen = 0;
        while (stolen < 14 && stolen < 30) {
            bool isCall = false;
            size_t len = DecodePrologueInsn(src + stolen, isCall);
            if (len == 0) return false;
            stolen += len;
        }
        if (stolen < 14 || stolen > 30) return false;

        uint8_t* tramp = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 128, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!tramp) return false;

        std::memcpy(orig_bytes, src, stolen);
        patch_len = stolen;

        // Emit relocated instructions into trampoline
        size_t srcPos = 0;
        size_t dstPos = 0;
        while (srcPos < stolen) {
            bool isCall = false;
            size_t len = DecodePrologueInsn(src + srcPos, isCall);
            if (isCall) {
                int32_t rel = 0;
                std::memcpy(&rel, src + srcPos + 1, 4);
                uint64_t callTarget = reinterpret_cast<uint64_t>(src + srcPos + 5) + static_cast<int64_t>(rel);
                // Zero-clobber absolute call:
                //   FF 15 02 00 00 00   call qword ptr [rip+2]
                //   EB 08               jmp short +8
                //   <uint64 callTarget>
                tramp[dstPos + 0] = 0xFF;
                tramp[dstPos + 1] = 0x15;
                tramp[dstPos + 2] = 0x02;
                tramp[dstPos + 3] = 0x00;
                tramp[dstPos + 4] = 0x00;
                tramp[dstPos + 5] = 0x00;
                tramp[dstPos + 6] = 0xEB;
                tramp[dstPos + 7] = 0x08;
                std::memcpy(tramp + dstPos + 8, &callTarget, 8);
                dstPos += 16;
            } else {
                std::memcpy(tramp + dstPos, src + srcPos, len);
                dstPos += len;
            }
            srcPos += len;
        }

        // Append jmp qword ptr [rip+0] -> targetAddr + stolen
        tramp[dstPos + 0] = 0xFF;
        tramp[dstPos + 1] = 0x25;
        tramp[dstPos + 2] = 0x00;
        tramp[dstPos + 3] = 0x00;
        tramp[dstPos + 4] = 0x00;
        tramp[dstPos + 5] = 0x00;
        uint64_t resumeAddr = reinterpret_cast<uint64_t>(targetAddr) + stolen;
        std::memcpy(tramp + dstPos + 6, &resumeAddr, 8);
        dstPos += 14;
        FlushInstructionCache(GetCurrentProcess(), tramp, dstPos);

        DWORD oldProt = 0;
        if (!VirtualProtect(targetAddr, stolen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            VirtualFree(tramp, 0, MEM_RELEASE);
            return false;
        }

        uint8_t patch[32];
        std::memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xFF;
        patch[1] = 0x25;
        patch[2] = 0x00;
        patch[3] = 0x00;
        patch[4] = 0x00;
        patch[5] = 0x00;
        uint64_t detour64 = reinterpret_cast<uint64_t>(detourAddr);
        std::memcpy(patch + 6, &detour64, 8);
        std::memcpy(targetAddr, patch, stolen);

        DWORD dummy = 0;
        VirtualProtect(targetAddr, stolen, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), targetAddr, stolen);

        target = targetAddr;
        trampoline = tramp;
        installed = true;
        if (outOriginal) *outOriginal = tramp;
        return true;
    }

    void Uninstall() {
        if (!installed || !target || patch_len == 0) return;
        DWORD oldProt = 0;
        if (VirtualProtect(target, patch_len, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(target, orig_bytes, patch_len);
            DWORD dummy = 0;
            VirtualProtect(target, patch_len, oldProt, &dummy);
            FlushInstructionCache(GetCurrentProcess(), target, patch_len);
        }
        if (trampoline) {
            VirtualFree(trampoline, 0, MEM_RELEASE);
            trampoline = nullptr;
        }
        patch_len = 0;
        installed = false;
    }
};

// Generic COM vtable entry hook helper
inline bool HookVtableSlot(void* comObj, size_t slotIndex, void* newFn, void** outOrigFn) {
    if (!comObj || !newFn) return false;
    void** vtbl = *reinterpret_cast<void***>(comObj);
    if (!vtbl) return false;
    if (vtbl[slotIndex] == newFn) return true; // already hooked
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slotIndex], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    if (outOrigFn && *outOrigFn == nullptr) {
        *outOrigFn = vtbl[slotIndex];
    }
    vtbl[slotIndex] = newFn;
    DWORD dummy = 0;
    VirtualProtect(&vtbl[slotIndex], sizeof(void*), oldProt, &dummy);
    return true;
}

} // namespace ss
