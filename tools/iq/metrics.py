#!/usr/bin/env python3
"""
metrics.py — CUDA-Accelerated Static & Dynamic Image Quality (IQ) Evaluation Suite
for Order of the Sinking Star (Native 4K vs DLSS 4.5 / FSR 4.1.2 / FSR 3.1.5 / Optimized Presets).

Architecture & Blackwell RTX 5090 D (`sm_120`) Support:
  - Uses PyTorch + Kornia (`kornia.metrics.psnr`, `kornia.metrics.ssim`, `torch.fft.rfft2`)
    together with a built-in NVRTC PTX-JIT CUDA Driver accelerator (`nvcuda.dll` +
    `nvrtc64_120_0.dll`, compiling CUDA C++ to `compute_90` PTX and JIT-executing directly
    on `sm_120` RTX 5090 D hardware even when prebuilt `torch 2.2.0+cu121` lacks `sm_120` cubins!).
  - Automatically selects `torch_cuda` if PyTorch's native CUDA kernels execute on the active GPU,
    `nvrtc_ptx_cuda` on Blackwell `sm_120` with older PyTorch wheels, or `torch_cpu` if `--device cpu`.

Implemented Metrics:
  Static IQ (per-frame & sequence mean vs Native reference):
    1. PSNR (dB)
    2. SSIM (11x11 Gaussian sigma=1.5, Kornia-compatible)
    3. MS-SSIM (5-scale Wang, Simoncelli & Bovik 2003 pyramid)
    4. Edge Sharpness Preservation Ratio (ESPR: Sobel + Laplacian high-freq energy ratio on
       dilated non-flat reference edge mask; ~1.0 = native sharpness, <0.85 = blurry, >1.25 = ringing)
    5. High-Frequency FFT Detail Retention (2D Hann-windowed radial PSD amplitude ratio in [0.25, 0.85] Nyquist)
    6. HUD / UI Region Pixel Exactness (exact pixel ratio within 1/255, HUD PSNR, max error)
  Dynamic / Temporal IQ (multi-frame deterministic sweeps & motion sequences):
    7. Temporal Flicker / Shimmer Index (TFI_test, TFI_ref, TFI_ratio = TFI_test / TFI_ref,
       reference-compensated excess HF flicker, and 3-frame temporal sign-oscillation ratio)
    8. Motion Ghosting / Trail Score (GTS: causal past-vs-future temporal residual asymmetry on
       moving edges + vacated-wake residual intensity & spatial ghost heatmap)
    9. Worst-1% Patch Error (p99 Local 11x11 L1 & p01 Local 11x11 SSIM — catches localized
       thin-fence, silhouette, water-edge, and disocclusion artifacts masked by global PSNR)

Outputs:
  - Structured JSON report (`iq_report.json`)
  - Lossless 3x zoomed side-by-side comparison crop PNGs (`crops/*.png`)
  - Offline self-contained HTML visual diff report (`iq_report.html` with embedded Base64 crops)
"""

from __future__ import annotations

import argparse
import base64
import ctypes
from datetime import datetime, timezone
import html
import io
import json
import math
import os
from pathlib import Path
import sys
import tempfile
import time
from typing import Any
import warnings

import numpy as np
from PIL import Image, ImageDraw
from scipy import ndimage

# Filter PyTorch's pre-check sm_120 warning during import; we probe & report exact CUDA execution capability explicitly.
warnings.filterwarnings(
    "ignore",
    message=r".*CUDA capability sm_\d+ is not compatible with the current PyTorch installation.*",
    category=UserWarning,
)

import kornia
import torch
import torch.nn.functional as F

REPO_ROOT = Path(__file__).resolve().parents[2]
MS_SSIM_WEIGHTS = (0.0448, 0.2856, 0.3001, 0.2363, 0.1333)
IMAGE_EXTENSIONS = {".png", ".bmp", ".jpg", ".jpeg", ".tif", ".tiff", ".webp"}


