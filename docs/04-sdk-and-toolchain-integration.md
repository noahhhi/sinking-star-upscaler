# 04 — Upscaler SDKs, Proxy Chaining, Shader Compilers & Build Recipe

All paths, binary versions, PE export tables, calling conventions, and C++/COM ABIs below were empirically verified read-only on this machine (**Windows 11 x64 Build 26100/26300**, **NVIDIA GeForce RTX 5090 D**, Driver `621.47` / `32.0.16.2147`). No game files were modified.

---

## 1. Local Toolchain & Verified `llvm-mingw` Build Recipe

### 1.1 C++20 Compiler & Binary Utilities
`llvm-mingw` (`clang++` **23.1.2**, UCRT x86_64 target `x86_64-w64-windows-gnu`) is available locally (not on global `PATH`; invoke by explicit path or prepend to `PATH` in build scripts):

- **Toolchain Root**: `C:\Users\noah_\Documents\Codex\2026-10-06\steam-flash-vrr\tools\llvm-mingw\llvm-mingw-20260922-ucrt-x86_64`
- **Key Binaries (`bin\`)**:
  - `clang++.exe` / `x86_64-w64-mingw32-clang++.exe` (`clang version 23.1.2`)
  - `ld.lld.exe` (PE/COFF linker with full `.def` ordinal & alias support)
  - `llvm-readobj.exe`, `llvm-objdump.exe`, `llvm-dlltool.exe`, `gendef.exe`, `llvm-rc.exe`, `windres.exe`
- **Bundled D3D12/DXGI Headers (`include\`)**:
  - `d3d12.h`, `d3d12sdklayers.h`, `dxgi1_6.h`, `d3dcompiler.h`, `d3dkmthk.h`
  - **COM Aggregate-Return ABI (`WIDL_EXPLICIT_AGGREGATE_RETURNS`)**: `llvm-mingw`'s `widl`-generated headers (`d3d12.h`) automatically enable `WIDL_EXPLICIT_AGGREGATE_RETURNS` in C++, emitting the MSVC-compatible hidden out-pointer (`virtual D3D12_RESOURCE_DESC* GetDesc(D3D12_RESOURCE_DESC* __ret) = 0`) wrapped by an inline value-returning overload (`res->GetDesc()`, `heap->GetCPUDescriptorHandleForHeapStart()`). Verified to compile and execute cleanly against retail `D3D12Core.dll`.

### 1.2 Verified Zero-Dependency Proxy DLL Build Command (PowerShell)
In PowerShell (`pwsh`), linker flags containing commas **must be quoted** (`"-Wl,-Bstatic"`, `"-Wl,-Bdynamic"`), otherwise PowerShell splits them at `,` as array arguments.

```powershell
$ErrorActionPreference = "Stop"
$LlvmBin = "C:\Users\noah_\Documents\Codex\2026-10-06\steam-flash-vrr\tools\llvm-mingw\llvm-mingw-20260922-ucrt-x86_64\bin"
$DxcExe  = "C:\Users\noah_\Documents\Codex\2026-11-12\dmc5-upscaler-benchmark\downloads\OptiScaler-master\OptiScaler\shaders\shader_tools\dxc.exe"

New-Item -ItemType Directory -Force -Path "build" | Out-Null

# 1. Precompile SM 6.0+ compute shaders to signed DXIL (.cso / .dxil)
& $DxcExe -T cs_6_0 -E CSMain -O3 -WX "src\shaders\motion_vectors.hlsl" -Fo "build\motion_vectors.dxil"
if ($LASTEXITCODE -ne 0) { throw "DXC compilation failed" }

# 2. Compile self-contained x64 proxy DLL (static libc++, libunwind, winpthreads; UCRT only)
& "$LlvmBin\clang++.exe" `
    -std=c++20 -O2 -s -Wall -Wextra -Wno-unused-parameter `
    -DNOMINMAX -DWIN32_LEAN_AND_MEAN -DUNICODE -D_UNICODE `
    -shared `
    -static-libgcc -static-libstdc++ "-Wl,-Bstatic" -lpthread "-Wl,-Bdynamic" `
    "src\dllmain.cpp" "src\dxgi.def" `
    -ldxguid -luser32 -ladvapi32 -lgdi32 `
    -o "build\dxgi.dll"
if ($LASTEXITCODE -ne 0) { throw "clang++ link failed" }

# 3. Audit PE exports & verify zero non-OS DLL imports
& "$LlvmBin\llvm-readobj.exe" --coff-exports "build\dxgi.dll"
& "$LlvmBin\llvm-readobj.exe" --coff-imports "build\dxgi.dll"
```

### 1.3 Smoke Compile Verification Results (`build/smoke_test.dll`)
Tested and verified on this machine (temporary binaries cleaned after verification):
1. **Stripped binary size**: `346,112 bytes` (`-O2 -s`).
2. **PE Imports (`llvm-readobj --coff-imports`)**: Imports **only** `KERNEL32.dll` and Windows 11 OS `api-ms-win-crt-*.dll` UCRT forwarders — **zero** `libc++.dll`, `libunwind.dll`, or `libwinpthread-1.dll` runtime dependencies.
3. **Ordinal & Alias Fidelity**: `.def` lines of the form `D3D12CreateDevice = Proxy_D3D12CreateDevice @101` and `stub_Ordinal99 @99 NONAME` placed `D3D12CreateDevice` at exact ordinal `#101` (`GetProcAddress(h, MAKEINTRESOURCEA(101)) == GetProcAddress(h, "D3D12CreateDevice")`) and created a real D3D12 device on RTX 5090 D (`hr = 0x00000000`).
4. **Pure C++ Naked Forwarder Stubs (No MASM `.asm` Needed)**:
   `llvm-mingw` Clang `23.1.2` compiles `__attribute__((naked))` functions with inline RIP-relative jumps into a single 6-byte `ff 25 00 00 00 00` (`jmpq *g_real_fn(%rip)`), preserving all integer/XMM registers, stack alignment, and return addresses:
   ```cpp
   #define DEFINE_FORWARDER(name) \
       extern "C" void* real_##name = nullptr; \
       extern "C" __attribute__((naked)) void stub_##name() { \
           __asm__ volatile("jmp *%0" : : "m"(real_##name)); \
       }
   ```

---

## 2. HLSL Shader Compilers (Offline Signed DXIL & Runtime/Offline DXBC)

### 2.1 Windows Kits Check
- `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\` contains only WDK driver utilities (`stampinf.exe`, `drvcat.exe`, `apivalidator.exe`, etc.); `fxc.exe`, `dxc.exe`, `dxcompiler.dll`, and `d3dcompiler_47.dll` are **not** installed under `Windows Kits\10\bin`.

### 2.2 Verified Compilers Available on Disk

| Compiler / Library | Exact Path | Version | Output Format & Shader Models | Verification Status |
|---|---|---|---|---|
| **`dxc.exe` + `dxcompiler.dll` + `dxil.dll`** | `C:\Users\noah_\Documents\Codex\2026-11-12\dmc5-upscaler-benchmark\downloads\OptiScaler-master\OptiScaler\shaders\shader_tools\dxc.exe` | `1.9.2602.17` (`21d28f727`) | **Signed DXIL** (`cs_6_0` .. `cs_6_8`, `ps_6_x`, `vs_6_x`, `-enable-16bit-types`) | **PASS**: `dxil.dll` (`1.9.2602.17`) sits adjacent to `dxc.exe` and signs DXIL blobs automatically; retail `CreateComputePipelineState` returned `S_OK`. |
| **`fxc.exe`** | `C:\Users\noah_\Documents\Codex\2026-11-12\dmc5-upscaler-benchmark\downloads\OptiScaler-master\OptiScaler\shaders\shader_tools\fxc.exe` | `10.0.26100.7705` | **DXBC** (`cs_5_0`, `cs_5_1`, `vs_5_1`, `ps_5_1`) | Available for offline SM 5.0/5.1 compilation (`/T cs_5_1 /O3 /Fh ...`). |
| **`d3dcompiler_47.dll` (System32)** | `C:\Windows\System32\d3dcompiler_47.dll` (`4,669,440` bytes) | `10.0.26100.10248` | **DXBC** (`cs_5_0`, `cs_5_1`, `vs_5_1`, `ps_5_1`) via runtime `D3DCompile` | **PASS**: Loaded via `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)`, compiled `cs_5_1` in-memory (512 bytes), and `CreateComputePipelineState` returned `S_OK`. |

- **Recommendation**:
  - Use **`dxc.exe` (`1.9.2602.17`)** at build time to emit signed SM 6.0/6.2 DXIL embedded as `constexpr uint8_t[]` headers (or `-Fh` C header output directly: `dxc.exe -T cs_6_2 -E CSMain -O3 -Vn g_MotionVectorCS -Fh build/motion_vector_cs.h src/shaders/motion_vector.hlsl`).
  - Keep `System32\d3dcompiler_47.dll` (`D3DCompile` SM 5.1) as an optional hot-reload debug path during shader iteration.

---

## 3. Proxy DLL Deployment & Coexistence with `SCSKiller`

### 3.1 Target Game & Existing Hook Topology
- `sinking_star.exe` imports:
  - `dxgi.dll` by name (`CreateDXGIFactory2`, etc.)
  - `d3d12.dll` **by ordinal `#101` (`D3D12CreateDevice`) only**
