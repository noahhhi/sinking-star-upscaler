#pragma once

#include <cstdint>
#include <cstring>
#include <windows.h>

namespace ss {

// Clean x64 trampoline installer specifically verified for Jai's 17-byte non-RIP-relative prologues:
//   41 57             push r15
//   41 56             push r14
//   41 55             push r13
//   41 54             push r12
//   56                push rsi
//   57                push rdi
//   55                push rbp
//   53                push rbx
//   b8 XX XX XX XX    mov eax, imm32
// Total = 17 bytes (zero RIP-relative instructions!), replaced with a 14-byte
// absolute indirect jump (FF 25 00 00 00 00 <addr64>) + 3 NOPs.
struct JaiHook {
    void*    target = nullptr;
    void*    trampoline = nullptr;
    uint8_t  orig_bytes[17] = {};
    bool     installed = false;

    bool Install(void* targetAddr, void* detourAddr, void** outOriginal) {
        if (installed || !targetAddr || !detourAddr) return false;

        static const uint8_t kExpectedPrefix[13] = {
            0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
            0x56, 0x57, 0x55, 0x53, 0xB8
        };
        if (std::memcmp(targetAddr, kExpectedPrefix, sizeof(kExpectedPrefix)) != 0) {
            return false;
        }

        uint8_t* tramp = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!tramp) return false;

        std::memcpy(orig_bytes, targetAddr, 17);
        std::memcpy(tramp, orig_bytes, 17);

        // Append jmp qword ptr [rip+0] -> targetAddr + 17
        tramp[17] = 0xFF;
        tramp[18] = 0x25;
        tramp[19] = 0x00;
        tramp[20] = 0x00;
        tramp[21] = 0x00;
        tramp[22] = 0x00;
        uint64_t resumeAddr = reinterpret_cast<uint64_t>(targetAddr) + 17;
        std::memcpy(tramp + 23, &resumeAddr, 8);
        FlushInstructionCache(GetCurrentProcess(), tramp, 32);

        DWORD oldProt = 0;
        if (!VirtualProtect(targetAddr, 17, PAGE_EXECUTE_READWRITE, &oldProt)) {
            VirtualFree(tramp, 0, MEM_RELEASE);
            return false;
        }

        uint8_t patch[17] = {
            0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,
            0, 0, 0, 0, 0, 0, 0, 0,
            0x90, 0x90, 0x90
        };
        uint64_t detour64 = reinterpret_cast<uint64_t>(detourAddr);
        std::memcpy(patch + 6, &detour64, 8);
        std::memcpy(targetAddr, patch, 17);

        DWORD dummy = 0;
        VirtualProtect(targetAddr, 17, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), targetAddr, 17);

        target = targetAddr;
        trampoline = tramp;
        installed = true;
        if (outOriginal) *outOriginal = tramp;
        return true;
    }

    void Uninstall() {
        if (!installed || !target) return;
        DWORD oldProt = 0;
        if (VirtualProtect(target, 17, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(target, orig_bytes, 17);
            DWORD dummy = 0;
            VirtualProtect(target, 17, oldProt, &dummy);
            FlushInstructionCache(GetCurrentProcess(), target, 17);
        }
        if (trampoline) {
            VirtualFree(trampoline, 0, MEM_RELEASE);
            trampoline = nullptr;
        }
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
