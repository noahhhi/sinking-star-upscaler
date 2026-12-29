# Order of the Sinking Star — Performance Optimization & Temporal Upscaling (DLSS / FSR)

Deep engineering workspace for profiling, optimizing, and integrating high-quality temporal upscaling (NVIDIA DLSS / AMD FSR 3.1+ / FSR 4) into **Order of the Sinking Star** (《沉星之序》, Steam AppID `499170`, custom Jai D3D12 engine).

## Goals
1. **Engine & D3D12 Pipeline Reverse-Engineering**: Map out the complete forward/MSAA D3D12 render graph, constant buffers (`viewpoint_c`, `scene_readonly_c`, `global_samplers_c`), shader packages, and GPU/CPU bottlenecks.
2. **High-ROI Performance Optimization**: Eliminate redundant GPU/VRAM overhead (full-res multi-pass planar reflections, MSAA bandwidth cost, shadow/fog/ocean scaling, shader/barrier overhead) while preserving visual fidelity.
3. **True Temporal Upscaling (DLSS / FSR) with Superior Dynamic IQ**:
   - Sub-pixel Halton camera jitter injection into the render projection matrix
   - Negative texture mipmap LOD bias compensation
   - High-precision Motion Vectors (static reprojection + dynamic object velocity / reactive & transparency masks)
   - Proper HDR linear insertion prior to tonemapping (`hdr_to_ldr`) and HUD/UI, with FXAA bypassed
4. **Programmatic Control & Objective Verification**:
   - Reproducible IPC/hook-based game control and automated test scenes
   - Automated PresentMon / GPU timestamp performance harness (Avg FPS, 1% Low, GPU pass timings)
   - Automated static & dynamic Image Quality suite (PSNR, SSIM, LPIPS/perceptual, temporal flicker, edge stability, ghosting/trail metrics)

## Directory Layout
- `docs/` — Reverse-engineering reports, render graph maps, optimization & IQ specifications
- `research/` — Read-only binary, shader package, and log analysis tools
- `src/` — Native C++ D3D12 hook, performance optimization, upscaler (DLSS/FSR), and IPC bridge
- `tools/` — Python automation, benchmarking, and static/dynamic IQ evaluation suite
- `configs/` — Reproducible preset configurations (sanitized, no private paths)