- `<game>\d3d12.dll` is currently occupied by **SCSKiller** (`v1.4.11.0`, `mode=record`) alongside `scskiller.cfg`.

### 3.2 Exact `System32` Export & Ordinal Tables (Verified on Build 26100)

#### `C:\Windows\System32\dxgi.dll` (`10.0.26100.10248`, Ordinals `1..20`)
```def
LIBRARY dxgi
EXPORTS
    ApplyCompatResolutionQuirking      = stub_ApplyCompatResolutionQuirking      @1
    CompatString                       = stub_CompatString                       @2
    CompatValue                        = stub_CompatValue                        @3
    DXGIDumpJournal                    = stub_DXGIDumpJournal                    @4
    PIXBeginCapture                    = stub_PIXBeginCapture                    @5
    PIXEndCapture                      = stub_PIXEndCapture                      @6
    PIXGetCaptureState                 = stub_PIXGetCaptureState                 @7
    SetAppCompatStringPointer          = stub_SetAppCompatStringPointer          @8
    UpdateHMDEmulationStatus           = stub_UpdateHMDEmulationStatus           @9
    CreateDXGIFactory                  = Proxy_CreateDXGIFactory                 @10
    CreateDXGIFactory1                 = Proxy_CreateDXGIFactory1                @11
    CreateDXGIFactory2                 = Proxy_CreateDXGIFactory2                @12
    DXGID3D10CreateDevice              = stub_DXGID3D10CreateDevice              @13
    DXGID3D10CreateLayeredDevice       = stub_DXGID3D10CreateLayeredDevice       @14
    DXGID3D10GetLayeredDeviceSize      = stub_DXGID3D10GetLayeredDeviceSize      @15
    DXGID3D10RegisterLayers            = stub_DXGID3D10RegisterLayers            @16
    DXGIDeclareAdapterRemovalSupport   = stub_DXGIDeclareAdapterRemovalSupport   @17
    DXGIDisableVBlankVirtualization    = stub_DXGIDisableVBlankVirtualization    @18
    DXGIGetDebugInterface1             = stub_DXGIGetDebugInterface1             @19
    DXGIReportAdapterConfiguration     = stub_DXGIReportAdapterConfiguration     @20
```

