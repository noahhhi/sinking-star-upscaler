import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from quick_profile import GAME_DIR, print_profile, send_cmd


def measure_mode(name, out_dir, tag, capture_debug=False, settle_s=1.5, measure_s=3.5):
    time.sleep(settle_s)
    send_cmd({"cmd": "reset_stats"})
    time.sleep(measure_s)
    st = send_cmd({"cmd": "status"})
    pr = send_cmd({"cmd": "get_profile"})
    print_profile(name, pr, st)
    cap = send_cmd({
        "cmd": "capture_frame",
        "out_dir": str(out_dir),
        "tag": tag,
        "count": 1,
        "include_debug": capture_debug,
    })
    print(f"  Captured: {cap}")
    return {"status": st["data"], "profile": pr["data"], "capture": cap}


def main():
    root = Path(__file__).resolve().parents[2]
    shutil.copy2(root / "build" / "dxgi.dll", GAME_DIR / "dxgi.dll")

    out_dir = root / "runs" / "upscaler_live_v1"
    out_dir.mkdir(parents=True, exist_ok=True)
    log_path = out_dir / "mod.log"
    if log_path.exists():
        log_path.unlink()

    env = os.environ.copy()
    env["SINKING_STAR_MOD_LOG"] = str(log_path)
    env["SteamAppId"] = "499170"
    env["SteamGameId"] = "499170"

    proc = subprocess.Popen(
        [str(GAME_DIR / "sinking_star.exe"), "-no_vsync", "-fullscreen", "-graphics", "Quality"],
        cwd=str(GAME_DIR),
        env=env,
    )
    print(f"Launched sinking_star.exe PID={proc.pid}")
    results = {}

    try:
        t0 = time.time()
        ready = False
        while time.time() - t0 < 40.0:
            if proc.poll() is not None:
                print(f"Game exited early code={proc.returncode}")
                return 1
            try:
                r = send_cmd({"cmd": "ping"})
                if r.get("ok") and r["data"]["frame"] >= 90:
                    print(f"Ready at t={time.time()-t0:.1f}s frame={r['data']['frame']}")
                    ready = True
                    break
            except Exception:
                pass
            time.sleep(0.5)

        if not ready:
            print("Timed out waiting for game ready")
            return 1

        # Lock deterministic camera on current Overworld scene
        st_init = send_cmd({"cmd": "status"})["data"]
        print("Upscaler capabilities:", st_init["upscaler"])
        cam = st_init["camera"]
        send_cmd({
            "cmd": "set_camera",
            "enabled": True,
            "pos": cam["pos"],
            "quat": cam["quat"],
            "fov": cam["fov"],
        })

        # 1. Native 4K Quality Stock (4x MSAA + FXAA)
        results["01_native_4k_stock"] = measure_mode(
            "1. Stock Native 4K Quality (4x MSAA + FXAA)", out_dir, "01_native_4k_stock")

        # 2. DLAA (3840x2160 1x + DLSS 4.5 Preset K)
        send_cmd({"cmd": "set_upscaler", "mode": "dlss", "render_w": 3840, "render_h": 2160, "dlss_preset": "K", "jitter": True, "mip_bias": "auto"})
        results["02_dlaa_preset_k"] = measure_mode(
            "2. DLAA (3840x2160 1x + DLSS 4.5 Preset K)", out_dir, "02_dlaa_preset_k")

        # 3. DLSS 4.5 Quality (2560x1440 -> 4K, Preset K) + debug MV/Reactive
        send_cmd({"cmd": "set_upscaler", "mode": "dlss", "render_w": 2560, "render_h": 1440, "dlss_preset": "K", "jitter": True, "mip_bias": "auto"})
        results["03_dlss_quality_k"] = measure_mode(
            "3. DLSS 4.5 Quality (2560x1440 -> 4K, Preset K)", out_dir, "03_dlss_quality_k", capture_debug=True)

        # 4. DLSS 4.5 Balanced (2228x1254 -> 4K, Preset K)
        send_cmd({"cmd": "set_upscaler", "mode": "dlss", "render_w": 2228, "render_h": 1254, "dlss_preset": "K", "jitter": True, "mip_bias": "auto"})
        results["04_dlss_balanced_k"] = measure_mode(
            "4. DLSS 4.5 Balanced (2228x1254 -> 4K, Preset K)", out_dir, "04_dlss_balanced_k")

        # 5. DLSS 4.5 Quality Preset M (2nd-Gen Transformer, 2560x1440 -> 4K)
        send_cmd({"cmd": "set_upscaler", "mode": "dlss", "render_w": 2560, "render_h": 1440, "dlss_preset": "M", "jitter": True, "mip_bias": "auto"})
        results["05_dlss_quality_m"] = measure_mode(
            "5. DLSS 4.5 Quality (2560x1440 -> 4K, Preset M 2nd-Gen)", out_dir, "05_dlss_quality_m")

        # 6. FSR 3.1.5 Quality (2560x1440 -> 4K)
        send_cmd({"cmd": "set_upscaler", "mode": "fsr31", "render_w": 2560, "render_h": 1440, "jitter": True, "mip_bias": "auto"})
        results["06_fsr31_quality"] = measure_mode(
            "6. FSR 3.1.5 Quality (2560x1440 -> 4K)", out_dir, "06_fsr31_quality")

        # 7. FSR 4.1.2-exact INT8 Quality (2560x1440 -> 4K)
        send_cmd({"cmd": "set_upscaler", "mode": "fsr4", "render_w": 2560, "render_h": 1440, "jitter": True, "mip_bias": "auto"})
        results["07_fsr4_quality"] = measure_mode(
            "7. FSR 4.1.2 INT8 Quality (2560x1440 -> 4K)", out_dir, "07_fsr4_quality")

        # 8. DLSS 4.5 Quality + Optimized Settings (Fog 160x90x64, Refl 1280x720x2, Shadow 2048, EVSM 1024, FFT 512, Ocean 2)
        send_cmd({
            "cmd": "set_graphics",
            "msaa": False,
            "enable_fxaa": False,
            "reflection_width": 1280,
            "reflection_height": 720,
            "reflection_count": 2,
            "volumetric_fog_size": [160, 90, 64],
            "shadow_size": 2048,
            "evsm_size": 1024,
            "shore_and_fft_size": 512,
            "ocean_count": 2,
            "render_w": 2560,
            "render_h": 1440,
        })
        send_cmd({"cmd": "set_upscaler", "mode": "dlss", "render_w": 2560, "render_h": 1440, "dlss_preset": "K", "jitter": True, "mip_bias": "auto"})
        results["08_dlss_quality_k_optimized"] = measure_mode(
            "8. DLSS 4.5 Quality + Optimized Settings (2560x1440 -> 4K)", out_dir, "08_dlss_quality_k_opt")

        (out_dir / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
        print(f"\nSaved all 8 live upscaler results to {out_dir / 'results.json'}")
        return 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
        if log_path.exists():
            print("\n=== Mod Log ===")
            print(log_path.read_text(encoding="utf-8", errors="replace"))


if __name__ == "__main__":
    sys.exit(main())
