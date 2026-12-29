# Order of the Sinking Star — Performance Optimization & Temporal Upscaling (DLSS 4.5 / FSR 3.1 / FSR 4.1.2)

Native C++20 D3D12 interposer (`dxgi.dll`), programmatic IPC control bridge, hardware GPU profiler, and RTX 5090 D CUDA static/dynamic Image Quality evaluation suite for **Order of the Sinking Star** (《沉星之序》, Steam AppID `499170`, BuildID `27506648`, custom Jai D3D12 engine).

> Coexists cleanly with third-party `d3d12.dll` (SCSKiller) via a 20-ordinal `dxgi.dll` proxy + IAT hook on `d3d12.dll!#101`. Never modifies saves, `d3d12.dll`, or `scskiller.cfg`.

## Key Achievements (Verified on 4K `3840x2160` / RTX 5090 D / Ryzen 7 9800X3D)
- **Scene GPU & VRAM Reduction**: Clean Engine `Balanced (mode=3)` + `MSAA Off` + `FXAA Off` + `2560x1440` internal render target cuts scene GPU time by **-58.4%** (`3.911 -> 1.628 ms`) and VRAM by **-2.2 to -2.7 GB** (`7.26–7.50 GB -> 4.81–5.09 GB`).
- **Maximum Performance (`Balanced + FSR 3.1.5 Quality`)**: Total GPU time drops **-44.4%** (`3.911 -> 2.176 ms`, `0.515 ms` upscaler), board power drops **-20.5%** (`131.5 W -> 104.6 W`), VRAM drops **-35.8%**.
- **Superior Dynamic IQ (`DLSS 4.5 Preset M/L` & `FSR 4.1.2 INT8` Quality 1440p → 4K)**:
  - **DLSS 4.5 2nd-Gen Transformer Preset M**: `ESPR = 1.003`, `HF-FFT = 1.018–1.042` (matches/exceeds Native 4K 4x MSAA+FXAA sharpness & detail), `TFI_ratio = 0.932–0.962` (less flicker than native), peak-pan rigid roof `PSNR = 35.13 dB`.
  - **FSR 4.1.2-exact INT8** (running natively on RTX 5090 D): `ESPR = 0.966–0.982`, `GTS = 0.0051`, `-2.25 GB` VRAM.
  - **Zero Moving-Character Ghosting**: Dual-source Reactive Mask (pre/post-translucent HDR diff + Reversed-Z 2x2 `prevDepth` disocclusion detector) cleanly isolates translucent water/portals/outlines and running characters while leaving rigid world geometry at `0.0`.
  - **Exact Sub-Pixel Stability**: Verified `eval_jitter_sign = (+1, +1)` (2.1x lower static edge wobble), `MV = (+1, +1)` pixel-space jitter-compensated camera reprojection, and v1.0 Root Signature static sampler `MipLODBias` compensation on `s0..s3, s10`.
- **Zero-Script Persistent Usage**: Drop `dxgi.dll` + `sinking_star_upscaler.ini` in the game folder and launch normally from Steam. Live conflict-free hotkeys: **`F10`** (Toggle Upscaler On/Off), **`F11`** (Cycle `DLSS 4.5 M -> FSR 4.1.2 -> FSR 3.1.5 -> Off`).

## Quick Start

```powershell
# Build native dxgi.dll (requires llvm-mingw Clang + signed DXC; zero extra runtime DLL deps)
.\build.ps1

# Deploy recommended preset (Balanced + DLSS 4.5 Preset M Quality) with automatic backup
C:\Python312\python.exe tools\control\game_runner.py deploy --preset balanced_dlss45_m

# Other presets: max_perf_fsr31_q | ultra_iq_dlss45_m | balanced_fsr4_q
# Restore vanilla game folder anytime:
C:\Python312\python.exe tools\control\game_runner.py restore
```

## Directory Layout
- `docs/` — Reverse-engineering, render graph, SDK ABI, and final benchmark/IQ reports:
  - `01-environment-and-engine-survey.md`
  - `02-engine-internals-and-rvas.md`
  - `03-shader-pipeline-and-upscaling-hooks.md`
  - `04-sdk-and-toolchain-integration.md`
  - `05-performance-and-iq-results.md`
- `src/` — Native C++20 `dxgi.dll` interposer, Jai engine hooks, D3D12 timestamp profiler, lossless PNG frame capture, Named Pipe JSON-RPC IPC, HLSL MV+Reactive compute shader, NGX DLSS 4.5 & FFX FSR 3.1/4.1.2 backends, and INI config/hotkey loader.
- `configs/presets/` — Ready-to-deploy INI presets (`balanced_dlss45_m.ini`, `max_perf_fsr31_q.ini`, `ultra_iq_dlss45_m.ini`, `balanced_fsr4_q.ini`).
- `tools/` — Python 3.12 programmatic control (`tools/control/`), automated profiling & calibration (`tools/benchmark/`), and RTX 5090 D CUDA NVRTC PTX-JIT static & dynamic IQ suite (`tools/iq/metrics.py`).
- `research/` — Read-only binary reflection, shader package, and shader hash generator scripts.