#### `C:\Windows\System32\d3d12.dll` (`10.0.26100.10068`, Ordinals `99..117`)
```def
LIBRARY d3d12
EXPORTS
    stub_Ordinal99                                                               @99 NONAME
    SetAppCompatStringPointer          = stub_SetAppCompatStringPointer          @100
    D3D12CreateDevice                  = Proxy_D3D12CreateDevice                 @101
    D3D12GetDebugInterface             = stub_D3D12GetDebugInterface             @102
    D3D12CoreCreateLayeredDevice       = stub_D3D12CoreCreateLayeredDevice       @103
    D3D12CoreGetLayeredDeviceSize      = stub_D3D12CoreGetLayeredDeviceSize      @104
    D3D12CoreRegisterLayers            = stub_D3D12CoreRegisterLayers            @105
    D3D12CreateRootSignatureDeserializer = stub_D3D12CreateRootSignatureDeserializer @106
    D3D12CreateVersionedRootSignatureDeserializer = stub_D3D12CreateVersionedRootSignatureDeserializer @107
    D3D12DeviceRemovedExtendedData     = stub_D3D12DeviceRemovedExtendedData     @108
    D3D12EnableExperimentalFeatures    = stub_D3D12EnableExperimentalFeatures    @109
    D3D12GetInterface                  = Proxy_D3D12GetInterface                 @110
    D3D12PIXEventsReplaceBlock         = stub_D3D12PIXEventsReplaceBlock         @111
    D3D12PIXGetThreadInfo              = stub_D3D12PIXGetThreadInfo              @112
    D3D12PIXNotifyWakeFromFenceSignal  = stub_D3D12PIXNotifyWakeFromFenceSignal  @113
    D3D12PIXReportCounter              = stub_D3D12PIXReportCounter              @114
    D3D12SerializeRootSignature        = stub_D3D12SerializeRootSignature        @115
    D3D12SerializeVersionedRootSignature = stub_D3D12SerializeVersionedRootSignature @116
    GetBehaviorValue                   = stub_GetBehaviorValue                   @117
```

