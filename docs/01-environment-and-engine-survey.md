# 01 — Environment, Engine & Toolchain Survey

## 1. Hardware & OS Baseline
- **OS**: Windows 11 Pro (x64, Build 26300)
- **CPU**: AMD Ryzen 7 9800X3D (8C / 16T)
- **GPU**: NVIDIA GeForce RTX 5090 D (32 GB VRAM, WDDM, Driver `621.47`, CUDA UMD `13.5`)
- **Display**: 3840x2160 @ 143 Hz (VRR / tearing supported)

## 2. Target Game Architecture (*Order of the Sinking Star*)
- **Steam AppID**: `499170` (BuildID `27506648`, `sinking_star.exe`, 12.4 MB x64 PE32+)
- **Engine**: Custom Thekla, Inc. engine (internal codename `Sokoban`) written in **Jai** (`compiler beta 0.2.30+`).
- **Protection**: Standard Steamworks (`steam_api64.dll`), zero anti-cheat, unsigned unpacked binary with full Jai `Type_Info` runtime reflection tables embedded in `.rdata`/`.data`.
- **Graphics API**: Exclusive **Direct3D 12** (`D3D_FEATURE_LEVEL_12_0`+, Agility SDK v618 via `D3D12\D3D12Core.dll`, `IDXGISwapChain3` double-buffered with tearing support, Shader Model 6.x DXIL).
- **Important Import Detail**: `sinking_star.exe` imports `dxgi.dll!CreateDXGIFactory2` by name and `d3d12.dll` **by ordinal `#101` (`D3D12CreateDevice`) only**.
- **Existing Third-Party Hook**: SCSKiller `d3d12.dll` (`v1.4.11.0`, `mode=record`) + `scskiller.cfg` is present in the game root; hooking via `dxgi.dll` (or preserving ordinal `#101` if chaining `d3d12.dll`) is required.

## 3. Initial Rendering Pipeline & Baseline Findings
- **Renderer Type**: Forward Clustered D3D12 renderer with hardware MSAA (`resolve-MSAA`) + post-tonemap FXAA (`fxaa`).
- **Upscaling**: Zero native temporal upscaling (no DLSS, FSR, XeSS, or scene TAA; `taa_factor`/`halton235` exist only for 3D volumetric fog froxels).
- **Built-In Decoupled Internal Resolution**: `Render_Resolution` enum already supports `720p`, `1080p`, `1440p`, `4k`, `Display_Size_Halved`, `Display_Size`, and `Custom`, with UI/HUD (`After_Main`) rendered cleanly at display resolution.
- **Built-In MSAA Toggle**: `Msaa_Mode` supports `Automatic`, `On`, `Off` with precompiled non-MSAA shader variants (`resolve`, `outline_post`, `beam`, etc.).
- **High-Cost Quality Preset Defaults (Early Bottleneck Suspects)**:
  - Planar reflections at full display resolution (`reflection_width = Display W`, `reflection_height = Display H`, `reflection_count = 4`)
  - 4x hardware MSAA at full display resolution + FXAA on top
  - `volumetric_fog_size = {240, 135, 128}`, `shadow_size = 4096`, `evsm_size = 2048`, `ocean_count = 4`, `shore_and_fft_size = 1024`
  - Historical logs show `7.17–11.67 ms` mean frame time at 4K and `16.80 ms` at 5K on RTX 5090 D.
- **Built-In CLI Flags**: `-no_vsync`, `-windowed`, `-fullscreen`, `-size <w> <h>`, `-graphics <Automatic|Very_Performance|Performance|Balanced|Quality>`, `-language <lang>`, `-prefer_nvidia`.

## 4. Available Local Toolchain
- **C/C++**: Portable `llvm-mingw` Clang `23.1.2` (UCRT x64, `d3d12.h`, `dxgi*.h`), Zig `0.14.1`, Rust `1.99.0`.
- **Python**: Python `3.12.10` (`numpy`, `pillow`, `scipy`, `torch+cu121`, `torchvision`, `kornia`, `psutil`, `pywin32`), Python `3.13.17` (`capstone`), standalone `pefile`.
- **Profiling**: NVIDIA FrameView / FrameViewSDK (`PresentMon_x64.exe` 2.0 + `FvSDK`), RTSS, Special K, built-in 60s framerate logs, plus planned in-process D3D12 GPU timestamp queries.
- **Upscaling SDKs & Runtime DLLs**: Local DLSS `v310.9.1.0` / `v310.6.0.0`, FidelityFX FSR `v4.1.2.4555` / `v4.1.1.2740`, Streamline `v2.14.1.0`, and C/C++ SDK headers (`nvngx_dlss_sdk`, `FidelityFX-SDK-v2`, `streamline`, `directx_agility_sdk`).
