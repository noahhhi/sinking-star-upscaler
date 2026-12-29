import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from quick_profile import GAME_DIR, print_profile, send_cmd


def sample_nvidia_smi(samples: int = 5, interval: float = 0.4):
    clocks, powers, utils = [], [], []
    for _ in range(samples):
        try:
            out = subprocess.check_output(
                [
                    "nvidia-smi",
                    "--query-gpu=clocks.gr,power.draw,utilization.gpu",
                    "--format=csv,noheader,nounits",
                ],
                text=True,
                timeout=3,
            ).strip()
            parts = [float(x.strip()) for x in out.splitlines()[0].split(",")]
            clocks.append(parts[0])
            powers.append(parts[1])
            utils.append(parts[2])
        except Exception:
            pass
        time.sleep(interval)
    if not clocks:
        return {"gpu_clock_mhz": 0.0, "power_w": 0.0, "gpu_util_pct": 0.0}
    return {
        "gpu_clock_mhz": round(sum(clocks) / len(clocks), 1),
        "power_w": round(sum(powers) / len(powers), 2),
        "gpu_util_pct": round(sum(utils) / len(utils), 1),
    }


def run_sweep_capture(cam, out_dir: Path, tag: str, total_frames: int = 12, amplitude: float = 0.12, warmup_frames: int = 12):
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
    while time.time() - t0 < 45.0:
        r = send_cmd({"cmd": "sweep_status"})["data"]
        if not r["sweep_active"]:
            return r["captured_files"]
        time.sleep(0.25)
    send_cmd({"cmd": "camera_sweep", "active": False})
    return send_cmd({"cmd": "sweep_status"})["data"]["captured_files"]


