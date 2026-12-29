import json
import sys
from pathlib import Path


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("runs/upscaler_live_v1")
    res_path = base / "results.json"
    if res_path.exists():
        d = json.loads(res_path.read_text(encoding="utf-8"))
        print(f"{'Mode':30s} | {'RT':10s} | {'GPU ms':>7s} | {'Scene':>7s} | {'Upscl':>7s} | {'MV':>5s} | {'VRAM MB':>8s} | Version")
        print("-" * 114)
        for k, v in d.items():
            st, pr = v["status"], v["profile"]
            rt = f"{st['render_w']}x{st['render_h']}"
            gpu = pr["gpu_total_ms"]
            up = pr["passes"].get("upscaler", 0.0)
            mv = pr["passes"].get("mv_reactive", 0.0)
            sc = gpu - up - mv
            vram = pr["frame_stats"]["vram_usage_mb"]
            ver = st["upscaler"].get("active_version", "")
            print(f"{k:30s} | {rt:10s} | {gpu:7.3f} | {sc:7.3f} | {up:7.3f} | {mv:5.3f} | {vram:8.1f} | {ver}")

    for iq_sub in ["iq_static/iq_report.json", "iq_dynamic/iq_report.json", "iq_report.json"]:
        iq_path = base / iq_sub
        if iq_path.exists():
            print(f"\n=== IQ REPORT ({iq_sub}) ===")
            iq = json.loads(iq_path.read_text(encoding="utf-8"))
            cands = iq.get("candidates", [])
            if isinstance(cands, dict):
                cands = [{"label": k, **v} for k, v in cands.items()]
            for c in cands:
                lbl = c.get("label", c.get("name", "?"))
                s = c.get("static", c)
                dyn = c.get("dynamic", {})
                parts = [f"{lbl:16s}"]
                for k, fmt in [
                    ("psnr_db", "PSNR={:.2f}dB"),
                    ("ssim", "SSIM={:.4f}"),
                    ("ms_ssim", "MS-SSIM={:.4f}"),
                    ("espr", "ESPR={:.3f}"),
                    ("edge_sharpness_ratio", "ESPR={:.3f}"),
                    ("hf_fft_ratio", "FFT={:.3f}"),
                    ("hf_fft_detail_retention", "FFT={:.3f}"),
                    ("p99_local_l1", "p99L1={:.4f}"),
                    ("p01_local_ssim", "p01SSIM={:.4f}"),
                ]:
                    if k in s and s[k] is not None:
                        parts.append(fmt.format(s[k]))
                for k, fmt in [
                    ("tfi_ratio", "TFI_ratio={:.3f}"),
                    ("gts", "GTS={:.4f}"),
                    ("ghosting_trail_score", "GTS={:.4f}"),
                    ("p99_local_l1", "p99L1={:.4f}"),
                ]:
                    if k in dyn and dyn[k] is not None:
                        parts.append(fmt.format(dyn[k]))
                print(" | ".join(parts))


if __name__ == "__main__":
    main()