### 3.3 Recommended Integration Strategy: `dxgi.dll` Primary Proxy (with `d3d12.dll` Chaining Support)
Inspection of `C:\Users\noah_\.t3\projects\SCSKiller-native\proxy\proxy.cpp` and `sys_dxgi.h` confirms:
1. **Primary Deployment as `<game>\dxgi.dll` (Zero Conflict with SCSKiller)**:
   - `dxgi.dll` loads **at static import time** into `sinking_star.exe` without touching `<game>\d3d12.dll`.
   - Load real DXGI via full `GetSystemDirectoryW` path (`C:\Windows\System32\dxgi.dll`) and verify with `GetModuleFileNameW` that `.local` redirection did not return `self` (same pattern as `SCSKiller`'s `system_dxgi()`).
   - `SCSKiller`'s `frame_hooks()` in `proxy.cpp` explicitly checks `sys_vtable()` on `IDXGIFactory` and safely coexists with a game-directory `dxgi.dll` layer (`g_dxgi_layer = m != g_sysdxgi`).
   - Inside `CreateDXGIFactory2` (and `CreateSwapChainForHwnd` where `pDevice` in D3D12 is the game's `ID3D12CommandQueue*`!), our `dxgi.dll` captures the `ID3D12CommandQueue*`, retrieves the `ID3D12Device*` via `queue->GetDevice(IID_PPV_ARGS(&dev))` (or hooks `GetProcAddress(GetModuleHandleW(L"d3d12.dll"), MAKEINTRESOURCEA(101))` so device creation passes through both SCSKiller and us!).
2. **Alternative `d3d12.dll` Chaining**:
   - If deployed as `d3d12_sinkingstar.dll`, `SCSKiller` supports `next=d3d12_sinkingstar.dll` in `scskiller.cfg` (`[scskiller]` section), forwarding `D3D12CreateDevice` (`@101`) and all exports to `next` first. Note: if `scskiller.cfg` uses signed admission, modifying `scskiller.cfg` without re-signing will put SCSKiller into pass-through mode (`dxgi.dll` avoids touching `scskiller.cfg` altogether).
   - If deployed standalone as `d3d12.dll` (without SCSKiller), **ordinal `@101` (`D3D12CreateDevice`) and `@99 NONAME` are mandatory** because `sinking_star.exe` imports `d3d12.dll` strictly by ordinal `#101`.

---

## 4. NVIDIA NGX / DLSS Dynamic Loading (Zero `.lib`, Pure `llvm-mingw`)

### 4.1 Local Headers & Runtime Binaries
- **Reference Headers**: `C:\Users\noah_\Documents\Codex\2026-11-12\dmc5-upscaler-benchmark\downloads\OptiScaler-master\external\nvngx_dlss_sdk\` (`nvsdk_ngx.h`, `nvsdk_ngx_defs.h`, `nvsdk_ngx_params.h`, SDK API version `0x0000015`).
- **Driver NGX Core (`_nvngx.dll`)**:
  - Registry lookup (primary): `HKLM\SYSTEM\CurrentControlSet\Services\nvlddmkm\NGXCore` -> `NGXPath` (`REG_SZ`)
  - Registry lookup (fallback): `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` -> `FullPath` (`REG_SZ`)
  - Current resolved path on this machine: `C:\WINDOWS\System32\DriverStore\FileRepository\nv_dispi.inf_amd64_da51e5796702c926\_nvngx.dll` (`v32.0.16.2147`, `1,438,952` bytes).
- **DLSS Feature Binaries (`nvngx_dlss.dll`)**:
  - **NGX OTA Cache (automatic via `_nvngx.dll`)**: `C:\ProgramData\NVIDIA\NGX\models\dlss\versions\20318480\files\160_E658700.bin` (**DLSS 4.5 `v310.9.16.0`**, `74,187,376` bytes — includes 2nd-Gen Transformer Presets L & M and 1st-Gen Transformer Presets J & K).
  - **Local standalone `nvngx_dlss.dll` copies**: e.g. `D:\SteamLibrary\steamapps\common\Devil May Cry 5\nvngx_dlss.dll` (`v310.6.0.0`, `74,061,936` bytes). Pass any custom `nvngx_dlss.dll` directory via `NVSDK_NGX_FeatureCommonInfo::PathListInfo`.

### 4.2 Exact `_nvngx.dll` Export Signatures vs. SDK Header Wrappers
> **CRITICAL**: `nvsdk_ngx.h` declares static-library wrapper functions (`nvsdk_ngx_s.lib`) whose names and parameter order **differ** from `_nvngx.dll`'s actual PE exports! When loading `_nvngx.dll` dynamically via `GetProcAddress`, you **must** use the runtime export names and parameter signatures below (verified via `llvm-readobj --coff-exports` and live execution):

```cpp
// SDK version constant from nvsdk_ngx_defs.h
constexpr int NVSDK_NGX_VERSION_API = 0x0000015;
constexpr uint32_t NVSDK_NGX_Result_Success = 0x1;
constexpr int NVSDK_NGX_Feature_SuperSampling = 1;
constexpr int NVSDK_NGX_ENGINE_TYPE_CUSTOM = 0;

// Generic ProjectId / AppId accepted by _nvngx.dll when the game has no official NVIDIA AppID:
constexpr const char* kGenericNgxProjectId = "24480451-f00d-face-1304-0308dabad187";
constexpr unsigned long long kGenericNgxAppId = 0x24480451ULL;

// NOTE: In _nvngx.dll exports, InSDKVersion comes BEFORE InFeatureInfo!
// (In nvsdk_ngx.h's static wrapper, InFeatureInfo came before InSDKVersion.)
using PFN_NVSDK_NGX_D3D12_Init_Ext = uint32_t(__cdecl*)(
    unsigned long long InApplicationId,
    const wchar_t* InApplicationDataPath,
    ID3D12Device* InDevice,
    int InSDKVersion,                                  // 0x0000015
    const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo); // optional search paths & log callback

// Export name is "NVSDK_NGX_D3D12_Init_ProjectID" (NOT "..._Init_with_ProjectID"!)
using PFN_NVSDK_NGX_D3D12_Init_ProjectID = uint32_t(__cdecl*)(
    const char* InProjectId,
    int InEngineType,                                  // NVSDK_NGX_ENGINE_TYPE_CUSTOM (0)
    const char* InEngineVersion,                       // e.g. "1.0.0"
    const wchar_t* InApplicationDataPath,              // writable folder for NGX logs
    ID3D12Device* InDevice,
    int InSDKVersion,                                  // 0x0000015
    const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo);

using PFN_NVSDK_NGX_D3D12_GetCapabilityParameters = uint32_t(__cdecl*)(NgxParameterABI** OutParameters);
using PFN_NVSDK_NGX_D3D12_AllocateParameters      = uint32_t(__cdecl*)(NgxParameterABI** OutParameters);
using PFN_NVSDK_NGX_D3D12_DestroyParameters       = uint32_t(__cdecl*)(NgxParameterABI* InParameters);
using PFN_NVSDK_NGX_D3D12_GetScratchBufferSize    = uint32_t(__cdecl*)(
    int InFeatureId, const NgxParameterABI* InParameters, size_t* OutSizeInBytes);
using PFN_NVSDK_NGX_D3D12_CreateFeature           = uint32_t(__cdecl*)(
    ID3D12GraphicsCommandList* InCmdList, int InFeatureID,
    NgxParameterABI* InParameters, NVSDK_NGX_Handle** OutHandle);
using PFN_NVSDK_NGX_D3D12_EvaluateFeature         = uint32_t(__cdecl*)(
    ID3D12GraphicsCommandList* InCmdList, const NVSDK_NGX_Handle* InFeatureHandle,
    const NgxParameterABI* InParameters, void* InCallback /* nullptr */);
using PFN_NVSDK_NGX_D3D12_ReleaseFeature          = uint32_t(__cdecl*)(NVSDK_NGX_Handle* InHandle);

// NOTE: _nvngx.dll's Shutdown1 takes TWO parameters (OutRemaining), unlike the 1-arg SDK wrapper!
using PFN_NVSDK_NGX_D3D12_Shutdown1               = uint32_t(__cdecl*)(
    ID3D12Device* InDevice, unsigned int* OutRemaining);
```

### 4.3 CRITICAL `llvm-mingw` vs. MSVC C++ Vtable ABI Fix for `NVSDK_NGX_Parameter`
`_nvngx.dll` does **not** export `NVSDK_NGX_Parameter_SetF` / `SetUI` / `SetD3d12Resource` C functions — those only existed in NVIDIA's static `.lib`. Instead, `AllocateParameters` and `GetCapabilityParameters` return a pointer to an MSVC C++ object implementing `NVSDK_NGX_Parameter`.

Because `NVSDK_NGX_Parameter` declares **8 overloaded `virtual void Set(...)` methods** and **8 overloaded `virtual NVSDK_NGX_Result Get(...)` methods**, **MSVC reverses the vtable slot order within each overload group**, whereas `llvm-mingw` (`x86_64-w64-windows-gnu`, Itanium C++ ABI) lays out overloaded virtuals in forward declaration order! Calling `nvsdk_ngx_params.h`'s C++ `params->Set(...)` directly from `llvm-mingw` calls the wrong vtable slot (e.g., `Set(float)` hits `slot[1]` = `Set(ID3D12Resource*)` and crashes!).

**Empirically Verified `_nvngx.dll` Vtable Layout (100% round-trip verified on RTX 5090 D)**:
```cpp
struct NgxParameterVtbl {
    // MSVC reversed Set(...) overload group (slots 0..7):
    void     (__cdecl* SetVoidPointer)  (void* self, const char* name, void* val);               // [0]
    void     (__cdecl* SetD3d12Resource)(void* self, const char* name, ID3D12Resource* val);     // [1]
    void     (__cdecl* SetD3d11Resource)(void* self, const char* name, void* val);               // [2] (no-op in D3D12)
    void     (__cdecl* SetI)            (void* self, const char* name, int val);                 // [3]
    void     (__cdecl* SetUI)           (void* self, const char* name, unsigned int val);        // [4]
    void     (__cdecl* SetD)            (void* self, const char* name, double val);              // [5]
    void     (__cdecl* SetF)            (void* self, const char* name, float val);               // [6]
    void     (__cdecl* SetULL)          (void* self, const char* name, unsigned long long val);  // [7]

    // MSVC reversed Get(...) overload group (slots 8..15):
    uint32_t (__cdecl* GetVoidPointer)  (const void* self, const char* name, void** out);               // [8]
    uint32_t (__cdecl* GetD3d12Resource)(const void* self, const char* name, ID3D12Resource** out);     // [9]
    uint32_t (__cdecl* GetD3d11Resource)(const void* self, const char* name, void** out);               // [10]
    uint32_t (__cdecl* GetI)            (const void* self, const char* name, int* out);                 // [11]
    uint32_t (__cdecl* GetUI)           (const void* self, const char* name, unsigned int* out);        // [12]
    uint32_t (__cdecl* GetD)            (const void* self, const char* name, double* out);              // [13]
    uint32_t (__cdecl* GetF)            (const void* self, const char* name, float* out);               // [14]
    uint32_t (__cdecl* GetULL)          (const void* self, const char* name, unsigned long long* out);  // [15]

    // Non-overloaded method (slot 16):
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

    uint32_t Get(const char* k, void** v) const              { return vtbl->GetVoidPointer(this, k, v); }
    uint32_t Get(const char* k, ID3D12Resource** v) const    { return vtbl->GetD3d12Resource(this, k, v); }
    uint32_t Get(const char* k, int* v) const                { return vtbl->GetI(this, k, v); }
    uint32_t Get(const char* k, unsigned int* v) const       { return vtbl->GetUI(this, k, v); }
    uint32_t Get(const char* k, double* v) const             { return vtbl->GetD(this, k, v); }
    uint32_t Get(const char* k, float* v) const              { return vtbl->GetF(this, k, v); }
    uint32_t Get(const char* k, unsigned long long* v) const { return vtbl->GetULL(this, k, v); }
    void Reset()                                             { vtbl->Reset(this); }
};
```

### 4.4 DLSS Create Flags, DLSS 4 / 4.5 Transformer Presets & Per-Frame Parameters

#### Feature Creation (`NVSDK_NGX_D3D12_CreateFeature` with `NVSDK_NGX_Feature_SuperSampling = 1`)
- `"Width"` (`uint`): Internal render width (`renderW`)
- `"Height"` (`uint`): Internal render height (`renderH`)
- `"OutWidth"` (`uint`): Target upscaled output width (`displayW`)
- `"OutHeight"` (`uint`): Target upscaled output height (`displayH`)
- `"PerfQualityValue"` (`int` / `uint`): `0 = MaxPerf`, `1 = Balanced`, `2 = MaxQuality`, `3 = UltraPerformance`, `4 = UltraQuality`, `5 = DLAA` (note: map `UltraQuality` to `MaxQuality` if `CreateFeature` rejects `4`).
- `"DLSS.Feature.Create.Flags"` (`int` bitmask):
  - `NVSDK_NGX_DLSS_Feature_Flags_IsHDR          = (1 << 0)` (`0x01` — **enable**: we insert before `hdr_to_ldr` tonemap)
  - `NVSDK_NGX_DLSS_Feature_Flags_MVLowRes       = (1 << 1)` (`0x02` — **enable**: render-resolution motion vectors)
  - `NVSDK_NGX_DLSS_Feature_Flags_MVJittered     = (1 << 2)` (`0x04` — leave `0` if our MV shader computes unjittered clip-space reprojection)
  - `NVSDK_NGX_DLSS_Feature_Flags_DepthInverted  = (1 << 3)` (`0x08` — set according to engine depth buffer convention: `1` if reversed-Z `[1..0]`, `0` if standard `[0..1]`)
  - `NVSDK_NGX_DLSS_Feature_Flags_DoSharpening   = (1 << 5)` (`0x20` — deprecated in DLSS 3/4; keep `0`, use RCAS if desired)
  - `NVSDK_NGX_DLSS_Feature_Flags_AutoExposure   = (1 << 6)` (`0x40` — enable if no 1x1 exposure texture is bound, or pass engine exposure)
  - `NVSDK_NGX_DLSS_Feature_Flags_AlphaUpscaling = (1 << 7)` (`0x80`)
- **DLSS 4 / 4.5 Transformer Render Preset Hints** (set via `SetUI` **before** `CreateFeature` on `"DLSS.Hint.Render.Preset.DLAA"`, `"...Quality"`, `"...Balanced"`, `"...Performance"`, `"...UltraPerformance"`, `"...UltraQuality"`):
  - `0` = `Default`
  - `1..6` = `Preset_A` .. `Preset_F` (legacy CNN; removed in v310.x+)
  - **`10` = `NVSDK_NGX_DLSS_Hint_Render_Preset_J`** (1st-Gen Transformer, slightly less ghosting / sharper motion)
  - **`11` = `NVSDK_NGX_DLSS_Hint_Render_Preset_K`** (1st-Gen Transformer, default stability baseline for DLAA/Quality/Balanced)
  - **`12` = `NVSDK_NGX_DLSS_Hint_Render_Preset_L`** (2nd-Gen Transformer in DLSS 4.5 `v310.5+`, Ultra-Perf / high-detail model)
  - **`13` = `NVSDK_NGX_DLSS_Hint_Render_Preset_M`** (2nd-Gen Transformer in DLSS 4.5 `v310.5+`, Perf model)
  - **`0x00FFFFFF` = `NV_PRESET_LATEST`** (selects latest preset supported by loaded `nvngx_dlss.dll`)

#### Per-Frame Evaluation (`NVSDK_NGX_D3D12_EvaluateFeature`)
- `"Color"` (`ID3D12Resource*`): Linear HDR scene color (`D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`)
- `"Output"` (`ID3D12Resource*`): Upscaled HDR output (`D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS`, `D3D12_RESOURCE_STATE_UNORDERED_ACCESS`)
- `"Depth"` (`ID3D12Resource*`): Resolved single-sample depth (`D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`)
- `"MotionVectors"` (`ID3D12Resource*`): 2D velocity buffer (`DXGI_FORMAT_R16G16_FLOAT` or `R32G32_FLOAT`)
- `"MV.Scale.X"`, `"MV.Scale.Y"` (`float`): Multiplier converting stored MV values into **render-resolution pixel offsets** (`prevPixel - currPixel`). If MVs are already in render pixels, pass `1.0f, 1.0f`; if in UV `[0..1]`, pass `(float)renderW, (float)renderH` (with sign matching NGX top-left pixel space).
- `"Jitter.Offset.X"`, `"Jitter.Offset.Y"` (`float`): Sub-pixel camera jitter in **render-pixel units** `[-0.5, +0.5]`. (Ensure sign matches projection matrix offset: `proj[2][0] += 2.0f * jitterX / renderW`, `proj[2][1] -= 2.0f * jitterY / renderH` -> pass `-jitterX, -jitterY` or `+jitterX, +jitterY` per NGX convention verified in motion tests.)
- `"Reset"` (`int`): `1` on camera cut / resolution change / first frame, `0` otherwise.
- `"DLSS.Render.Subrect.Dimensions.Width"`, `"DLSS.Render.Subrect.Dimensions.Height"` (`uint`): `renderW`, `renderH`.
- `"DLSS.Pre.Exposure"` (`float`, default `1.0f`), `"DLSS.Exposure.Scale"` (`float`, default `1.0f`), `"ExposureTexture"` (`ID3D12Resource*`, optional 1x1 `R32_FLOAT`/`R16_FLOAT` exposure).
- `"DLSS.Input.Bias.Current.Color.Mask"` (`ID3D12Resource*`, optional `R8_UNORM` reactive/bias mask `[0..1]`).
- `"FrameTimeDeltaInMsec"` (`float`): Frame delta in milliseconds.
- **D3D12 State Note**: `CreateFeature` and `EvaluateFeature` record compute work onto an **open, recording** graphics/compute `ID3D12GraphicsCommandList*` and alter bound descriptor heaps / compute root signature — always restore the game's descriptor heaps and root signature afterward.

---

## 5. AMD FidelityFX API v2 (FSR 3.1.5 / 3.1.6 & FSR 4.1.2 INT8) Dynamic Loading

### 5.1 Local Headers & Runtime DLLs (Empirically Tested via `ffxQuery`)
- **Note on `OptiScaler-master\external\FidelityFX-SDK-v2`**: That folder is an unpopulated git submodule directory on disk.
- **Complete MIT Binary-Compatible Header**: `C:\Users\noah_\Documents\Codex\2026-11-12\fsr-tensor-port\FSR4All\include\fsr4\ffx_api_compat.h` (verified layout-identical against official AMD signed DLLs).
- **Available Runtime DLLs & Live `ffxQuery(GET_VERSIONS)` Providers on RTX 5090 D**:
  1. `C:\Users\noah_\Documents\Codex\2026-11-12\fsr-tensor-port\assets\amd_fidelityfx_upscaler_dx12_4.1.2.4555.dll` (`v4.1.2.4555`, `57,664,272` bytes):
     - On NVIDIA RTX 5090 D, reports **`"3.1.6"`** (`0xF5A5CA1E00C01006`) and **`"2.3.4"`** (`0xF5A5CA1E00803004`) (stock AMD DLL hides RDNA4 FP8 FSR 4 on non-AMD GPUs).
  2. `C:\Users\noah_\Documents\Codex\2026-11-12\dmc5-upscaler-benchmark\downloads\fsr412\exact\amd_fidelityfx_upscaler_dx12.dll` (`v4.1.1.2740` base + FSR 4.1.2 exact INT8 shaders, `44,548,608` bytes; also `4.1.2l-exact` Lite build at `...\4.1.2l-exact\amd_fidelityfx_upscaler_dx12.dll`):
     - On NVIDIA RTX 5090 D, reports **all three**:
       - **`"4.1.2-exact-igpu-r3-cyboman"`** (`0xF5A5CA1E01001001`) — **FSR 4.1.2 exact neural upscaler running directly on RTX 5090 D via D3D12 INT8 (`dot4add_i8packed`)!**
       - **`"3.1.5"`** (`0xF5A5CA1E00C01005`) — **FSR 3.1.5 analytical temporal upscaler**
       - **`"2.3.4"`** (`0xF5A5CA1E00803004`)
  3. Optional loader DLL (`amd_fidelityfx_loader_dx12.dll` `v2.3.0.2740`, `26,376` bytes, available in `D:\SteamLibrary\steamapps\common\PBZ\...\signedbin\`): Not required when loading `amd_fidelityfx_upscaler_dx12.dll` directly, because `amd_fidelityfx_upscaler_dx12.dll` exports the exact same 5 entry points at ordinals `1..5`!

### 5.2 Exported C Entry Points (Ordinals `1..5`)
```cpp
using PfnFfxConfigure      = ffxReturnCode_t(__cdecl*)(ffxContext* context, const ffxConfigureDescHeader* desc); // @1
using PfnFfxCreateContext  = ffxReturnCode_t(__cdecl*)(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb); // @2
using PfnFfxDestroyContext = ffxReturnCode_t(__cdecl*)(ffxContext* context, const ffxAllocationCallbacks* memCb); // @3
using PfnFfxDispatch       = ffxReturnCode_t(__cdecl*)(ffxContext* context, const ffxDispatchDescHeader* desc);  // @4
using PfnFfxQuery          = ffxReturnCode_t(__cdecl*)(ffxContext* context, ffxQueryDescHeader* desc);           // @5
```

### 5.3 Context Creation, Version Selection & Per-Frame Dispatch Contract
1. **Enumerate Versions (`ffxQuery` with `context = nullptr`)**:
   - Chain `ffxQueryDescGetVersions` (`header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS = 4`, `createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE = 0x00010000u`, `device = d3d12Device`). Call twice: first with `versionIds = nullptr, versionNames = nullptr` to read `*outputCount`, then with allocated arrays to select FSR 3.1 (`3.1.5`/`3.1.6`) or FSR 4.1.2 (`4.1.2-*`).
2. **Create Context (`ffxCreateContext`)**:
   - Chain `ffxCreateContextDescUpscale` (`type = 0x00010000u`) -> `pNext = &ffxCreateBackendDX12Desc` (`type = 0x0000002u`, `device = d3d12Device`) -> `pNext = &ffxOverrideVersion` (`type = 5u`, `versionId = selectedId`).
   - `flags`:
     - `FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE                 = (1 << 0)`
     - `FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS  = (1 << 1)` (omit when MVs are at render resolution)
     - `FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION = (1 << 2)` (omit when MVs are unjittered)
     - `FFX_UPSCALE_ENABLE_DEPTH_INVERTED                     = (1 << 3)`
     - `FFX_UPSCALE_ENABLE_DEPTH_INFINITE                     = (1 << 4)`
     - `FFX_UPSCALE_ENABLE_AUTO_EXPOSURE                      = (1 << 5)` (*Caveat from OptiScaler*: FSR 4's built-in auto-exposure samples the full `color` texture extent rather than `renderSize`; only enable built-in auto-exposure on FSR 4 when `color` texture dimensions equal `renderSize`, or pass a 1x1 `exposure` texture!)
     - `FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION                 = (1 << 6)`
3. **Helper to Wrap `ID3D12Resource*` into `FfxApiResource`**:
   - Populate `res.resource = d3d12Res`, `res.state = FFX_API_RESOURCE_STATE_COMPUTE_READ` (or `UNORDERED_ACCESS` for `output`), and `res.description` (`type = FFX_API_RESOURCE_TYPE_TEXTURE2D`, `width`, `height`, `depth = DepthOrArraySize`, `mipCount = MipLevels`, `format = ffxSurfaceFormat`).
   - **Important FSR 4 Typeless Caveat**: FSR 4 does not resolve `*_TYPELESS` formats internally (e.g., `DXGI_FORMAT_R32_TYPELESS` depth must be passed as `FFX_API_SURFACE_FORMAT_R32_FLOAT`, `R16G16B16A16_TYPELESS` as `FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT`).
4. **Per-Frame Dispatch (`ffxDispatchDescUpscale`, `type = 0x00010001u`)**:
   - `commandList`: `ID3D12GraphicsCommandList*`
   - `color`, `depth`, `motionVectors`, `exposure` (optional), `reactive` (`R8_UNORM`, optional), `transparencyAndComposition` (`R8_UNORM`, optional) in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE` (`FFX_API_RESOURCE_STATE_COMPUTE_READ`); `output` in `D3D12_RESOURCE_STATE_UNORDERED_ACCESS` (`FFX_API_RESOURCE_STATE_UNORDERED_ACCESS`).
   - `jitterOffset`: `{ -jitterX, -jitterY }` in render pixels `[-0.5, +0.5]`.
   - `motionVectorScale`: Multiplier converting stored MV values to **render-resolution pixels** (e.g., `{ 1.0f, 1.0f }` if MVs are stored in render pixels, or `{ (float)renderW, (float)renderH }` if stored in normalized UV `[0..1]`).
   - `renderSize = { renderW, renderH }`, `upscaleSize = { displayW, displayH }`.
   - `cameraNear`, `cameraFar`, `cameraFovAngleVertical` (in **radians**; note: when `FFX_UPSCALE_ENABLE_DEPTH_INVERTED` is active, AMD's API expects `cameraNear = FLT_MAX` / far plane and `cameraFar = nearPlane`, e.g. swap near/far as `OptiScaler`'s `FFXFeature_Dx12.cpp` lines 346-358 does!).
   - `frameTimeDelta` (in **milliseconds**, must be `>= 1.0f`), `preExposure` (`1.0f`), `enableSharpening`, `sharpness` (`[0..1]`), `reset` (`bool`).
5. **Optional FSR 3.1.4+ Stability Tuning (`ffxConfigure` with `FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE = 0x00010007u`)**:
   ```cpp
   struct ffxConfigureDescUpscaleKeyValue {
       ffxConfigureDescHeader header; // type = 0x00010007u
       uint64_t               key;    // 0=FVELOCITYFACTOR, 1=FREACTIVENESSSCALE, 2=FSHADINGCHANGESCALE,
                                      // 3=FACCUMULATIONADDEDPERFRAME, 4=FMINDISOCCLUSIONACCUMULATION
       uint64_t               u64;
       void*                  ptr;    // float* pointing to value
   };
   ```

---

## 6. Profiling & Frame-Capture Tooling (`PresentMon` & `RenderDoc`)

### 6.1 `PresentMon_x64.exe` (FrameViewSDK v2.0.12903.0)
- **Binary Path**: `C:\Program Files\NVIDIA Corporation\FrameViewSDK\bin\PresentMon_x64.exe`
- **Important Behavior**: Passing `--help` starts a live capture (or fails if not elevated) rather than printing help; unrecognized flags print the full CLI usage to `STDERR` and exit `-1`. Requires Administrator privileges (or membership in `Performance Log Users`) for ETW session creation.
- **Verified Automated Benchmark Invocation**:
  ```powershell
  & "C:\Program Files\NVIDIA Corporation\FrameViewSDK\bin\PresentMon_x64.exe" `
      --process_name sinking_star.exe `
      --output_file "runs\presentmon_run1.csv" `
      --delay 5 `
      --timed 30 `
      --qpc_time_ms `
      --exclude_dropped `
      --no_console_stats `
      --session_name SinkingStarBench `
      --stop_existing_session `
      --terminate_after_timed `
      --terminate_on_proc_exit
  ```
- **Complete Verified CLI Flags**:
  - **Target**: `--process_name <exe>`, `--process_id <pid>`, `--exclude <exe>`, `--etl_file <path>`
  - **Output**: `--output_file <path>`, `--output_stdout`, `--multi_csv`, `--no_csv`, `--no_console_stats`, `--qpc_time`, `--qpc_time_ms`, `--date_time`, `--exclude_dropped`, `--v1_metrics`
  - **Recording**: `--hotkey <MOD+KEY>`, `--delay <sec>`, `--timed <sec>`, `--scroll_indicator`, `--track_gpu_video`, `--no_track_display`, `--no_track_input`, `--no_track_gpu`
  - **Execution**: `--session_name <name>`, `--stop_existing_session`, `--terminate_existing_session`, `--restart_as_admin`, `--terminate_on_proc_exit`, `--terminate_after_timed`

### 6.2 `RenderDoc` Availability
- Not currently installed on disk; confirmed available via `winget` (do **not** attach RenderDoc while `_nvngx.dll` DLSS is active if NGX blocks capture, or toggle to our native/FSR/passthrough mode for render-graph inspection):
  - **Package ID**: `BaldurKarlsson.RenderDoc`
  - **Available Version**: `1.47.0` (`winget`)