def _gaussian_1d_weights(window_size: int = 11, sigma: float = 1.5) -> np.ndarray:
    coords = np.arange(window_size, dtype=np.float64) - (window_size // 2)
    g = np.exp(-(coords * coords) / (2.0 * sigma * sigma))
    g /= np.sum(g)
    return g.astype(np.float32)


GAUSS11_WEIGHTS = _gaussian_1d_weights(11, 1.5)


# ==============================================================================
# NVRTC PTX-JIT CUDA Driver Engine (Direct RTX 5090 D sm_120 Execution!)
# ==============================================================================
_CUDA_IQ_KERNEL_SOURCE = r"""
extern "C" {

__constant__ float c_gauss11[11];

__device__ __forceinline__ int reflect101(int idx, int n) {
    if (n <= 1) return 0;
    if (idx < 0) idx = -idx;
    if (idx >= n) idx = 2 * n - 2 - idx;
    if (idx < 0) idx = 0;
    if (idx >= n) idx = n - 1;
    return idx;
}

// 1. RGB [H, W, 3] -> Rec.709 Luma, per-pixel RGB MSE, per-pixel RGB L1, plus 7 moment planes for SSIM
// Moment planes layout [7, H*W]:
//   0..2: ref R, G, B (already in ref_rgb, we do horizontal pass directly!)
__global__ void rgb_luma_and_errors(
    const float* __restrict__ ref_rgb,
    const float* __restrict__ tst_rgb,
    float* __restrict__ luma_ref,
    float* __restrict__ luma_tst,
    float* __restrict__ sq_err,
    float* __restrict__ l1_err,
    int npix
) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= npix) return;
    int base = i * 3;
    float r0 = ref_rgb[base + 0];
    float g0 = ref_rgb[base + 1];
    float b0 = ref_rgb[base + 2];

    float r1 = tst_rgb[base + 0];
    float g1 = tst_rgb[base + 1];
    float b1 = tst_rgb[base + 2];

    luma_ref[i] = 0.2126f * r0 + 0.7152f * g0 + 0.0722f * b0;
    luma_tst[i] = 0.2126f * r1 + 0.7152f * g1 + 0.0722f * b1;

    float dr = r1 - r0;
    float dg = g1 - g0;
    float db = b1 - b0;
    sq_err[i] = (dr * dr + dg * dg + db * db) * (1.0f / 3.0f);
    l1_err[i] = (fabsf(dr) + fabsf(dg) + fabsf(db)) * (1.0f / 3.0f);
}

// Horizontal 11-tap Gaussian pass over 15 scalar fields per pixel:
// [0..2]=X, [3..5]=Y, [6..8]=X^2, [9..11]=Y^2, [12..14]=X*Y
__global__ void ssim_moments_horiz(
    const float* __restrict__ ref_rgb,
    const float* __restrict__ tst_rgb,
    float* __restrict__ tmp15,
    int H,
    int W
) {
    int x = blockIdx.x * blockDim.x + threadIdx.x;
    int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= W || y >= H) return;

    float acc[15];
    #pragma unroll
    for (int c = 0; c < 15; ++c) acc[c] = 0.0f;

    int row_off = y * W;
    #pragma unroll
    for (int k = -5; k <= 5; ++k) {
        float w = c_gauss11[k + 5];
        int sx = reflect101(x + k, W);
        int idx3 = (row_off + sx) * 3;
        float xr = ref_rgb[idx3 + 0];
        float xg = ref_rgb[idx3 + 1];
        float xb = ref_rgb[idx3 + 2];
        float yr = tst_rgb[idx3 + 0];
        float yg = tst_rgb[idx3 + 1];
        float yb = tst_rgb[idx3 + 2];

        acc[0]  += w * xr;
        acc[1]  += w * xg;
        acc[2]  += w * xb;
        acc[3]  += w * yr;
        acc[4]  += w * yg;
        acc[5]  += w * yb;
        acc[6]  += w * xr * xr;
        acc[7]  += w * xg * xg;
        acc[8]  += w * xb * xb;
        acc[9]  += w * yr * yr;
        acc[10] += w * yg * yg;
        acc[11] += w * yb * yb;
        acc[12] += w * xr * yr;
        acc[13] += w * xg * yg;
        acc[14] += w * xb * yb;
    }

    int out_idx = (row_off + x) * 15;
    #pragma unroll
    for (int c = 0; c < 15; ++c) {
        tmp15[out_idx + c] = acc[c];
    }
}

// Vertical 11-tap Gaussian pass producing RGB-mean SSIM map, CS map, Luminance-factor map
__global__ void ssim_moments_vert(
    const float* __restrict__ tmp15,
    float* __restrict__ out_ssim,
    float* __restrict__ out_cs,
    float* __restrict__ out_lum,
    int H,
    int W
) {
    int x = blockIdx.x * blockDim.x + threadIdx.x;
    int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= W || y >= H) return;

    float acc[15];
    #pragma unroll
    for (int c = 0; c < 15; ++c) acc[c] = 0.0f;

    #pragma unroll
    for (int k = -5; k <= 5; ++k) {
        float w = c_gauss11[k + 5];
        int sy = reflect101(y + k, H);
        int in_idx = (sy * W + x) * 15;
        #pragma unroll
        for (int c = 0; c < 15; ++c) {
            acc[c] += w * tmp15[in_idx + c];
        }
    }

    const float C1 = 0.0001f; // (0.01 * 1.0)^2
    const float C2 = 0.0009f; // (0.03 * 1.0)^2

    float ssim_sum = 0.0f;
    float cs_sum = 0.0f;
    float lum_sum = 0.0f;

    #pragma unroll
    for (int ch = 0; ch < 3; ++ch) {
        float mu1 = acc[ch];
        float mu2 = acc[3 + ch];
        float mu1_sq = mu1 * mu1;
        float mu2_sq = mu2 * mu2;
        float mu12 = mu1 * mu2;

        float sig1_sq = acc[6 + ch] - mu1_sq;
        float sig2_sq = acc[9 + ch] - mu2_sq;
        if (sig1_sq < 0.0f) sig1_sq = 0.0f;
        if (sig2_sq < 0.0f) sig2_sq = 0.0f;
        float sig12 = acc[12 + ch] - mu12;

        float lum = (2.0f * mu12 + C1) / (mu1_sq + mu2_sq + C1);
        float cs  = (2.0f * sig12 + C2) / (sig1_sq + sig2_sq + C2);
        ssim_sum += lum * cs;
        cs_sum   += cs;
        lum_sum  += lum;
    }

    int pix = y * W + x;
    out_ssim[pix] = ssim_sum * (1.0f / 3.0f);
    out_cs[pix]   = cs_sum * (1.0f / 3.0f);
    out_lum[pix]  = lum_sum * (1.0f / 3.0f);
}

// Separable 11-tap scalar Gaussian blur (used for 11x11 local L1 patch error & HF luma separation)
__global__ void gauss11_scalar_horiz(
    const float* __restrict__ src,
    float* __restrict__ tmp,
    int H,
    int W
) {
    int x = blockIdx.x * blockDim.x + threadIdx.x;
    int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= W || y >= H) return;
    float s = 0.0f;
    int row = y * W;
    #pragma unroll
    for (int k = -5; k <= 5; ++k) {
        s += c_gauss11[k + 5] * src[row + reflect101(x + k, W)];
    }
    tmp[row + x] = s;
}

__global__ void gauss11_scalar_vert(
    const float* __restrict__ tmp,
    float* __restrict__ dst,
    int H,
    int W
) {
    int x = blockIdx.x * blockDim.x + threadIdx.x;
    int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= W || y >= H) return;
    float s = 0.0f;
    #pragma unroll
    for (int k = -5; k <= 5; ++k) {
        s += c_gauss11[k + 5] * tmp[reflect101(y + k, H) * W + x];
    }
    dst[y * W + x] = s;
}

// 2x2 average-pooling RGB downsample for MS-SSIM pyramid
__global__ void downsample_2x_rgb(
    const float* __restrict__ src_rgb,
    float* __restrict__ dst_rgb,
    int in_H,
    int in_W,
    int out_H,
    int out_W
) {
    int ox = blockIdx.x * blockDim.x + threadIdx.x;
    int oy = blockIdx.y * blockDim.y + threadIdx.y;
    if (ox >= out_W || oy >= out_H) return;

    int ix0 = ox * 2;
    int iy0 = oy * 2;
    int ix1 = (ix0 + 1 < in_W) ? (ix0 + 1) : ix0;
    int iy1 = (iy0 + 1 < in_H) ? (iy0 + 1) : iy0;

    int p00 = (iy0 * in_W + ix0) * 3;
    int p01 = (iy0 * in_W + ix1) * 3;
    int p10 = (iy1 * in_W + ix0) * 3;
    int p11 = (iy1 * in_W + ix1) * 3;

    int out_p = (oy * out_W + ox) * 3;
    #pragma unroll
    for (int c = 0; c < 3; ++c) {
        dst_rgb[out_p + c] = 0.25f * (src_rgb[p00 + c] + src_rgb[p01 + c] + src_rgb[p10 + c] + src_rgb[p11 + c]);
    }
}

// Sobel gradient magnitude, 3x3 8-neighbor Laplacian magnitude, and high-frequency luma residual
__global__ void sobel_laplacian_hf(
    const float* __restrict__ luma,
    const float* __restrict__ blur_luma,
    float* __restrict__ out_sobel,
    float* __restrict__ out_lap,
    float* __restrict__ out_hf,
    int H,
    int W
) {
    int x = blockIdx.x * blockDim.x + threadIdx.x;
    int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= W || y >= H) return;

    int xm1 = reflect101(x - 1, W);
    int xp1 = reflect101(x + 1, W);
    int ym1 = reflect101(y - 1, H);
    int yp1 = reflect101(y + 1, H);

    float p00 = luma[ym1 * W + xm1];
    float p01 = luma[ym1 * W + x];
    float p02 = luma[ym1 * W + xp1];
    float p10 = luma[y   * W + xm1];
    float p11 = luma[y   * W + x];
    float p12 = luma[y   * W + xp1];
    float p20 = luma[yp1 * W + xm1];
    float p21 = luma[yp1 * W + x];
    float p22 = luma[yp1 * W + xp1];

    float gx = ((p02 + 2.0f * p12 + p22) - (p00 + 2.0f * p10 + p20)) * 0.25f;
    float gy = ((p20 + 2.0f * p21 + p22) - (p00 + 2.0f * p01 + p02)) * 0.25f;
    float lap = fabsf((p00 + p01 + p02 + p10 + p12 + p20 + p21 + p22) - 8.0f * p11) * 0.125f;

    int idx = y * W + x;
    out_sobel[idx] = sqrtf(gx * gx + gy * gy);
    out_lap[idx]   = lap;
    out_hf[idx]    = p11 - blur_luma[idx];
}

// Temporal Flicker & Causal Motion Ghosting / Trail kernel
__global__ void temporal_flicker_and_ghosting(
    const float* __restrict__ ref_prev_rgb,
    const float* __restrict__ ref_curr_rgb,
    const float* __restrict__ ref_next_rgb,
    const float* __restrict__ tst_curr_rgb,
    const float* __restrict__ hf_ref_prev,
    const float* __restrict__ hf_ref_curr,
    const float* __restrict__ hf_tst_prev,
    const float* __restrict__ hf_tst_curr,
    float* __restrict__ out_tfi_ref,
    float* __restrict__ out_tfi_tst,
    float* __restrict__ out_tfi_err,
    float* __restrict__ out_past_corr,
    float* __restrict__ out_fut_corr,
    float* __restrict__ out_motion_sq,
    float* __restrict__ out_fut_motion_sq,
    float* __restrict__ out_ghost_map,
    int npix,
    int has_next
) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= npix) return;

    float d_hf_ref = hf_ref_curr[i] - hf_ref_prev[i];
    float d_hf_tst = hf_tst_curr[i] - hf_tst_prev[i];
    out_tfi_ref[i] = fabsf(d_hf_ref);
    out_tfi_tst[i] = fabsf(d_hf_tst);
    out_tfi_err[i] = fabsf((hf_tst_curr[i] - hf_ref_curr[i]) - (hf_tst_prev[i] - hf_ref_prev[i]));

    int b = i * 3;
    float rc0 = ref_curr_rgb[b + 0];
    float rc1 = ref_curr_rgb[b + 1];
    float rc2 = ref_curr_rgb[b + 2];

    float er = tst_curr_rgb[b + 0] - rc0;
    float eg = tst_curr_rgb[b + 1] - rc1;
    float eb = tst_curr_rgb[b + 2] - rc2;

    float dpr = ref_prev_rgb[b + 0] - rc0;
    float dpg = ref_prev_rgb[b + 1] - rc1;
    float dpb = ref_prev_rgb[b + 2] - rc2;

    float m_sq = (dpr * dpr + dpg * dpg + dpb * dpb) * (1.0f / 3.0f);
    float p_corr = (er * dpr + eg * dpg + eb * dpb) * (1.0f / 3.0f);
    if (p_corr < 0.0f) p_corr = 0.0f;

    float f_corr = 0.0f;
    float fm_sq = 0.0f;
    if (has_next) {
        float dfr = ref_next_rgb[b + 0] - rc0;
        float dfg = ref_next_rgb[b + 1] - rc1;
        float dfb = ref_next_rgb[b + 2] - rc2;
        fm_sq = (dfr * dfr + dfg * dfg + dfb * dfb) * (1.0f / 3.0f);
        f_corr = (er * dfr + eg * dfg + eb * dfb) * (1.0f / 3.0f);
        if (f_corr < 0.0f) f_corr = 0.0f;
    }

    float asym = p_corr - f_corr;
    if (asym < 0.0f) asym = 0.0f;
    // Suppress spatial-blur edge band where current frame still has high HF edge energy
    float wake_weight = 1.0f / (1.0f + 12.0f * fabsf(hf_ref_curr[i]));

    out_past_corr[i]     = p_corr;
    out_fut_corr[i]      = f_corr;
    out_motion_sq[i]     = m_sq;
    out_fut_motion_sq[i] = fm_sq;
    out_ghost_map[i]     = (m_sq > 0.0004f) ? (wake_weight * asym / sqrtf(m_sq + 1e-5f)) : 0.0f;
}

} // extern "C"
"""


class NvrtcCudaEngine:
    """
    Zero-dependency CUDA Driver (`nvcuda.dll`) + NVRTC (`nvrtc64_*.dll`) PTX-JIT accelerator.
    Executes native IEEE-754 float32 spatial & temporal IQ kernels on Blackwell RTX 5090 D (`sm_120`).
    """

    def __init__(self, device_ordinal: int = 0) -> None:
        torch_lib = Path(torch.__file__).resolve().parent / "lib"
        if torch_lib.is_dir():
            os.environ["PATH"] = f"{torch_lib};{os.environ.get('PATH', '')}"
            if hasattr(os, "add_dll_directory"):
                os.add_dll_directory(str(torch_lib))

        self._cuda = ctypes.WinDLL("nvcuda.dll")
        nvrtc_candidates = sorted(torch_lib.glob("nvrtc64_*.dll"), reverse=True) if torch_lib.is_dir() else []
        if nvrtc_candidates:
            self._nvrtc = ctypes.WinDLL(str(nvrtc_candidates[0]))
        else:
            self._nvrtc = ctypes.WinDLL("nvrtc64_120_0.dll")

        self._check_cu(self._cuda.cuInit(0), "cuInit")
        dev = ctypes.c_int(0)
        self._check_cu(self._cuda.cuDeviceGet(ctypes.byref(dev), int(device_ordinal)), "cuDeviceGet")
        self.device_id = dev.value

        name_buf = ctypes.create_string_buffer(128)
        self._check_cu(self._cuda.cuDeviceGetName(name_buf, 128, self.device_id), "cuDeviceGetName")
        self.device_name = name_buf.value.decode("utf-8", errors="replace")

        cc_maj = ctypes.c_int(0)
        cc_min = ctypes.c_int(0)
        self._check_cu(
            self._cuda.cuDeviceGetAttribute(ctypes.byref(cc_maj), 75, self.device_id),
            "cuDeviceGetAttribute(MAJOR)",
        )
        self._check_cu(
            self._cuda.cuDeviceGetAttribute(ctypes.byref(cc_min), 76, self.device_id),
            "cuDeviceGetAttribute(MINOR)",
        )
        self.compute_capability = f"sm_{cc_maj.value}{cc_min.value}"

        self._ctx = ctypes.c_void_p()
        self._check_cu(
            self._cuda.cuDevicePrimaryCtxRetain(ctypes.byref(self._ctx), self.device_id),
            "cuDevicePrimaryCtxRetain",
        )
        self._bind_ctx()

        self._module = self._compile_and_load_ptx(_CUDA_IQ_KERNEL_SOURCE.encode("utf-8"))
        self._fns: dict[str, ctypes.c_void_p] = {}
        for fn_name in (
            "rgb_luma_and_errors",
            "ssim_moments_horiz",
            "ssim_moments_vert",
            "gauss11_scalar_horiz",
            "gauss11_scalar_vert",
            "downsample_2x_rgb",
            "sobel_laplacian_hf",
            "temporal_flicker_and_ghosting",
        ):
            fn_ptr = ctypes.c_void_p()
            self._check_cu(
                self._cuda.cuModuleGetFunction(ctypes.byref(fn_ptr), self._module, fn_name.encode("ascii")),
                f"cuModuleGetFunction({fn_name})",
            )
            self._fns[fn_name] = fn_ptr

        # Upload 11-tap Gaussian sigma=1.5 weights to __constant__ c_gauss11
        const_dptr = ctypes.c_uint64(0)
        const_bytes = ctypes.c_size_t(0)
        self._check_cu(
            self._cuda.cuModuleGetGlobal_v2(
                ctypes.byref(const_dptr),
                ctypes.byref(const_bytes),
                self._module,
                b"c_gauss11",
            ),
            "cuModuleGetGlobal_v2(c_gauss11)",
        )
        self._check_cu(
            self._cuda.cuMemcpyHtoD_v2(
                const_dptr,
                GAUSS11_WEIGHTS.ctypes.data_as(ctypes.c_void_p),
                ctypes.c_size_t(GAUSS11_WEIGHTS.nbytes),
            ),
            "cuMemcpyHtoD_v2(c_gauss11)",
        )

    def _check_cu(self, rc: int, op: str) -> None:
        if rc != 0:
            err_str = ctypes.c_char_p()
            self._cuda.cuGetErrorString(rc, ctypes.byref(err_str))
            msg = err_str.value.decode("utf-8", errors="replace") if err_str.value else "unknown"
            raise RuntimeError(f"CUDA Driver error in {op}: code={rc} ({msg})")

    def _bind_ctx(self) -> None:
        self._check_cu(self._cuda.cuCtxSetCurrent(self._ctx), "cuCtxSetCurrent")

    def _compile_and_load_ptx(self, src_bytes: bytes) -> ctypes.c_void_p:
        prog = ctypes.c_void_p()
        rc = self._nvrtc.nvrtcCreateProgram(ctypes.byref(prog), src_bytes, b"sinking_star_iq.cu", 0, None, None)
        if rc != 0:
            raise RuntimeError(f"nvrtcCreateProgram failed with rc={rc}")

        compiled_ok = False
        for arch in (b"--gpu-architecture=compute_90", b"--gpu-architecture=compute_89", b"--gpu-architecture=compute_80"):
            opts = (ctypes.c_char_p * 2)(arch, b"--use_fast_math")
            rc = self._nvrtc.nvrtcCompileProgram(prog, 2, opts)
            if rc == 0:
                compiled_ok = True
                self.ptx_arch = arch.decode("ascii").split("=")[1]
                break

        if not compiled_ok:
            log_sz = ctypes.c_size_t(0)
            self._nvrtc.nvrtcGetProgramLogSize(prog, ctypes.byref(log_sz))
            log_buf = ctypes.create_string_buffer(log_sz.value)
            self._nvrtc.nvrtcGetProgramLog(prog, log_buf)
            self._nvrtc.nvrtcDestroyProgram(ctypes.byref(prog))
            raise RuntimeError(f"NVRTC compilation failed:\n{log_buf.value.decode('utf-8', errors='replace')}")

        ptx_sz = ctypes.c_size_t(0)
        self._nvrtc.nvrtcGetPTXSize(prog, ctypes.byref(ptx_sz))
        ptx_buf = ctypes.create_string_buffer(ptx_sz.value)
        self._nvrtc.nvrtcGetPTX(prog, ptx_buf)
        self._nvrtc.nvrtcDestroyProgram(ctypes.byref(prog))

        mod = ctypes.c_void_p()
        self._check_cu(self._cuda.cuModuleLoadData(ctypes.byref(mod), ptx_buf), "cuModuleLoadData")
        return mod

    def _alloc(self, nbytes: int) -> ctypes.c_uint64:
        dptr = ctypes.c_uint64(0)
        self._check_cu(
            self._cuda.cuMemAlloc_v2(ctypes.byref(dptr), ctypes.c_size_t(max(16, nbytes))),
            "cuMemAlloc_v2",
        )
        return dptr

    def _free(self, *ptrs: ctypes.c_uint64) -> None:
        for p in ptrs:
            if p and p.value:
                self._cuda.cuMemFree_v2(p)
                p.value = 0

    def _htod(self, arr: np.ndarray) -> ctypes.c_uint64:
        contig = np.ascontiguousarray(arr, dtype=np.float32)
        dptr = self._alloc(contig.nbytes)
        self._check_cu(
            self._cuda.cuMemcpyHtoD_v2(
                dptr,
                contig.ctypes.data_as(ctypes.c_void_p),
                ctypes.c_size_t(contig.nbytes),
            ),
            "cuMemcpyHtoD_v2",
        )
        return dptr

    def _dtoh(self, dptr: ctypes.c_uint64, shape: tuple[int, ...]) -> np.ndarray:
        out = np.empty(shape, dtype=np.float32)
        self._check_cu(
            self._cuda.cuMemcpyDtoH_v2(
                out.ctypes.data_as(ctypes.c_void_p),
                dptr,
                ctypes.c_size_t(out.nbytes),
            ),
            "cuMemcpyDtoH_v2",
        )
        return out

    def _launch(
        self,
        fn_name: str,
        grid: tuple[int, int, int],
        block: tuple[int, int, int],
        arg_objs: list[Any],
    ) -> None:
        void_ptrs = (ctypes.c_void_p * len(arg_objs))(
            *[ctypes.cast(ctypes.byref(a), ctypes.c_void_p) for a in arg_objs]
        )
        self._check_cu(
            self._cuda.cuLaunchKernel(
                self._fns[fn_name],
                int(grid[0]),
                int(grid[1]),
                int(grid[2]),
                int(block[0]),
                int(block[1]),
                int(block[2]),
                0,
                None,
                void_ptrs,
                None,
            ),
            f"cuLaunchKernel({fn_name})",
        )

    def _ssim_on_device(
        self,
        d_ref: ctypes.c_uint64,
        d_tst: ctypes.c_uint64,
        h: int,
        w: int,
    ) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
        npix = h * w
        d_tmp15 = self._alloc(npix * 15 * 4)
        d_ssim = self._alloc(npix * 4)
        d_cs = self._alloc(npix * 4)
        d_lum = self._alloc(npix * 4)
        try:
            bx, by = 16, 16
            gx, gy = (w + bx - 1) // bx, (h + by - 1) // by
            ch = ctypes.c_int(h)
            cw = ctypes.c_int(w)
            self._launch("ssim_moments_horiz", (gx, gy, 1), (bx, by, 1), [d_ref, d_tst, d_tmp15, ch, cw])
            self._launch("ssim_moments_vert", (gx, gy, 1), (bx, by, 1), [d_tmp15, d_ssim, d_cs, d_lum, ch, cw])
            return (
                self._dtoh(d_ssim, (h, w)),
                self._dtoh(d_cs, (h, w)),
                self._dtoh(d_lum, (h, w)),
            )
        finally:
            self._free(d_tmp15, d_ssim, d_cs, d_lum)

    def evaluate_pair(self, ref_hwc: np.ndarray, tst_hwc: np.ndarray) -> dict[str, Any]:
        """Run full spatial metrics on RTX 5090 D GPU for one [H, W, 3] float32 pair in [0, 1]."""
        self._bind_ctx()
        h, w, _ = ref_hwc.shape
        npix = h * w

        d_ref = self._htod(ref_hwc)
        d_tst = self._htod(tst_hwc)
        d_luma_ref = self._alloc(npix * 4)
        d_luma_tst = self._alloc(npix * 4)
        d_sq_err = self._alloc(npix * 4)
        d_l1_err = self._alloc(npix * 4)
        d_tmp_s = self._alloc(npix * 4)
        d_patch_l1 = self._alloc(npix * 4)
        d_blur_ref = self._alloc(npix * 4)
        d_blur_tst = self._alloc(npix * 4)
        d_sobel_ref = self._alloc(npix * 4)
        d_lap_ref = self._alloc(npix * 4)
        d_hf_ref = self._alloc(npix * 4)
        d_sobel_tst = self._alloc(npix * 4)
        d_lap_tst = self._alloc(npix * 4)
        d_hf_tst = self._alloc(npix * 4)

        try:
            c_npix = ctypes.c_int(npix)
            ch = ctypes.c_int(h)
            cw = ctypes.c_int(w)
            g1d = (npix + 255) // 256
            bx, by = 16, 16
            gx, gy = (w + bx - 1) // bx, (h + by - 1) // by

            # 1. Luma & pixel errors
            self._launch(
                "rgb_luma_and_errors",
                (g1d, 1, 1),
                (256, 1, 1),
                [d_ref, d_tst, d_luma_ref, d_luma_tst, d_sq_err, d_l1_err, c_npix],
            )

            # 2. Local 11x11 patch L1 map + Gaussian blurred luma for ref & test
            self._launch("gauss11_scalar_horiz", (gx, gy, 1), (bx, by, 1), [d_l1_err, d_tmp_s, ch, cw])
            self._launch("gauss11_scalar_vert", (gx, gy, 1), (bx, by, 1), [d_tmp_s, d_patch_l1, ch, cw])

            self._launch("gauss11_scalar_horiz", (gx, gy, 1), (bx, by, 1), [d_luma_ref, d_tmp_s, ch, cw])
            self._launch("gauss11_scalar_vert", (gx, gy, 1), (bx, by, 1), [d_tmp_s, d_blur_ref, ch, cw])

            self._launch("gauss11_scalar_horiz", (gx, gy, 1), (bx, by, 1), [d_luma_tst, d_tmp_s, ch, cw])
            self._launch("gauss11_scalar_vert", (gx, gy, 1), (bx, by, 1), [d_tmp_s, d_blur_tst, ch, cw])

            # 3. Sobel, Laplacian & HF maps
            self._launch(
                "sobel_laplacian_hf",
                (gx, gy, 1),
                (bx, by, 1),
                [d_luma_ref, d_blur_ref, d_sobel_ref, d_lap_ref, d_hf_ref, ch, cw],
            )
            self._launch(
                "sobel_laplacian_hf",
                (gx, gy, 1),
                (bx, by, 1),
                [d_luma_tst, d_blur_tst, d_sobel_tst, d_lap_tst, d_hf_tst, ch, cw],
            )

            # 4. Scale-0 SSIM + multi-scale MS-SSIM pyramid on GPU
            ssim_map, cs0_map, lum0_map = self._ssim_on_device(d_ref, d_tst, h, w)
            scale_cs = [float(np.clip(np.mean(cs0_map), 1e-6, 1.0))]
            scale_lum = [float(np.clip(np.mean(lum0_map), 1e-6, 1.0))]

            cur_ref = d_ref
            cur_tst = d_tst
            owns_cur = False
            cur_h, cur_w = h, w
            max_scales = len(MS_SSIM_WEIGHTS)
            for _s in range(1, max_scales):
                if cur_h < 24 or cur_w < 24:
                    break
                nh, nw = cur_h // 2, cur_w // 2
                next_ref = self._alloc(nh * nw * 3 * 4)
                next_tst = self._alloc(nh * nw * 3 * 4)
                ngx, ngy = (nw + bx - 1) // bx, (nh + by - 1) // by
                self._launch(
                    "downsample_2x_rgb",
                    (ngx, ngy, 1),
                    (bx, by, 1),
                    [cur_ref, next_ref, ctypes.c_int(cur_h), ctypes.c_int(cur_w), ctypes.c_int(nh), ctypes.c_int(nw)],
                )
                self._launch(
                    "downsample_2x_rgb",
                    (ngx, ngy, 1),
                    (bx, by, 1),
                    [cur_tst, next_tst, ctypes.c_int(cur_h), ctypes.c_int(cur_w), ctypes.c_int(nh), ctypes.c_int(nw)],
                )
                if owns_cur:
                    self._free(cur_ref, cur_tst)
                cur_ref, cur_tst = next_ref, next_tst
                owns_cur = True
                cur_h, cur_w = nh, nw

                _s_map, cs_s, lum_s = self._ssim_on_device(cur_ref, cur_tst, cur_h, cur_w)
                scale_cs.append(float(np.clip(np.mean(cs_s), 1e-6, 1.0)))
                scale_lum.append(float(np.clip(np.mean(lum_s), 1e-6, 1.0)))

            if owns_cur:
                self._free(cur_ref, cur_tst)

            weights = np.asarray(MS_SSIM_WEIGHTS[: len(scale_cs)], dtype=np.float64)
            weights /= np.sum(weights)
            ms_prod = 1.0
            for j in range(len(weights) - 1):
                ms_prod *= scale_cs[j] ** float(weights[j])
            ms_prod *= (scale_lum[-1] * scale_cs[-1]) ** float(weights[-1])

            return {
                "luma_ref": self._dtoh(d_luma_ref, (h, w)),
                "luma_tst": self._dtoh(d_luma_tst, (h, w)),
                "sq_err": self._dtoh(d_sq_err, (h, w)),
                "l1_err": self._dtoh(d_l1_err, (h, w)),
                "patch_l1": self._dtoh(d_patch_l1, (h, w)),
                "ssim_map": ssim_map,
                "ms_ssim": float(np.clip(ms_prod, 0.0, 1.0)),
                "sobel_ref": self._dtoh(d_sobel_ref, (h, w)),
                "lap_ref": self._dtoh(d_lap_ref, (h, w)),
                "hf_ref": self._dtoh(d_hf_ref, (h, w)),
                "sobel_tst": self._dtoh(d_sobel_tst, (h, w)),
                "lap_tst": self._dtoh(d_lap_tst, (h, w)),
                "hf_tst": self._dtoh(d_hf_tst, (h, w)),
            }
        finally:
            self._free(
                d_ref,
                d_tst,
                d_luma_ref,
                d_luma_tst,
                d_sq_err,
                d_l1_err,
                d_tmp_s,
                d_patch_l1,
                d_blur_ref,
                d_blur_tst,
                d_sobel_ref,
                d_lap_ref,
                d_hf_ref,
                d_sobel_tst,
                d_lap_tst,
                d_hf_tst,
            )

    def evaluate_temporal_step(
        self,
        ref_prev: np.ndarray,
        ref_curr: np.ndarray,
        ref_next: np.ndarray | None,
        tst_curr: np.ndarray,
        hf_ref_prev: np.ndarray,
        hf_ref_curr: np.ndarray,
        hf_tst_prev: np.ndarray,
        hf_tst_curr: np.ndarray,
    ) -> dict[str, np.ndarray]:
        self._bind_ctx()
        h, w, _ = ref_curr.shape
        npix = h * w

        d_rp = self._htod(ref_prev)
        d_rc = self._htod(ref_curr)
        d_rn = self._htod(ref_next if ref_next is not None else ref_curr)
        d_tc = self._htod(tst_curr)
        d_hrp = self._htod(hf_ref_prev)
        d_hrc = self._htod(hf_ref_curr)
        d_htp = self._htod(hf_tst_prev)
        d_htc = self._htod(hf_tst_curr)

        d_tfi_ref = self._alloc(npix * 4)
        d_tfi_tst = self._alloc(npix * 4)
        d_tfi_err = self._alloc(npix * 4)
        d_pcorr = self._alloc(npix * 4)
        d_fcorr = self._alloc(npix * 4)
        d_msq = self._alloc(npix * 4)
        d_fmsq = self._alloc(npix * 4)
        d_gmap = self._alloc(npix * 4)

        try:
            g1d = (npix + 255) // 256
            self._launch(
                "temporal_flicker_and_ghosting",
                (g1d, 1, 1),
                (256, 1, 1),
                [
                    d_rp,
                    d_rc,
                    d_rn,
                    d_tc,
                    d_hrp,
                    d_hrc,
                    d_htp,
                    d_htc,
                    d_tfi_ref,
                    d_tfi_tst,
                    d_tfi_err,
                    d_pcorr,
                    d_fcorr,
                    d_msq,
                    d_fmsq,
                    d_gmap,
                    ctypes.c_int(npix),
                    ctypes.c_int(1 if ref_next is not None else 0),
                ],
            )
            return {
                "tfi_ref": self._dtoh(d_tfi_ref, (h, w)),
                "tfi_tst": self._dtoh(d_tfi_tst, (h, w)),
                "tfi_err": self._dtoh(d_tfi_err, (h, w)),
                "past_corr": self._dtoh(d_pcorr, (h, w)),
                "fut_corr": self._dtoh(d_fcorr, (h, w)),
                "motion_sq": self._dtoh(d_msq, (h, w)),
                "fut_motion_sq": self._dtoh(d_fmsq, (h, w)),
                "ghost_map": self._dtoh(d_gmap, (h, w)),
            }
        finally:
            self._free(
                d_rp,
                d_rc,
                d_rn,
                d_tc,
                d_hrp,
                d_hrc,
                d_htp,
                d_htc,
                d_tfi_ref,
                d_tfi_tst,
                d_tfi_err,
                d_pcorr,
                d_fcorr,
                d_msq,
                d_fmsq,
                d_gmap,
            )


# ==============================================================================
# PyTorch + Kornia Engine (Native `cuda` or `cpu`, plus FFT & Reference Parity)
# ==============================================================================
class PyTorchKorniaEngine:
    """Pure PyTorch + Kornia evaluator (`torch.device('cuda')` or `torch.device('cpu')`)."""

    def __init__(self, device: torch.device) -> None:
        self.device = device
        g1d = torch.tensor(GAUSS11_WEIGHTS, dtype=torch.float32, device=device)
        g2d = torch.outer(g1d, g1d)
        self._g2d_1ch = g2d.view(1, 1, 11, 11)
        self._g2d_3ch = g2d.view(1, 1, 11, 11).repeat(3, 1, 1, 1)

        sobel_x = torch.tensor([[-1.0, 0.0, 1.0], [-2.0, 0.0, 2.0], [-1.0, 0.0, 1.0]], device=device) * 0.25
        sobel_y = torch.tensor([[-1.0, -2.0, -1.0], [0.0, 0.0, 0.0], [1.0, 2.0, 1.0]], device=device) * 0.25
        lap = torch.tensor([[1.0, 1.0, 1.0], [1.0, -8.0, 1.0], [1.0, 1.0, 1.0]], device=device) * 0.125
        self._sobel_x = sobel_x.view(1, 1, 3, 3)
        self._sobel_y = sobel_y.view(1, 1, 3, 3)
        self._lap = lap.view(1, 1, 3, 3)

    @torch.no_grad()
    def _ms_ssim_torch(self, ref_bchw: torch.Tensor, tst_bchw: torch.Tensor) -> float:
        c1 = 0.0001
        c2 = 0.0009
        cur_x = ref_bchw
        cur_y = tst_bchw
        cs_list: list[float] = []
        lum_list: list[float] = []

        for s in range(len(MS_SSIM_WEIGHTS)):
            if s > 0:
                if cur_x.shape[-2] < 24 or cur_x.shape[-1] < 24:
                    break
                cur_x = F.avg_pool2d(cur_x, kernel_size=2, stride=2)
                cur_y = F.avg_pool2d(cur_y, kernel_size=2, stride=2)

            px = F.pad(cur_x, (5, 5, 5, 5), mode="reflect")
            py = F.pad(cur_y, (5, 5, 5, 5), mode="reflect")
            mu1 = F.conv2d(px, self._g2d_3ch, groups=3)
            mu2 = F.conv2d(py, self._g2d_3ch, groups=3)
            mu1_sq = mu1 * mu1
            mu2_sq = mu2 * mu2
            mu12 = mu1 * mu2

            sig1_sq = torch.clamp(F.conv2d(px * px, self._g2d_3ch, groups=3) - mu1_sq, min=0.0)
            sig2_sq = torch.clamp(F.conv2d(py * py, self._g2d_3ch, groups=3) - mu2_sq, min=0.0)
            sig12 = F.conv2d(px * py, self._g2d_3ch, groups=3) - mu12

            lum = (2.0 * mu12 + c1) / (mu1_sq + mu2_sq + c1)
            cs = (2.0 * sig12 + c2) / (sig1_sq + sig2_sq + c2)
            cs_list.append(float(torch.clamp(cs.mean(), 1e-6, 1.0).item()))
            lum_list.append(float(torch.clamp(lum.mean(), 1e-6, 1.0).item()))

        w = np.asarray(MS_SSIM_WEIGHTS[: len(cs_list)], dtype=np.float64)
        w /= np.sum(w)
        prod = 1.0
        for j in range(len(w) - 1):
            prod *= cs_list[j] ** float(w[j])
        prod *= (lum_list[-1] * cs_list[-1]) ** float(w[-1])
        return float(np.clip(prod, 0.0, 1.0))

    @torch.no_grad()
    def evaluate_pair(self, ref_hwc: np.ndarray, tst_hwc: np.ndarray) -> dict[str, Any]:
        ref_t = torch.from_numpy(np.ascontiguousarray(ref_hwc)).to(self.device, dtype=torch.float32)
        tst_t = torch.from_numpy(np.ascontiguousarray(tst_hwc)).to(self.device, dtype=torch.float32)
        ref_b = ref_t.permute(2, 0, 1).unsqueeze(0)
        tst_b = tst_t.permute(2, 0, 1).unsqueeze(0)

        w_luma = torch.tensor([0.2126, 0.7152, 0.0722], device=self.device).view(1, 3, 1, 1)
        luma_ref = (ref_b * w_luma).sum(dim=1, keepdim=True)
        luma_tst = (tst_b * w_luma).sum(dim=1, keepdim=True)

        diff = tst_b - ref_b
        sq_err = (diff * diff).mean(dim=1, keepdim=True)
        l1_err = diff.abs().mean(dim=1, keepdim=True)

        patch_l1 = F.conv2d(F.pad(l1_err, (5, 5, 5, 5), mode="reflect"), self._g2d_1ch)
        ssim_3ch = kornia.metrics.ssim(tst_b, ref_b, window_size=11, max_val=1.0)
        ssim_map = ssim_3ch.mean(dim=1, keepdim=True)
        ms_ssim_val = self._ms_ssim_torch(ref_b, tst_b)

        blur_ref = F.conv2d(F.pad(luma_ref, (5, 5, 5, 5), mode="reflect"), self._g2d_1ch)
        blur_tst = F.conv2d(F.pad(luma_tst, (5, 5, 5, 5), mode="reflect"), self._g2d_1ch)

        lref_p = F.pad(luma_ref, (1, 1, 1, 1), mode="reflect")
        ltst_p = F.pad(luma_tst, (1, 1, 1, 1), mode="reflect")
        sobel_ref = torch.sqrt(F.conv2d(lref_p, self._sobel_x) ** 2 + F.conv2d(lref_p, self._sobel_y) ** 2)
        sobel_tst = torch.sqrt(F.conv2d(ltst_p, self._sobel_x) ** 2 + F.conv2d(ltst_p, self._sobel_y) ** 2)
        lap_ref = F.conv2d(lref_p, self._lap).abs()
        lap_tst = F.conv2d(ltst_p, self._lap).abs()

        return {
            "luma_ref": luma_ref[0, 0].cpu().numpy(),
            "luma_tst": luma_tst[0, 0].cpu().numpy(),
            "sq_err": sq_err[0, 0].cpu().numpy(),
            "l1_err": l1_err[0, 0].cpu().numpy(),
            "patch_l1": patch_l1[0, 0].cpu().numpy(),
            "ssim_map": ssim_map[0, 0].cpu().numpy(),
            "ms_ssim": ms_ssim_val,
            "sobel_ref": sobel_ref[0, 0].cpu().numpy(),
            "lap_ref": lap_ref[0, 0].cpu().numpy(),
            "hf_ref": (luma_ref - blur_ref)[0, 0].cpu().numpy(),
            "sobel_tst": sobel_tst[0, 0].cpu().numpy(),
            "lap_tst": lap_tst[0, 0].cpu().numpy(),
            "hf_tst": (luma_tst - blur_tst)[0, 0].cpu().numpy(),
        }

    @torch.no_grad()
    def evaluate_temporal_step(
        self,
        ref_prev: np.ndarray,
        ref_curr: np.ndarray,
        ref_next: np.ndarray | None,
        tst_curr: np.ndarray,
        hf_ref_prev: np.ndarray,
        hf_ref_curr: np.ndarray,
        hf_tst_prev: np.ndarray,
        hf_tst_curr: np.ndarray,
    ) -> dict[str, np.ndarray]:
        rp = torch.from_numpy(ref_prev).to(self.device)
        rc = torch.from_numpy(ref_curr).to(self.device)
        tc = torch.from_numpy(tst_curr).to(self.device)
        hrp = torch.from_numpy(hf_ref_prev).to(self.device)
        hrc = torch.from_numpy(hf_ref_curr).to(self.device)
        htp = torch.from_numpy(hf_tst_prev).to(self.device)
        htc = torch.from_numpy(hf_tst_curr).to(self.device)

        tfi_ref = (hrc - hrp).abs()
        tfi_tst = (htc - htp).abs()
        tfi_err = ((htc - hrc) - (htp - hrp)).abs()

        e = tc - rc
        dp = rp - rc
        m_sq = (dp * dp).mean(dim=-1)
        p_corr = torch.clamp((e * dp).mean(dim=-1), min=0.0)
        if ref_next is not None:
            rn = torch.from_numpy(ref_next).to(self.device)
            df = rn - rc
            fm_sq = (df * df).mean(dim=-1)
            f_corr = torch.clamp((e * df).mean(dim=-1), min=0.0)
        else:
            fm_sq = torch.zeros_like(m_sq)
            f_corr = torch.zeros_like(p_corr)

        asym = torch.clamp(p_corr - f_corr, min=0.0)
        wake_w = 1.0 / (1.0 + 12.0 * hrc.abs())
        ghost_map = torch.where(m_sq > 0.0004, wake_w * asym / torch.sqrt(m_sq + 1e-5), torch.zeros_like(asym))

        return {
            "tfi_ref": tfi_ref.cpu().numpy(),
            "tfi_tst": tfi_tst.cpu().numpy(),
            "tfi_err": tfi_err.cpu().numpy(),
            "past_corr": p_corr.cpu().numpy(),
            "fut_corr": f_corr.cpu().numpy(),
            "motion_sq": m_sq.cpu().numpy(),
            "fut_motion_sq": fm_sq.cpu().numpy(),
            "ghost_map": ghost_map.cpu().numpy(),
        }


class DualAccelerator:
    """Selects native PyTorch CUDA when supported, RTX 5090 D NVRTC PTX-JIT CUDA on sm_120, or CPU."""

    def __init__(self, requested_device: str = "auto") -> None:
        req = requested_device.strip().lower()
        self.backend_kind = "torch_cpu"
        self.device_description = "CPU (PyTorch + Kornia)"
        self.is_cuda = False
        self._engine: NvrtcCudaEngine | PyTorchKorniaEngine
        self._fft_device = torch.device("cpu")

        if req in ("auto", "cuda", "gpu"):
            torch_cuda_works = False
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", UserWarning)
                if torch.cuda.is_available():
                    try:
                        probe = torch.ones(2, device="cuda") + 1.0
                        _ = float(probe.sum().item())
                        torch_cuda_works = True
                    except RuntimeError:
                        torch_cuda_works = False

            if torch_cuda_works:
                dev_name = torch.cuda.get_device_name(0)
                cap = torch.cuda.get_device_capability(0)
                self.backend_kind = "torch_cuda"
                self.device_description = f"cuda:0 ({dev_name}, sm_{cap[0]}{cap[1]} via PyTorch+Kornia)"
                self.is_cuda = True
                self._fft_device = torch.device("cuda")
                self._engine = PyTorchKorniaEngine(torch.device("cuda"))
                return

            # PyTorch lacks sm_120 cubin -> engage direct NVRTC PTX-JIT CUDA Driver engine!
            try:
                nvrtc_eng = NvrtcCudaEngine(0)
                self.backend_kind = "nvrtc_ptx_cuda"
                self.device_description = (
                    f"cuda:0 ({nvrtc_eng.device_name}, {nvrtc_eng.compute_capability} "
                    f"via NVRTC {nvrtc_eng.ptx_arch} PTX-JIT + PyTorch/Kornia)"
                )
                self.is_cuda = True
                self._engine = nvrtc_eng
                return
            except Exception as exc:
                if req in ("cuda", "gpu"):
                    raise RuntimeError(f"CUDA acceleration requested but unavailable: {exc}") from exc

        self._engine = PyTorchKorniaEngine(torch.device("cpu"))

    def evaluate_pair(self, ref_hwc: np.ndarray, tst_hwc: np.ndarray) -> dict[str, Any]:
        return self._engine.evaluate_pair(ref_hwc, tst_hwc)

    def evaluate_temporal_step(self, *args: Any, **kwargs: Any) -> dict[str, np.ndarray]:
        return self._engine.evaluate_temporal_step(*args, **kwargs)

    @torch.no_grad()
    def compute_fft_retention(self, luma_ref: np.ndarray, luma_tst: np.ndarray) -> dict[str, float]:
        """Compute 2D Hann-windowed radial PSD high-frequency detail retention via `torch.fft.rfft2`."""
        h, w = luma_ref.shape
        r_t = torch.from_numpy(luma_ref).to(self._fft_device, dtype=torch.float32)
        t_t = torch.from_numpy(luma_tst).to(self._fft_device, dtype=torch.float32)

        wy = torch.hann_window(h, periodic=False, device=self._fft_device, dtype=torch.float32).unsqueeze(1)
        wx = torch.hann_window(w, periodic=False, device=self._fft_device, dtype=torch.float32).unsqueeze(0)
        win = wy * wx

        r_z = (r_t - r_t.mean()) * win
        t_z = (t_t - t_t.mean()) * win

        psd_ref = torch.fft.rfft2(r_z).abs().square()
        psd_tst = torch.fft.rfft2(t_z).abs().square()

        fy = (torch.fft.fftfreq(h, device=self._fft_device) * 2.0).unsqueeze(1)  # [-1, 1] Nyquist units
        fx = (torch.fft.rfftfreq(w, device=self._fft_device) * 2.0).unsqueeze(0)  # [0, 1] Nyquist units
        fr = torch.sqrt(fy * fy + fx * fx)

        def _band_amp_ratio(lo: float, hi: float) -> float:
            mask = (fr >= lo) & (fr <= hi)
            e_ref = float(psd_ref[mask].sum().item())
            e_tst = float(psd_tst[mask].sum().item())
            if e_ref <= 1e-12:
                return 1.0
            return float(math.sqrt(max(0.0, e_tst) / e_ref))

        return {
            "hf_fft_retention": round(_band_amp_ratio(0.25, 0.85), 4),
            "mid_hf_fft_retention": round(_band_amp_ratio(0.15, 0.50), 4),
            "ultra_hf_fft_retention": round(_band_amp_ratio(0.50, 0.95), 4),
        }


# ==============================================================================
# Metric Extraction, Visual Crops & Self-Contained HTML Reporting
# ==============================================================================
def load_rgb_float(path: Path, target_hw: tuple[int, int] | None = None) -> tuple[np.ndarray, bool]:
    with Image.open(path) as im:
        rgb = im.convert("RGB")
        resized = False
        if target_hw is not None and (rgb.height, rgb.width) != target_hw:
            rgb = rgb.resize((target_hw[1], target_hw[0]), Image.Resampling.BICUBIC)
            resized = True
        arr = np.asarray(rgb, dtype=np.float32) / 255.0
    return arr, resized


def resolve_frame_sequence(path_or_dir: Path) -> list[Path]:
    p = Path(path_or_dir)
    if p.is_file():
        return [p]
    if p.is_dir():
        # Ignore debug auxiliary dumps (_hdr, _depth, _mv, _reactive) when matching main color frames
        files = sorted(
            f
            for f in p.iterdir()
            if f.is_file()
            and f.suffix.lower() in IMAGE_EXTENSIONS
            and not any(tag in f.stem.lower() for tag in ("_hdr", "_depth", "_mv", "_reactive", "_crop_"))
        )
        if not files:
            raise FileNotFoundError(f"No image frames found in directory '{p}'")
        return files
    raise FileNotFoundError(f"Input path does not exist: '{p}'")


def compute_edge_sharpness_metrics(
    sobel_ref: np.ndarray,
    lap_ref: np.ndarray,
    sobel_tst: np.ndarray,
    lap_tst: np.ndarray,
) -> tuple[dict[str, Any], np.ndarray]:
    """
    Compute Edge Sharpness Preservation Ratio (ESPR) on a 1px-dilated non-flat reference edge mask.
    ~1.0 = matched native sharpness, <0.85 = blurry, >1.25 = oversharpened / ringing.
    """
    q85 = float(np.percentile(sobel_ref, 85.0))
    thresh = max(0.025, q85)
    raw_mask = sobel_ref >= thresh
    if int(np.count_nonzero(raw_mask)) < 64:
        raw_mask = sobel_ref >= max(1e-4, float(np.percentile(sobel_ref, 95.0)))
    edge_mask = ndimage.binary_dilation(raw_mask, iterations=1)

    if not np.any(edge_mask):
        return (
            {
                "edge_sharpness_ratio": 1.0,
                "sobel_edge_ratio": 1.0,
                "laplacian_edge_ratio": 1.0,
                "edge_pixel_fraction": 0.0,
                "classification": "flat_scene",
            },
            edge_mask,
        )

    s_ref = float(np.sqrt(np.mean(np.square(sobel_ref[edge_mask])) + 1e-12))
    s_tst = float(np.sqrt(np.mean(np.square(sobel_tst[edge_mask])) + 1e-12))
    l_ref = float(np.sqrt(np.mean(np.square(lap_ref[edge_mask])) + 1e-12))
    l_tst = float(np.sqrt(np.mean(np.square(lap_tst[edge_mask])) + 1e-12))

    e_ref = float(np.sqrt(np.mean(np.square(sobel_ref[edge_mask]) + 0.5 * np.square(lap_ref[edge_mask])) + 1e-12))
    e_tst = float(np.sqrt(np.mean(np.square(sobel_tst[edge_mask]) + 0.5 * np.square(lap_tst[edge_mask])) + 1e-12))
    espr = e_tst / e_ref

    if espr < 0.85:
        cls = "blurry"
    elif espr > 1.25:
        cls = "oversharpened_ringing"
    else:
        cls = "matched_native"

    return (
        {
            "edge_sharpness_ratio": round(espr, 4),
            "sobel_edge_ratio": round(s_tst / s_ref, 4),
            "laplacian_edge_ratio": round(l_tst / l_ref, 4),
            "edge_pixel_fraction": round(float(np.mean(edge_mask)), 4),
            "classification": cls,
        },
        edge_mask,
    )


def compute_hud_exactness(
    ref_rgb: np.ndarray,
    tst_rgb: np.ndarray,
    hud_mask: np.ndarray | None = None,
    border_fraction: float = 0.08,
) -> dict[str, Any]:
    h, w, _ = ref_rgb.shape
    if hud_mask is not None:
        mask = hud_mask.astype(bool)
        region_kind = "custom_mask"
    else:
        bh = max(4, int(round(h * border_fraction)))
        mask = np.zeros((h, w), dtype=bool)
        mask[:bh, :] = True
        mask[h - bh :, :] = True
        region_kind = f"top_bottom_{int(border_fraction * 100)}pct_border"

    abs_diff = np.max(np.abs(tst_rgb[mask] - ref_rgb[mask]), axis=-1)
    sq_diff = np.mean(np.square(tst_rgb[mask] - ref_rgb[mask]), axis=-1)
    mse = float(np.mean(sq_diff))
    psnr = 100.0 if mse <= 1e-10 else min(100.0, 10.0 * math.log10(1.0 / mse))
    exact_ratio = float(np.mean(abs_diff <= (1.0 / 255.0 + 1e-5)))

    return {
        "region": region_kind,
        "exact_pixel_ratio": round(exact_ratio, 5),
        "hud_psnr_db": round(psnr, 2),
        "hud_mean_l1": round(float(np.mean(abs_diff)), 6),
        "hud_max_abs_err": round(float(np.max(abs_diff)) if abs_diff.size else 0.0, 5),
    }


def _heatmap_turbo_approx(norm_map: np.ndarray) -> np.ndarray:
    """Convert `[H, W]` float in `[0, 1]` to a perceptual fire/magma RGB uint8 heatmap."""
    v = np.clip(norm_map, 0.0, 1.0)
    r = np.clip(v * 2.2, 0.0, 1.0)
    g = np.clip((v - 0.30) * 1.8, 0.0, 1.0)
    b = np.clip(
        np.where(v < 0.4, v * 1.6, 0.64 - (v - 0.4) * 0.9) + np.clip((v - 0.8) * 3.0, 0.0, 1.0),
        0.0,
        1.0,
    )
    rgb = np.stack([r, g, b], axis=-1)
    return np.clip(np.round(rgb * 255.0), 0, 255).astype(np.uint8)


def _find_hotspot_box(score_map: np.ndarray, crop_size: int = 128, exclude_boxes: list[tuple[int, int]] | None = None) -> tuple[int, int, int, int]:
    h, w = score_map.shape
    ch = min(crop_size, h)
    cw = min(crop_size, w)
    work = score_map.copy()
    if exclude_boxes:
        for ex_x, ex_y in exclude_boxes:
            y0 = max(0, ex_y - ch // 2)
            y1 = min(h, ex_y + ch + ch // 2)
            x0 = max(0, ex_x - cw // 2)
            x1 = min(w, ex_x + cw + cw // 2)
            work[y0:y1, x0:x1] *= 0.05

    smoothed = ndimage.uniform_filter(work, size=min(24, min(h, w)))
    py, px = np.unravel_index(int(np.argmax(smoothed)), smoothed.shape)
    x0 = int(np.clip(px - cw // 2, 0, max(0, w - cw)))
    y0 = int(np.clip(py - ch // 2, 0, max(0, h - ch)))
    return x0, y0, cw, ch


def render_side_by_side_crop(
    ref_rgb: np.ndarray,
    tst_rgb: np.ndarray,
    heat_map: np.ndarray,
    box: tuple[int, int, int, int],
    title: str,
    candidate_label: str,
    heat_label: str,
    out_path: Path,
    zoom: int = 3,
    heat_gain: float = 6.0,
) -> dict[str, Any]:
    x0, y0, cw, ch = box
    ref_patch = np.clip(np.round(ref_rgb[y0 : y0 + ch, x0 : x0 + cw] * 255.0), 0, 255).astype(np.uint8)
    tst_patch = np.clip(np.round(tst_rgb[y0 : y0 + ch, x0 : x0 + cw] * 255.0), 0, 255).astype(np.uint8)
    heat_patch = _heatmap_turbo_approx(heat_map[y0 : y0 + ch, x0 : x0 + cw] * heat_gain)

    zw, zh = cw * zoom, ch * zoom
    im_ref = Image.fromarray(ref_patch).resize((zw, zh), Image.Resampling.NEAREST)
    im_tst = Image.fromarray(tst_patch).resize((zw, zh), Image.Resampling.NEAREST)
    im_heat = Image.fromarray(heat_patch).resize((zw, zh), Image.Resampling.NEAREST)

    pad = 12
    header_h = 52
    canvas_w = pad * 4 + zw * 3
    canvas_h = header_h + zh + pad
    canvas = Image.new("RGB", (canvas_w, canvas_h), (18, 22, 30))
    draw = ImageDraw.Draw(canvas)

    draw.text((pad, 8), f"{title}  [Crop ({x0},{y0}) {cw}x{ch} @ {zoom}x Nearest]", fill=(235, 240, 248))
    col_labels = [
        "Native Reference",
        candidate_label,
        heat_label,
    ]
    for idx, (panel, lbl) in enumerate(zip((im_ref, im_tst, im_heat), col_labels)):
        px = pad + idx * (zw + pad)
        draw.text((px, 30), lbl, fill=(165, 185, 215))
        canvas.paste(panel, (px, header_h))
        draw.rectangle([px - 1, header_h - 1, px + zw, header_h + zh], outline=(58, 70, 92), width=1)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    canvas.save(out_path, format="PNG")

    buf = io.BytesIO()
    canvas.save(buf, format="PNG")
    b64 = base64.b64encode(buf.getvalue()).decode("ascii")
    return {
        "title": title,
        "box": {"x": x0, "y": y0, "w": cw, "h": ch},
        "path": str(out_path),
        "data_uri": f"data:image/png;base64,{b64}",
    }


def evaluate_candidate_sequence(
    accel: DualAccelerator,
    ref_frames: list[np.ndarray],
    tst_frames: list[np.ndarray],
    label: str,
    crops_dir: Path | None = None,
    hud_mask: np.ndarray | None = None,
    resized_any: bool = False,
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    """Evaluate all Static & Dynamic IQ metrics across a 1..N frame sequence."""
    if len(ref_frames) != len(tst_frames):
        raise ValueError(f"Frame count mismatch for '{label}': ref={len(ref_frames)} vs test={len(tst_frames)}")

    n_frames = len(ref_frames)
    psnrs: list[float] = []
    ssims: list[float] = []
    ms_ssims: list[float] = []
    esprs: list[float] = []
    sobel_ratios: list[float] = []
    lap_ratios: list[float] = []
    hf_ffts: list[float] = []
    mid_ffts: list[float] = []
    ultra_ffts: list[float] = []
    p99_l1s: list[float] = []
    p01_ssims: list[float] = []
    hud_reports: list[dict[str, Any]] = []

    hf_refs: list[np.ndarray] = []
    hf_tsts: list[np.ndarray] = []
    sobel_refs: list[np.ndarray] = []
    luma_refs: list[np.ndarray] = []
    luma_tsts: list[np.ndarray] = []

    worst_patch_frame = 0
    worst_patch_val = -1.0
    worst_patch_map: np.ndarray | None = None
    worst_edge_map: np.ndarray | None = None

    t0 = time.perf_counter()
    for idx in range(n_frames):
        ref_f = ref_frames[idx]
        tst_f = tst_frames[idx]
        sp = accel.evaluate_pair(ref_f, tst_f)

        mse = float(np.mean(sp["sq_err"]))
        psnr = 100.0 if mse <= 1e-10 else min(100.0, 10.0 * math.log10(1.0 / mse))
        ssim_val = float(np.mean(sp["ssim_map"]))
        ms_ssim_val = float(sp["ms_ssim"])

        edge_info, _ = compute_edge_sharpness_metrics(
            sp["sobel_ref"], sp["lap_ref"], sp["sobel_tst"], sp["lap_tst"]
        )
        fft_info = accel.compute_fft_retention(sp["luma_ref"], sp["luma_tst"])
        hud_info = compute_hud_exactness(ref_f, tst_f, hud_mask=hud_mask)

        p99_l1 = float(np.percentile(sp["patch_l1"], 99.0))
        p01_ssim = float(np.percentile(sp["ssim_map"], 1.0))

        psnrs.append(psnr)
        ssims.append(ssim_val)
        ms_ssims.append(ms_ssim_val)
        esprs.append(edge_info["edge_sharpness_ratio"])
        sobel_ratios.append(edge_info["sobel_edge_ratio"])
        lap_ratios.append(edge_info["laplacian_edge_ratio"])
        hf_ffts.append(fft_info["hf_fft_retention"])
        mid_ffts.append(fft_info["mid_hf_fft_retention"])
        ultra_ffts.append(fft_info["ultra_hf_fft_retention"])
        p99_l1s.append(p99_l1)
        p01_ssims.append(p01_ssim)
        hud_reports.append(hud_info)

        hf_refs.append(sp["hf_ref"])
        hf_tsts.append(sp["hf_tst"])
        sobel_refs.append(sp["sobel_ref"])
        luma_refs.append(sp["luma_ref"])
        luma_tsts.append(sp["luma_tst"])

        if p99_l1 > worst_patch_val:
            worst_patch_val = p99_l1
            worst_patch_frame = idx
            worst_patch_map = sp["l1_err"]
            worst_edge_map = sp["sobel_ref"]

    # Dynamic / Temporal IQ (when sequence has >= 2 frames)
    dynamic_metrics: dict[str, Any] = {"available": n_frames >= 2, "frame_count": n_frames}
    peak_ghost_frame = 0
    peak_ghost_val = -1.0
    peak_ghost_map: np.ndarray | None = None

    if n_frames >= 2:
        tfi_ref_vals: list[float] = []
        tfi_tst_vals: list[float] = []
        tfi_err_vals: list[float] = []
        asym_num = 0.0
        asym_den = 0.0
        wake_l1_vals: list[float] = []

        for t in range(1, n_frames):
            ref_next = ref_frames[t + 1] if (t + 1 < n_frames) else None
            tm = accel.evaluate_temporal_step(
                ref_frames[t - 1],
                ref_frames[t],
                ref_next,
                tst_frames[t],
                hf_refs[t - 1],
                hf_refs[t],
                hf_tsts[t - 1],
                hf_tsts[t],
            )

            # Fine-edge / detail mask for TFI
            detail_strength = np.abs(hf_refs[t]) + np.abs(hf_refs[t - 1]) + np.abs(hf_tsts[t])
            d_thresh = max(0.015, float(np.percentile(detail_strength, 75.0)))
            d_mask = detail_strength >= d_thresh
            if not np.any(d_mask):
                d_mask = np.ones_like(detail_strength, dtype=bool)

            tfi_ref_vals.append(float(np.mean(tm["tfi_ref"][d_mask])))
            tfi_tst_vals.append(float(np.mean(tm["tfi_tst"][d_mask])))
            tfi_err_vals.append(float(np.mean(tm["tfi_err"][d_mask])))

            # Motion Ghosting / Trail Score (GTS)
            # Evaluate causal history lag specifically in the vacated disocclusion wake
            # (pixels that changed since t-1 AND lie outside a 3px spatial halo around frame t's
            # current edges, cleanly separating temporal ghost trails from spatial blur/ringing!)
            past_motion = tm["motion_sq"] > 0.0009
            curr_edge_thresh = max(0.035, float(np.percentile(sobel_refs[t], 88.0)))
            curr_edge_halo = ndimage.binary_dilation(sobel_refs[t] >= curr_edge_thresh, iterations=3)
            vacated_wake = past_motion & (~curr_edge_halo)
            if not np.any(vacated_wake):
                vacated_wake = past_motion

            if ref_next is not None:
                fut_wake = (tm["fut_motion_sq"] > 0.0009) & (~curr_edge_halo)
                both_wake = vacated_wake | fut_wake
                if np.any(both_wake):
                    p_sum = float(np.sum(tm["past_corr"][both_wake]))
                    f_sum = float(np.sum(tm["fut_corr"][both_wake]))
                    asym_num += max(0.0, p_sum - f_sum)
                    asym_den += float(np.sum(tm["motion_sq"][vacated_wake])) + 1e-7
            elif np.any(vacated_wake):
                asym_num += float(np.sum(tm["past_corr"][vacated_wake]))
                asym_den += float(np.sum(tm["motion_sq"][vacated_wake])) + 1e-7

            wake_ghost_map = np.where(curr_edge_halo, 0.0, tm["ghost_map"])
            if np.any(vacated_wake):
                g_score_frame = float(np.percentile(wake_ghost_map[vacated_wake], 95.0))
                wake_l1_vals.append(float(np.mean(wake_ghost_map[vacated_wake])))
                if g_score_frame > peak_ghost_val:
                    peak_ghost_val = g_score_frame
                    peak_ghost_frame = t
                    peak_ghost_map = wake_ghost_map

        # 3-frame temporal sign-reversal shimmer ratio
        osc_ratio = 1.0
        if n_frames >= 3:
            osc_ref_acc = 0.0
            osc_tst_acc = 0.0
            for t in range(1, n_frames - 1):
                dr0 = hf_refs[t] - hf_refs[t - 1]
                dr1 = hf_refs[t + 1] - hf_refs[t]
                dt0 = hf_tsts[t] - hf_tsts[t - 1]
                dt1 = hf_tsts[t + 1] - hf_tsts[t]
                osc_ref_acc += float(np.mean(np.maximum(0.0, -(dr0 * dr1))))
                osc_tst_acc += float(np.mean(np.maximum(0.0, -(dt0 * dt1))))
            osc_ratio = (osc_tst_acc + 1e-7) / (osc_ref_acc + 1e-7)

        tfi_ref_mean = float(np.mean(tfi_ref_vals))
        tfi_tst_mean = float(np.mean(tfi_tst_vals))
        tfi_ratio = tfi_tst_mean / max(tfi_ref_mean, 1e-6)
        gts = asym_num / max(asym_den, 1e-7)

        dynamic_metrics.update(
            {
                "tfi_ref": round(tfi_ref_mean, 6),
                "tfi_test": round(tfi_tst_mean, 6),
                "tfi_ratio": round(tfi_ratio, 4),
                "tfi_excess_hf_error": round(float(np.mean(tfi_err_vals)), 6),
                "temporal_oscillation_ratio": round(osc_ratio, 4),
                "motion_ghosting_trail_score": round(gts, 4),
                "wake_trail_intensity": round(float(np.mean(wake_l1_vals)) if wake_l1_vals else 0.0, 5),
                "peak_ghost_frame": int(peak_ghost_frame),
            }
        )

    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    mean_espr = float(np.mean(esprs))
    if mean_espr < 0.85:
        sharp_class = "blurry"
    elif mean_espr > 1.25:
        sharp_class = "oversharpened_ringing"
    else:
        sharp_class = "matched_native"

    slug = "".join(ch if ch.isalnum() else "_" for ch in label.lower()).strip("_") or "candidate"
    crops_meta: list[dict[str, Any]] = []
    if crops_dir is not None and worst_patch_map is not None and worst_edge_map is not None:
        used_boxes: list[tuple[int, int]] = []
        f_idx = worst_patch_frame

        # Crop 1: Worst-1% Localized Error Hotspot
        b1 = _find_hotspot_box(worst_patch_map, crop_size=128, exclude_boxes=used_boxes)
        used_boxes.append((b1[0], b1[1]))
        crops_meta.append(
            render_side_by_side_crop(
                ref_frames[f_idx],
                tst_frames[f_idx],
                worst_patch_map,
                b1,
                title=f"{label} — Worst-1% Patch Error Hotspot (Frame {f_idx})",
                candidate_label=label,
                heat_label="6x RGB Abs Error Heatmap",
                out_path=crops_dir / f"{slug}_crop1_worst_patch.png",
                heat_gain=6.0,
            )
        )

        # Crop 2: Fine Edge / Foliage High-Frequency Detail Region
        b2 = _find_hotspot_box(worst_edge_map, crop_size=128, exclude_boxes=used_boxes)
        used_boxes.append((b2[0], b2[1]))
        crops_meta.append(
            render_side_by_side_crop(
                ref_frames[f_idx],
                tst_frames[f_idx],
                worst_patch_map,
                b2,
                title=f"{label} — High-Frequency Edge Sharpness Region (Frame {f_idx})",
                candidate_label=label,
                heat_label="6x RGB Abs Error Heatmap",
                out_path=crops_dir / f"{slug}_crop2_edge_detail.png",
                heat_gain=6.0,
            )
        )

        # Crop 3: Peak Motion Ghosting Wake (when multi-frame motion exists)
        if peak_ghost_map is not None and peak_ghost_val > 1e-4:
            b3 = _find_hotspot_box(peak_ghost_map, crop_size=128)
            crops_meta.append(
                render_side_by_side_crop(
                    ref_frames[peak_ghost_frame],
                    tst_frames[peak_ghost_frame],
                    peak_ghost_map,
                    b3,
                    title=f"{label} — Motion Ghosting / Wake Trail Hotspot (Frame {peak_ghost_frame})",
                    candidate_label=label,
                    heat_label="5x Causal Ghost Trail Map",
                    out_path=crops_dir / f"{slug}_crop3_motion_ghost.png",
                    heat_gain=5.0,
                )
            )

    summary = {
        "label": label,
        "frames_evaluated": n_frames,
        "resized_to_reference": resized_any,
        "eval_time_ms": round(elapsed_ms, 2),
        "static_iq": {
            "psnr_db": round(float(np.mean(psnrs)), 3),
            "ssim": round(float(np.mean(ssims)), 5),
            "ms_ssim": round(float(np.mean(ms_ssims)), 5),
            "edge_sharpness_ratio": round(mean_espr, 4),
            "sobel_edge_ratio": round(float(np.mean(sobel_ratios)), 4),
            "laplacian_edge_ratio": round(float(np.mean(lap_ratios)), 4),
            "sharpness_classification": sharp_class,
            "hf_fft_retention": round(float(np.mean(hf_ffts)), 4),
            "mid_hf_fft_retention": round(float(np.mean(mid_ffts)), 4),
            "ultra_hf_fft_retention": round(float(np.mean(ultra_ffts)), 4),
            "hud_ui": {
                "region": hud_reports[0]["region"],
                "exact_pixel_ratio": round(float(np.mean([h["exact_pixel_ratio"] for h in hud_reports])), 5),
                "hud_psnr_db": round(float(np.mean([h["hud_psnr_db"] for h in hud_reports])), 2),
                "hud_max_abs_err": round(float(np.max([h["hud_max_abs_err"] for h in hud_reports])), 5),
            },
        },
        "worst_1pct_patch": {
            "p99_local_l1_mean": round(float(np.mean(p99_l1s)), 5),
            "p99_local_l1_max": round(float(np.max(p99_l1s)), 5),
            "p01_local_ssim_mean": round(float(np.mean(p01_ssims)), 5),
            "p01_local_ssim_min": round(float(np.min(p01_ssims)), 5),
            "worst_frame_index": int(worst_patch_frame),
        },
        "dynamic_iq": dynamic_metrics,
        "crops": [{"title": c["title"], "box": c["box"], "path": c["path"]} for c in crops_meta],
    }
    return summary, crops_meta


def generate_html_report(report: dict[str, Any], all_crops: dict[str, list[dict[str, Any]]]) -> str:
    """Build an offline, single-file self-contained dark-mode HTML visual diff & IQ dashboard."""
    rows_html: list[str] = []
    for cand in report["candidates"]:
        st = cand["static_iq"]
        wp = cand["worst_1pct_patch"]
        dy = cand["dynamic_iq"]

        espr = st["edge_sharpness_ratio"]
        espr_cls = "good" if 0.85 <= espr <= 1.25 else "warn"
        tfi_str = f"{dy['tfi_ratio']:.3f}" if dy.get("available") else "N/A"
        tfi_cls = "good" if (not dy.get("available") or dy["tfi_ratio"] <= 1.20) else "bad"
        gts_str = f"{dy['motion_ghosting_trail_score']:.4f}" if dy.get("available") else "N/A"
        gts_cls = "good" if (not dy.get("available") or dy["motion_ghosting_trail_score"] <= 0.04) else "bad"

        rows_html.append(
            f"<tr>"
            f"<td><strong>{html.escape(cand['label'])}</strong></td>"
            f"<td>{cand['frames_evaluated']}</td>"
            f"<td>{st['psnr_db']:.2f} dB</td>"
            f"<td>{st['ssim']:.4f}</td>"
            f"<td>{st['ms_ssim']:.4f}</td>"
            f"<td class='{espr_cls}'>{espr:.3f} <small>({html.escape(st['sharpness_classification'])})</small></td>"
            f"<td>{st['hf_fft_retention']:.3f}</td>"
            f"<td>{wp['p99_local_l1_max']:.4f} / {wp['p01_local_ssim_min']:.4f}</td>"
            f"<td class='{tfi_cls}'>{tfi_str}</td>"
            f"<td class='{gts_cls}'>{gts_str}</td>"
            f"<td>{st['hud_ui']['exact_pixel_ratio'] * 100.0:.2f}%</td>"
            f"</tr>"
        )

    crops_sections: list[str] = []
    for cand in report["candidates"]:
        lbl = cand["label"]
        c_list = all_crops.get(lbl, [])
        if not c_list:
            continue
        cards = []
        for c in c_list:
            cards.append(
                f"<div class='crop-card'>"
                f"<div class='crop-title'>{html.escape(c['title'])}</div>"
                f"<img src='{c['data_uri']}' alt='{html.escape(c['title'])}' />"
                f"</div>"
            )
        crops_sections.append(
            f"<section class='cand-section'>"
            f"<h2>Visual Diff Crops — {html.escape(lbl)}</h2>"
            f"<div class='crop-grid'>{''.join(cards)}</div>"
            f"</section>"
        )

    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8" />
<title>Order of the Sinking Star — Static &amp; Dynamic IQ Report</title>
<style>
  :root {{
    --bg: #0e1117;
    --panel: #161b24;
    --border: #2a3346;
    --text: #e6edf3;
    --muted: #9aa7b8;
    --good: #3fb950;
    --warn: #d29922;
    --bad: #f85149;
    --accent: #58a6ff;
  }}
  body {{
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    background: var(--bg);
    color: var(--text);
    margin: 0;
    padding: 28px 36px;
    line-height: 1.5;
  }}
  h1 {{ margin: 0 0 6px 0; font-size: 24px; color: #fff; }}
  h2 {{ margin: 28px 0 12px 0; font-size: 18px; color: var(--accent); border-bottom: 1px solid var(--border); padding-bottom: 6px; }}
  .meta {{ color: var(--muted); font-size: 13px; margin-bottom: 20px; }}
  .meta code {{ background: var(--panel); padding: 2px 6px; border-radius: 4px; color: var(--text); }}
  table {{
    width: 100%;
    border-collapse: collapse;
    background: var(--panel);
    border: 1px solid var(--border);
    border-radius: 8px;
    overflow: hidden;
    font-size: 13.5px;
  }}
  th, td {{
    padding: 10px 12px;
    border-bottom: 1px solid var(--border);
    text-align: right;
  }}
  th:first-child, td:first-child {{ text-align: left; }}
  th {{ background: #1d2432; color: #c8d4e6; font-weight: 600; }}
  td.good {{ color: var(--good); font-weight: 600; }}
  td.warn {{ color: var(--warn); font-weight: 600; }}
  td.bad {{ color: var(--bad); font-weight: 600; }}
  .legend {{
    margin-top: 14px;
    padding: 12px 16px;
    background: var(--panel);
    border: 1px solid var(--border);
    border-radius: 6px;
    font-size: 12.5px;
    color: var(--muted);
  }}
  .crop-grid {{
    display: flex;
    flex-direction: column;
    gap: 18px;
  }}
  .crop-card {{
    background: var(--panel);
    border: 1px solid var(--border);
    border-radius: 8px;
    padding: 12px;
    width: fit-content;
    max-width: 100%;
  }}
  .crop-title {{ font-size: 13px; color: #c8d4e6; margin-bottom: 8px; font-weight: 600; }}
  .crop-card img {{ max-width: 100%; height: auto; border-radius: 4px; display: block; }}
</style>
</head>
<body>
  <h1>Order of the Sinking Star — Static &amp; Dynamic Image Quality Report</h1>
  <div class="meta">
    Timestamp: <code>{html.escape(report['timestamp_utc'])}</code> &nbsp;|&nbsp;
    Resolution: <code>{html.escape(report['reference_resolution'])}</code> &nbsp;|&nbsp;
    Compute Backend: <code>{html.escape(report['compute_backend'])}</code>
  </div>

  <table>
    <thead>
      <tr>
        <th>Candidate</th>
        <th>Frames</th>
        <th>PSNR</th>
        <th>SSIM</th>
        <th>MS-SSIM</th>
        <th>Edge Sharpness (ESPR)</th>
        <th>HF FFT Retention</th>
        <th>Worst-1% (p99 L1 / p01 SSIM)</th>
        <th>Flicker (TFI Ratio)</th>
        <th>Ghosting (GTS)</th>
        <th>HUD Exact</th>
      </tr>
    </thead>
    <tbody>
      {''.join(rows_html)}
    </tbody>
  </table>

  <div class="legend">
    <strong>Metric Interpretation Guide:</strong>
    <strong>ESPR</strong> ~1.00 = Native edge sharpness (&lt;0.85 blurry, &gt;1.25 oversharpened/ringing) &bull;
    <strong>HF FFT Retention</strong> ~1.00 = Full high-frequency [0.25..0.85 Nyquist] texture detail retained &bull;
    <strong>Worst-1% Patch</strong> p99 Local L1 (lower is better) / p01 Local SSIM (higher is better; catches thin fences &amp; disocclusion halos) &bull;
    <strong>TFI Ratio</strong> &le;1.15 = Temporally stable (&gt;1.30 = sub-pixel shimmer/flicker) &bull;
    <strong>Ghosting (GTS)</strong> &le;0.03 = Clean motion (&gt;0.06 = causal history trail behind moving edges).
  </div>

  {''.join(crops_sections)}
</body>
</html>
"""


# ==============================================================================
# Synthetic Unit Self-Test (`py -3.12 tools/iq/metrics.py --self-test`)
# ==============================================================================
def _build_synthetic_reference_sequence(n_frames: int = 8, h: int = 320, w: int = 480) -> list[np.ndarray]:
    """Generate a deterministic rich scene with fine foliage/grate textures, moving character bar, and static HUD."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    frames: list[np.ndarray] = []

    for t in range(n_frames):
        # Realistic slow sub-pixel camera pan (0.45 px/frame) across textured foliage & thin fences
        sx = xx + t * 0.45
        sy = yy + t * 0.20

        bg_r = 0.22 + 0.12 * np.sin(sx * 0.035) * np.cos(sy * 0.035)
        bg_g = 0.28 + 0.14 * np.cos(sx * 0.045 + 0.6) * np.sin(sy * 0.040)
        bg_b = 0.34 + 0.10 * np.sin((sx + sy) * 0.025)

        # High-frequency checkerboard foliage / stone micro-detail patch + anti-aliased thin fence slats
        foliage_mask = (yy >= 60) & (yy < 240) & (xx >= 50) & (xx < 430)
        checker = (np.sin(sx * 1.15) * np.sin(sy * 1.15)) * 0.16
        phase = np.mod(sx, 24.0)
        fence_cov = np.clip(2.0 - np.abs(phase - 4.0), 0.0, 1.0) * ((yy >= 80) & (yy < 220)).astype(np.float32)

        img = np.stack([bg_r, bg_g, bg_b], axis=-1)
        img[foliage_mask, 0] += checker[foliage_mask] * 0.8
        img[foliage_mask, 1] += checker[foliage_mask] * 1.1
        img[foliage_mask, 2] += checker[foliage_mask] * 0.6

        # Crisp anti-aliased thin fence slats
        slat_col = np.array([0.82, 0.78, 0.68], dtype=np.float32)
        img = img * (1.0 - fence_cov[..., None]) + slat_col * fence_cov[..., None]

        # Fast-moving high-contrast character silhouette (moves 14 px/frame horizontally!)
        cx0 = 70 + t * 18
        cx1 = cx0 + 38
        cy0, cy1 = 95, 225
        char_mask = (xx >= cx0) & (xx < cx1) & (yy >= cy0) & (yy < cy1)
        img[char_mask] = np.array([0.92, 0.24, 0.16], dtype=np.float32)

        # Static 4K-style HUD bar at top & bottom (must stay pixel-exact when upscaling before UI!)
        img[:20, :] = np.array([0.08, 0.10, 0.14], dtype=np.float32)
        img[:20, 30:180:4] = np.array([0.95, 0.88, 0.45], dtype=np.float32)
        img[h - 20 :, :] = np.array([0.08, 0.10, 0.14], dtype=np.float32)

        frames.append(np.clip(img, 0.0, 1.0).astype(np.float32))
    return frames


def run_self_test(out_dir: Path | None = None) -> int:
    print("[iq/metrics self-test] Initializing CUDA accelerator...")
    accel = DualAccelerator(requested_device="cuda")
    assert accel.is_cuda, f"Expected CUDA backend on RTX 5090 D, got {accel.backend_kind}"
    print(f"  -> Active GPU Backend: {accel.device_description}")

    ref_seq = _build_synthetic_reference_sequence(n_frames=8, h=320, w=480)

    # Cross-validate GPU CUDA kernels against PyTorch + Kornia reference to < 5e-4!
    cpu_ref_eng = PyTorchKorniaEngine(torch.device("cpu"))
    noisy_sample = np.clip(ref_seq[2] + 0.02 * np.sin(ref_seq[2] * 31.0), 0.0, 1.0).astype(np.float32)
    gpu_pair = accel.evaluate_pair(ref_seq[2], noisy_sample)
    cpu_pair = cpu_ref_eng.evaluate_pair(ref_seq[2], noisy_sample)

    ssim_diff = abs(float(np.mean(gpu_pair["ssim_map"])) - float(np.mean(cpu_pair["ssim_map"])))
    ms_ssim_diff = abs(float(gpu_pair["ms_ssim"]) - float(cpu_pair["ms_ssim"]))
    sobel_diff = float(np.max(np.abs(gpu_pair["sobel_ref"] - cpu_pair["sobel_ref"])))
    assert ssim_diff < 5e-4, f"CUDA vs Kornia SSIM mismatch: {ssim_diff}"
    assert ms_ssim_diff < 5e-4, f"CUDA vs PyTorch MS-SSIM mismatch: {ms_ssim_diff}"
    assert sobel_diff < 1e-4, f"CUDA vs PyTorch Sobel mismatch: {sobel_diff}"
    print(
        f"  -> CUDA vs PyTorch/Kornia numerical parity verified: "
        f"|dSSIM|={ssim_diff:.2e}, |dMS-SSIM|={ms_ssim_diff:.2e}, max|dSobel|={sobel_diff:.2e}"
    )

    # Build 6 synthetic test sequences preserving exact HUD borders [:20] & [-20:]:
    def _preserve_hud(src: np.ndarray, mod: np.ndarray) -> np.ndarray:
        out = np.clip(mod, 0.0, 1.0).astype(np.float32)
        out[:26, :] = src[:26, :]
        out[-26:, :] = src[-26:, :]
        return out

    # 1. Near-Native Clean Reconstruction
    rng = np.random.default_rng(42)
    seq_clean = [
        _preserve_hud(f, f + rng.normal(0.0, 0.0025, size=f.shape).astype(np.float32))
        for f in ref_seq
    ]

    # 2. Spatially Blurred Upscale (missing mip bias / bilinear blur, zero temporal ghosting)
    seq_blur = [
        _preserve_hud(
            f,
            np.stack([ndimage.gaussian_filter(f[..., c], sigma=1.8) for c in range(3)], axis=-1),
        )
        for f in ref_seq
    ]

    # 3. Oversharpened / Ringing RCAS
    seq_oversharp = []
    for f in ref_seq:
        sm = np.stack([ndimage.gaussian_filter(f[..., c], sigma=1.3) for c in range(3)], axis=-1)
        seq_oversharp.append(_preserve_hud(f, f + 0.95 * (f - sm)))

    # 4. Causal Motion Ghosting / Trailing (history blend without dynamic object MV / reactive mask)
    seq_ghost: list[np.ndarray] = []
    accum = ref_seq[0].copy()
    for t, f in enumerate(ref_seq):
        if t > 0:
            accum = 0.65 * f + 0.35 * accum
        seq_ghost.append(_preserve_hud(f, accum))

    # 5. Temporal Flicker / Shimmer (frame-alternating sub-pixel high-freq oscillation on edges/foliage)
    seq_flicker: list[np.ndarray] = []
    yy, xx = np.mgrid[0 : ref_seq[0].shape[0], 0 : ref_seq[0].shape[1]].astype(np.float32)
    hi_carrier = np.sin(xx * 1.45) * np.cos(yy * 1.45)
    for t, f in enumerate(ref_seq):
        sign = 1.0 if (t % 2 == 0) else -1.0
        shimmer = sign * 0.11 * hi_carrier[..., None]
        seq_flicker.append(_preserve_hud(f, f + shimmer))

    # 6. Localized 1.5% Patch Artifact (98.5% clean, 1.55% severe disocclusion block artifact)
    seq_local_art: list[np.ndarray] = []
    for f in ref_seq:
        corrupted = f.copy()
        corrupted[125:169, 205:259] = np.array([0.98, 0.05, 0.92], dtype=np.float32)
        seq_local_art.append(_preserve_hud(f, corrupted))

    ctx_mgr = (
        tempfile.TemporaryDirectory(prefix="sinking_star_iq_selftest_")
        if out_dir is None
        else None
    )
    try:
        work_dir = Path(ctx_mgr.name) if ctx_mgr is not None else Path(out_dir)
        crops_dir = work_dir / "crops"

        candidates_input = [
            ("1_NearNative_Clean", seq_clean),
            ("2_Blurred_NoMipBias", seq_blur),
            ("3_Oversharpened_Ringing", seq_oversharp),
            ("4_Motion_Ghosted_Trail", seq_ghost),
            ("5_Temporal_Flicker_Shimmer", seq_flicker),
            ("6_Localized_1Pct_Artifact", seq_local_art),
        ]

        summaries: dict[str, dict[str, Any]] = {}
        all_crops: dict[str, list[dict[str, Any]]] = {}
        for lbl, seq in candidates_input:
            summ, crops = evaluate_candidate_sequence(
                accel=accel,
                ref_frames=ref_seq,
                tst_frames=seq,
                label=lbl,
                crops_dir=crops_dir,
            )
            summaries[lbl] = summ
            all_crops[lbl] = crops
            st = summ["static_iq"]
            dy = summ["dynamic_iq"]
            wp = summ["worst_1pct_patch"]
            print(
                f"  [{lbl:<27}] PSNR={st['psnr_db']:5.2f}dB  SSIM={st['ssim']:.4f}  "
                f"MS-SSIM={st['ms_ssim']:.4f}  ESPR={st['edge_sharpness_ratio']:.3f} ({st['sharpness_classification']})  "
                f"HF_FFT={st['hf_fft_retention']:.3f}  p99_L1={wp['p99_local_l1_max']:.4f}  "
                f"TFI_ratio={dy['tfi_ratio']:.3f}  GTS={dy['motion_ghosting_trail_score']:.4f}"
            )

        c_clean = summaries["1_NearNative_Clean"]
        c_blur = summaries["2_Blurred_NoMipBias"]
        c_ring = summaries["3_Oversharpened_Ringing"]
        c_ghost = summaries["4_Motion_Ghosted_Trail"]
        c_flick = summaries["5_Temporal_Flicker_Shimmer"]
        c_local = summaries["6_Localized_1Pct_Artifact"]

        # Verify rigorous metric discrimination assertions:
        # 1) Clean reconstruction
        assert c_clean["static_iq"]["psnr_db"] > 45.0
        assert c_clean["static_iq"]["ssim"] > 0.99
        assert 0.95 <= c_clean["static_iq"]["edge_sharpness_ratio"] <= 1.05
        assert c_clean["dynamic_iq"]["motion_ghosting_trail_score"] < 0.02
        assert 0.90 <= c_clean["dynamic_iq"]["tfi_ratio"] <= 1.12
        assert c_clean["static_iq"]["hud_ui"]["exact_pixel_ratio"] == 1.0

        # 2) Blurred sequence: ESPR < 0.85, HF FFT < 0.70, WITHOUT false-positive ghosting!
        assert c_blur["static_iq"]["edge_sharpness_ratio"] < 0.85
        assert c_blur["static_iq"]["sharpness_classification"] == "blurry"
        assert c_blur["static_iq"]["hf_fft_retention"] < 0.70
        assert c_blur["dynamic_iq"]["motion_ghosting_trail_score"] < 0.03

        # 3) Oversharpened sequence: ESPR > 1.25 and HF FFT > 1.25
        assert c_ring["static_iq"]["edge_sharpness_ratio"] > 1.25
        assert c_ring["static_iq"]["sharpness_classification"] == "oversharpened_ringing"
        assert c_ring["static_iq"]["hf_fft_retention"] > 1.25

        # 4) Ghosted sequence: GTS >> clean/blur/flicker!
        assert c_ghost["dynamic_iq"]["motion_ghosting_trail_score"] > 0.18
        assert (
            c_ghost["dynamic_iq"]["motion_ghosting_trail_score"]
            > 6.0 * max(c_blur["dynamic_iq"]["motion_ghosting_trail_score"], 0.01)
        )

        # 5) Flickery sequence: TFI_ratio > 1.5 and temporal_oscillation_ratio > 2.0, while GTS stays low!
        assert c_flick["dynamic_iq"]["tfi_ratio"] > 1.50
        assert c_flick["dynamic_iq"]["temporal_oscillation_ratio"] > 2.0
        assert c_flick["dynamic_iq"]["motion_ghosting_trail_score"] < 0.03

        # 6) Localized 1% artifact: Global PSNR still decent (> 23 dB), but p99_local_l1 & p01_local_ssim catch it starkly!
        assert c_local["worst_1pct_patch"]["p99_local_l1_max"] > 0.30
        assert c_local["worst_1pct_patch"]["p01_local_ssim_min"] < 0.15

        # Verify JSON, PNG crops & offline HTML report output
        report_obj = {
            "timestamp_utc": datetime.now(timezone.utc).isoformat(),
            "compute_backend": accel.device_description,
            "reference_path": "synthetic_480x320x8_native_ref",
            "reference_resolution": "480x320",
            "candidates": list(summaries.values()),
        }
        json_out = work_dir / "iq_report.json"
        html_out = work_dir / "iq_report.html"
        json_out.write_text(json.dumps(report_obj, indent=2, ensure_ascii=False), encoding="utf-8")
        html_out.write_text(generate_html_report(report_obj, all_crops), encoding="utf-8")

        assert json_out.is_file() and json_out.stat().st_size > 500
        assert html_out.is_file() and "data:image/png;base64," in html_out.read_text(encoding="utf-8")
        png_crops = list(crops_dir.glob("*.png"))
        assert len(png_crops) >= 12

        print(
            f"[iq/metrics self-test] PASS — All Static & Dynamic IQ metrics executed on CUDA "
            f"({accel.device_description}), generated {len(png_crops)} zoomed diff PNGs + self-contained HTML report."
        )
        return 0
    finally:
        if ctx_mgr is not None:
            ctx_mgr.cleanup()


# ==============================================================================
# CLI Entry Point
# ==============================================================================
def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="metrics.py",
        description="CUDA-accelerated Static & Dynamic Image Quality evaluator for Order of the Sinking Star.",
    )
    parser.add_argument("--ref", type=Path, help="Native reference PNG file or frame sequence directory")
    parser.add_argument("--test", type=Path, help="Single candidate test PNG file or frame sequence directory")
    parser.add_argument("--label", default="Candidate", help="Display label for --test")
    parser.add_argument(
        "--candidate",
        action="append",
        default=[],
        metavar="LABEL=PATH",
        help="Evaluate multiple candidates against --ref (repeatable, e.g. --candidate DLSS_K=runs/dlss_k)",
    )
    parser.add_argument("--hud-mask", type=Path, default=None, help="Optional binary PNG mask for HUD/UI exactness check")
    parser.add_argument("--out-dir", type=Path, default=None, help="Output report folder (default: runs/iq_<timestamp>)")
    parser.add_argument("--device", default="auto", choices=["auto", "cuda", "cpu"], help="Execution device (default: auto -> CUDA)")
    parser.add_argument("--self-test", action="store_true", help="Run synthetic CUDA unit self-test verifying all static & dynamic metrics")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test(out_dir=args.out_dir)

    if not args.ref:
        parser.print_help()
        return 1

    candidates_spec: list[tuple[str, Path]] = []
    if args.test:
        candidates_spec.append((args.label, args.test))
    for item in args.candidate:
        if "=" not in item:
            parser.error(f"Expected LABEL=PATH in --candidate, got '{item}'")
        lbl, p_str = item.split("=", 1)
        candidates_spec.append((lbl.strip(), Path(p_str.strip())))

    if not candidates_spec:
        parser.error("Specify at least one candidate via --test <path> or --candidate LABEL=PATH")

    accel = DualAccelerator(requested_device=args.device)
    ref_paths = resolve_frame_sequence(args.ref)
    ref_frames = [load_rgb_float(p)[0] for p in ref_paths]
    ref_h, ref_w, _ = ref_frames[0].shape

    hud_mask_arr: np.ndarray | None = None
    if args.hud_mask:
        with Image.open(args.hud_mask) as hm:
            hm_g = hm.convert("L")
            if (hm_g.height, hm_g.width) != (ref_h, ref_w):
                hm_g = hm_g.resize((ref_w, ref_h), Image.Resampling.NEAREST)
            hud_mask_arr = np.asarray(hm_g) > 127

    ts_slug = datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = Path(args.out_dir) if args.out_dir else (REPO_ROOT / "runs" / f"iq_{ts_slug}")
    out_dir.mkdir(parents=True, exist_ok=True)
    crops_dir = out_dir / "crops"

    print(f"Evaluating {len(candidates_spec)} candidate(s) against {len(ref_frames)} reference frame(s) ({ref_w}x{ref_h}) on {accel.device_description}...")

    summaries: list[dict[str, Any]] = []
    all_crops: dict[str, list[dict[str, Any]]] = {}

    for lbl, c_path in candidates_spec:
        t_paths = resolve_frame_sequence(c_path)
        if len(t_paths) != len(ref_paths):
            raise ValueError(
                f"Candidate '{lbl}' has {len(t_paths)} frame(s) at '{c_path}', "
                f"but reference has {len(ref_paths)} frame(s) at '{args.ref}'"
            )
        t_loaded = [load_rgb_float(p, target_hw=(ref_h, ref_w)) for p in t_paths]
        t_frames = [x[0] for x in t_loaded]
        resized_any = any(x[1] for x in t_loaded)

        summ, crops = evaluate_candidate_sequence(
            accel=accel,
            ref_frames=ref_frames,
            tst_frames=t_frames,
            label=lbl,
            crops_dir=crops_dir,
            hud_mask=hud_mask_arr,
            resized_any=resized_any,
        )
        summaries.append(summ)
        all_crops[lbl] = crops

    report_obj = {
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "compute_backend": accel.device_description,
        "reference_path": str(Path(args.ref).resolve()),
        "reference_resolution": f"{ref_w}x{ref_h}",
        "reference_frame_count": len(ref_frames),
        "candidates": summaries,
    }

    json_path = out_dir / "iq_report.json"
    html_path = out_dir / "iq_report.html"
    json_path.write_text(json.dumps(report_obj, indent=2, ensure_ascii=False), encoding="utf-8")
    html_path.write_text(generate_html_report(report_obj, all_crops), encoding="utf-8")

    print(f"IQ Evaluation complete:\n  - JSON:  {json_path}\n  - HTML:  {html_path}\n  - Crops: {crops_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