def main():
    root = Path(__file__).resolve().parents[2]
    shutil.copy2(root / "build" / "dxgi.dll", GAME_DIR / "dxgi.dll")
    ini_dest = GAME_DIR / "sinking_star_upscaler.ini"
    shutil.copy2(root / "configs" / "presets" / "balanced_dlss45_m.ini", ini_dest)

    out_root = root / "runs" / "gameplay_stress_v1"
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
    print(f"Launched sinking_star.exe PID={proc.pid} with balanced_dlss45_m.ini")
    results = {"ini_autoload": {}, "overworld_telemetry": {}, "puzzle_level": {}, "moving_char": {}}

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

        # ========================================================
        # PART A: Verify INI Autoload (ZERO manual IPC config!)
        # ========================================================
        st_ini = send_cmd({"cmd": "status"})["data"]
        print("\n=== PART A: INI Autoload Verification ===")
        print(
            f"  Upscaler: mode={st_ini['upscaler']['mode']}, preset={st_ini['upscaler']['dlss_preset']}, "
            f"rt={st_ini['render_w']}x{st_ini['render_h']} -> {st_ini['display_w']}x{st_ini['display_h']}, "
            f"gfxMode={st_ini['graphics_settings']['mode']}, msaa={st_ini['graphics_settings']['msaa']}, "
            f"fxaa={st_ini['graphics_settings']['enable_fxaa']}, ver={st_ini['upscaler']['active_version']}"
        )
        results["ini_autoload"] = {
            "mode": st_ini["upscaler"]["mode"],
            "dlss_preset": st_ini["upscaler"]["dlss_preset"],
            "render_w": st_ini["render_w"],
            "render_h": st_ini["render_h"],
            "gfx_mode": st_ini["graphics_settings"]["mode"],
            "msaa": st_ini["graphics_settings"]["msaa"],
            "fxaa": st_ini["graphics_settings"]["enable_fxaa"],
            "passed": (
                st_ini["upscaler"]["mode"] == "dlss"
                and st_ini["upscaler"]["dlss_preset"] == "M"
                and st_ini["render_w"] == 2560
                and st_ini["render_h"] == 1440
                and st_ini["graphics_settings"]["mode"] == 3
                and not st_ini["graphics_settings"]["msaa"]
                and not st_ini["graphics_settings"]["enable_fxaa"]
            ),
        }
        print(f"  INI Autoload PASSED: {results['ini_autoload']['passed']}")

        # ========================================================
        # PART B: Moving-Character Anti-Ghosting Capture (Overworld)
        # ========================================================
        print("\n=== PART B: Moving-Character Anti-Ghosting Verification ===")
        cam_ow = st_ini["camera"]
        send_cmd({"cmd": "set_camera", "enabled": True, "pos": cam_ow["pos"], "quat": cam_ow["quat"], "fov": cam_ow["fov"]})

        char_modes = [
            ("01_dlss45_m_q",    {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "M", "sharpness": 0.0}, None, 0.8),
            ("02_fsr4_q",        {"mode": "fsr4",  "render_w": 2560, "render_h": 1440, "sharpness": 0.0}, None, 5.0),
            ("03_fsr31_q_s045",  {"mode": "fsr31", "render_w": 2560, "render_h": 1440, "sharpness": 0.45}, None, 1.0),
            ("04_native_4k",     {"mode": "off",   "render_w": 0,    "render_h": 0}, {"clear_overrides": True, "mode": 4, "msaa": True, "enable_fxaa": True}, 1.2),
        ]
        for cname, ucfg, gcfg, settle in char_modes:
            if gcfg:
                send_cmd({"cmd": "set_graphics", **gcfg})
            send_cmd({"cmd": "set_upscaler", **ucfg, "jitter": True, "mip_bias": "auto"})
            time.sleep(settle)
            if cname == "02_fsr4_q":
                f0 = send_cmd({"cmd": "ping"})["data"]["frame"]
                w0 = time.time()
                while time.time() - w0 < 30.0:
                    if send_cmd({"cmd": "ping"})["data"]["frame"] - f0 >= 20:
                        break
                    time.sleep(0.5)
            # Walk right with 'D' (VK=0x44) while capturing 4 frames with debug maps, then walk back left with 'A' (0x41)!
            mdir = out_root / "moving_char" / cname
            mdir.mkdir(parents=True, exist_ok=True)
            send_cmd({"cmd": "send_key", "vk": 0x44, "down": True})
            time.sleep(0.08)
            cap = send_cmd({
                "cmd": "capture_frame",
                "out_dir": str(mdir),
                "tag": "walk",
                "count": 4,
                "include_debug": (ucfg["mode"] != "off"),
            })
            send_cmd({"cmd": "send_key", "vk": 0x44, "down": False})
            # Walk back left so character returns roughly to starting tile
            send_cmd({"cmd": "send_key", "vk": 0x41, "down": True})
            time.sleep(0.35)
            send_cmd({"cmd": "send_key", "vk": 0x41, "down": False})
            time.sleep(0.3)
            results["moving_char"][cname] = cap["data"]["files"]
            print(f"  Moving char {cname}: captured {len(cap['data']['files'])} frames")

        # ========================================================
        # PART C: Cloud-Free Water/Mirror Puzzle Level + Clock/Power Telemetry + Cloud-Free IQ Sweep
        # ========================================================
        print("\n=== PART C: Cloud-Free Water/Mirror Level (load_level) ===")
        send_cmd({"cmd": "set_camera", "enabled": False})
        loaded_lvl = ""
        for cand_lvl in ["3d_intro_mirrors", "a_wiz_out_of_water", "3d_intro_heroes"]:
            send_cmd({"cmd": "load_level", "level": cand_lvl})
            time.sleep(2.5)
            st_lvl = send_cmd({"cmd": "status"})["data"]
            print(f"  Tried load_level('{cand_lvl}') -> active level_name='{st_lvl['level_name']}', cam={st_lvl['camera']}")
            if st_lvl["level_name"] and st_lvl["level_name"] != st_ini["level_name"]:
                loaded_lvl = st_lvl["level_name"]
                break

        st_lvl = send_cmd({"cmd": "status"})["data"]
        cam_lvl = st_lvl["camera"]
        results["puzzle_level"]["level_name"] = st_lvl["level_name"]
        results["puzzle_level"]["camera"] = cam_lvl
        results["puzzle_level"]["configs"] = {}
        send_cmd({"cmd": "set_camera", "enabled": True, "pos": cam_lvl["pos"], "quat": cam_lvl["quat"], "fov": cam_lvl["fov"]})

        lvl_configs = [
            ("01_native_4k_stock",     {"mode": "off",   "render_w": 0,    "render_h": 0}, {"clear_overrides": True, "mode": 4, "msaa": True, "enable_fxaa": True}, 1.5),
            ("02_qual_dlss45_m_q",     {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "M", "sharpness": 0.0}, {"clear_overrides": True, "mode": 4, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 1.5),
            ("03_bal_dlss45_m_q",      {"mode": "dlss",  "render_w": 2560, "render_h": 1440, "dlss_preset": "M", "sharpness": 0.0}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 1.5),
            ("04_bal_dlss45_m_b",      {"mode": "dlss",  "render_w": 2228, "render_h": 1254, "dlss_preset": "M", "sharpness": 0.0}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2228, "render_h": 1254}, 1.2),
            ("05_bal_fsr4_q",          {"mode": "fsr4",  "render_w": 2560, "render_h": 1440, "sharpness": 0.0},  {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 2.0),
            ("06_bal_fsr31_q_s045",    {"mode": "fsr31", "render_w": 2560, "render_h": 1440, "sharpness": 0.45}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 2560, "render_h": 1440}, 1.5),
        ]

        for name, ucfg, gcfg, settle in lvl_configs:
            send_cmd({"cmd": "set_graphics", **gcfg})
            send_cmd({"cmd": "set_upscaler", **ucfg, "jitter": (ucfg["mode"] != "off"), "mip_bias": "auto"})
            time.sleep(settle)
            send_cmd({"cmd": "reset_stats"})
            smi = sample_nvidia_smi(samples=6, interval=0.35)
            pr = send_cmd({"cmd": "get_profile"})["data"]
            clk = smi["gpu_clock_mhz"]
            norm_ms = round(pr["gpu_total_ms"] * (clk / 2850.0), 3) if clk > 0 else 0.0
            results["puzzle_level"]["configs"][name] = {"profile": pr, "nvidia_smi": smi, "gpu_ms_at_2850mhz": norm_ms}
            print_profile(f"{name} [clk={clk:.0f}MHz, {smi['power_w']:.1f}W, @2850MHz={norm_ms:.2f}ms]", {"data": pr})
            files = run_sweep_capture(cam_lvl, out_root / "puzzle_sweeps" / name, "frame", total_frames=12, amplitude=0.10)
            print(f"  Puzzle sweep {name}: {len(files)} frames")

        (out_root / "gameplay_stress_results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
        print(f"\nSaved gameplay & stress results to {out_root}")
        return 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
        if ini_dest.exists():
            ini_dest.unlink()


if __name__ == "__main__":
    sys.exit(main())
