import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from quick_profile import GAME_DIR, print_profile, send_cmd


def run_sweep_capture(cam, out_dir: Path, tag: str, total_frames: int = 24, amplitude: float = 0.14, warmup_frames: int = 16):
    out_dir.mkdir(parents=True, exist_ok=True)
    send_cmd({
        "cmd": "camera_sweep",
        "active": True,
        "center_pos": cam["pos"],
        "base_quat": cam["quat"],
        "fov": cam["fov"],
        "mode": "pan_yaw",
        "amplitude": amplitude,
        "total_frames": total_frames,
        "warmup_frames": warmup_frames,
        "capture_dir": str(out_dir),
        "capture_tag": tag,
        "capture_every": 1,
    })
    t0 = time.time()
    while time.time() - t0 < 60.0:
        r = send_cmd({"cmd": "sweep_status"})["data"]
        if not r["sweep_active"]:
            return r["captured_files"]
        time.sleep(0.25)
    send_cmd({"cmd": "camera_sweep", "active": False})
    return send_cmd({"cmd": "sweep_status"})["data"]["captured_files"]


def main():
    root = Path(__file__).resolve().parents[2]
    shutil.copy2(root / "build" / "dxgi.dll", GAME_DIR / "dxgi.dll")

    out_root = root / "runs" / "dynamic_calibration_v2"
    out_root.mkdir(parents=True, exist_ok=True)
    log_path = out_root / "mod.log"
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
    perf_results = {}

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
            return 1

        st0 = send_cmd({"cmd": "status"})["data"]
        cam = st0["camera"]
        print("Base camera:", cam)
        send_cmd({"cmd": "set_camera", "enabled": True, "pos": cam["pos"], "quat": cam["quat"], "fov": cam["fov"]})

        # ========================================================
        # 1. Static Jitter Sign Calibration (4 sign pairs x 10 frames on DLSS Quality K)
        # ========================================================
        print("\n--- PHASE A: Static Jitter Sign Calibration ---")
        send_cmd({"cmd": "set_upscaler", "mode": "dlss", "render_w": 2560, "render_h": 1440, "dlss_preset": "K", "jitter": True, "mip_bias": "auto"})
        time.sleep(1.5)
        for sx, sy, lbl in [(-1.0, -1.0, "neg_neg"), (1.0, 1.0, "pos_pos"), (-1.0, 1.0, "neg_pos"), (1.0, -1.0, "pos_neg")]:
            send_cmd({"cmd": "set_upscaler", "eval_jitter_sign_x": sx, "eval_jitter_sign_y": sy, "reset": True})
            time.sleep(0.8)
            jdir = out_root / "jitter_cal" / lbl
            jdir.mkdir(parents=True, exist_ok=True)
            cap = send_cmd({"cmd": "capture_frame", "out_dir": str(jdir), "tag": "f", "count": 10})
            print(f"  Jitter ({sx:+.0f},{sy:+.0f}) [{lbl}]: captured {len(cap['data']['files'])} frames")

        # Restore Native 4K Stock for Reference Sweep
        send_cmd({"cmd": "set_upscaler", "mode": "off", "render_w": 0, "render_h": 0})
        send_cmd({"cmd": "set_graphics", "clear_overrides": True, "mode": 4, "msaa": True, "enable_fxaa": True})
        time.sleep(1.5)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(3.0)
        perf_results["01_native_4k_stock"] = send_cmd({"cmd": "get_profile"})["data"]
        print_profile("01. Native 4K Quality Stock", {"data": perf_results["01_native_4k_stock"]})

        # ========================================================
        # 2. Deterministic 20-Frame Dynamic Camera Sweep (pan_yaw)
        # ========================================================
        print("\n--- PHASE B: 20-Frame Deterministic Dynamic Camera Sweep ---")
        ref_files = run_sweep_capture(cam, out_root / "sweeps" / "01_native_4k_stock", "frame", total_frames=20, amplitude=0.12)
        print(f"  Native 4K ref sweep: {len(ref_files)} frames")

        # Test MV sign (+1,+1) vs (-1,-1) on DLSS Quality K during identical sweep!
        sweep_configs = [
            ("02_dlss_q_k_mv_pos",   {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "K", "mv_sign_x": 1.0,  "mv_sign_y": 1.0,  "eval_jitter_sign_x": 1.0, "eval_jitter_sign_y": 1.0}, None, 1.5),
            ("03_dlss_q_k_mv_neg",   {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "K", "mv_sign_x": -1.0, "mv_sign_y": -1.0, "eval_jitter_sign_x": 1.0, "eval_jitter_sign_y": 1.0}, None, 1.0),
            ("04_dlss_q_j",          {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "J", "mv_sign_x": 1.0,  "mv_sign_y": 1.0}, None, 1.2),
            ("05_dlss_q_m",          {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "M", "mv_sign_x": 1.0,  "mv_sign_y": 1.0}, None, 1.2),
            ("06_dlss_q_l",          {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "L", "mv_sign_x": 1.0,  "mv_sign_y": 1.0}, None, 1.2),
            ("07_dlss_q_e",          {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "E", "mv_sign_x": 1.0,  "mv_sign_y": 1.0}, None, 1.2),
            ("08_dlss_dlaa_k",       {"mode": "dlss",  "render_w": 3840, "render_h": 2160, "dlss_preset": "K", "mv_sign_x": 1.0,  "mv_sign_y": 1.0}, None, 1.5),
            ("09_dlss_b_k",          {"mode": "dlss",  "render_w": 2228, "render_h": 1254, "dlss_preset": "K", "mv_sign_x": 1.0,  "mv_sign_y": 1.0}, None, 1.2),
            ("10_dlss_p_k",          {"mode": "dlss",  "render_w": 1920, "render_h": 1080, "dlss_preset": "K", "mv_sign_x": 1.0,  "mv_sign_y": 1.0}, None, 1.2),
            ("11_fsr31_q",           {"mode": "fsr31", "render_w": 2560, "render_h": 1440, "mv_sign_x": 1.0,  "mv_sign_y": 1.0, "sharpness": 0.2},  None, 1.5),
            ("12_fsr31_b",           {"mode": "fsr31", "render_w": 2228, "render_h": 1254, "mv_sign_x": 1.0,  "mv_sign_y": 1.0, "sharpness": 0.25}, None, 1.2),
            ("13_fsr31_p",           {"mode": "fsr31", "render_w": 1920, "render_h": 1080, "mv_sign_x": 1.0,  "mv_sign_y": 1.0, "sharpness": 0.3},  None, 1.2),
            ("14_fsr4_q",            {"mode": "fsr4",  "render_w": 2560, "render_h": 1440, "mv_sign_x": 1.0,  "mv_sign_y": 1.0, "sharpness": 0.0},  None, 6.0),
            ("15_fsr4_b",            {"mode": "fsr4",  "render_w": 2228, "render_h": 1254, "mv_sign_x": 1.0,  "mv_sign_y": 1.0, "sharpness": 0.0},  None, 3.0),
            # Clean engine Balanced preset (mode=3) + MSAA Off + FXAA Off + Upscalers
            ("16_balanced_dlss_q_k", {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "K", "mv_sign_x": 1.0, "mv_sign_y": 1.0}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 1.5),
            ("17_balanced_dlss_q_e", {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "E", "mv_sign_x": 1.0, "mv_sign_y": 1.0}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 1.2),
            ("18_balanced_fsr31_q",  {"mode": "fsr31", "render_w": 2560, "render_h": 1440, "mv_sign_x": 1.0,  "mv_sign_y": 1.0, "sharpness": 0.2},  {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 1.5),
            ("19_balanced_fsr4_q",   {"mode": "fsr4",  "render_w": 2560, "render_h": 1440, "mv_sign_x": 1.0,  "mv_sign_y": 1.0, "sharpness": 0.0},  {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 2.0),
        ]

        for name, ucfg, gcfg, settle_s in sweep_configs:
            if gcfg:
                send_cmd({"cmd": "set_graphics", **gcfg})
            send_cmd({"cmd": "set_upscaler", **ucfg, "jitter": True, "mip_bias": "auto"})
            time.sleep(settle_s)
            # For FSR 4 first-time compile, wait until frame counter advances cleanly
            if name in ("14_fsr4_q", "15_fsr4_b", "19_balanced_fsr4_q"):
                f_start = send_cmd({"cmd": "ping"})["data"]["frame"]
                w0 = time.time()
                while time.time() - w0 < 35.0:
                    f_now = send_cmd({"cmd": "ping"})["data"]["frame"]
                    if f_now - f_start >= 30:
                        break
                    time.sleep(0.5)
            send_cmd({"cmd": "reset_stats"})
            time.sleep(2.5)
            pr = send_cmd({"cmd": "get_profile"})["data"]
            st_before = send_cmd({"cmd": "status"})["data"]
            perf_results[name] = pr
            print_profile(name, {"data": pr})
            files = run_sweep_capture(cam, out_root / "sweeps" / name, "frame", total_frames=20, amplitude=0.12)
            st_after = send_cmd({"cmd": "status"})["data"]
            dr = st_after["upscaler"].get("reset_count", -1) - st_before["upscaler"].get("reset_count", -1)
            print(f"  Sweep {name}: {len(files)} frames | delta_resets={dr} (total={st_after['upscaler'].get('reset_count', -1)})")

        # ========================================================
        # 3. Capture mid-motion debug MV + Reactive PNG (verify prevDepth + pre-water reactive!)
        # ========================================================
        send_cmd({"cmd": "set_upscaler", "mode": "dlss", "render_w": 2560, "render_h": 1440, "dlss_preset": "K", "mv_sign_x": 1.0, "mv_sign_y": 1.0})
        send_cmd({
            "cmd": "camera_sweep", "active": True,
            "center_pos": cam["pos"], "base_quat": cam["quat"], "fov": cam["fov"],
            "mode": "pan_yaw", "amplitude": 0.15, "total_frames": 200, "warmup_frames": 4,
            "capture_dir": "",
        })
        time.sleep(0.3)
        dbg_dir = out_root / "debug_motion"
        dbg_dir.mkdir(parents=True, exist_ok=True)
        dbg_cap = send_cmd({"cmd": "capture_frame", "out_dir": str(dbg_dir), "tag": "mid_pan", "count": 1, "include_debug": True})
        send_cmd({"cmd": "camera_sweep", "active": False})
        print("Mid-pan debug capture:", dbg_cap)

        (out_root / "perf_results.json").write_text(json.dumps(perf_results, indent=2), encoding="utf-8")
        print(f"\nSaved dynamic calibration & sweep results to {out_root}")
        return 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
