#!/usr/bin/env python3
"""Quick live probe + full benchmark runner for Steam Deck OLED (SteamOS / Proton / VKD3D-Proton)."""
import json
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

GAME_DIR = Path("/home/deck/.local/share/Steam/steamapps/common/Order of the Sinking Star")
PROJ_DIR = Path("/home/deck/.t3/projects/sinking-star-upscaler")
PROTON_BIN = "/home/deck/.local/share/Steam/steamapps/common/Proton 11.0/proton"
COMPAT_DATA = "/home/deck/.local/share/Steam/steamapps/compatdata/499170"
STEAM_CLIENT = "/home/deck/.local/share/Steam"
SAVE_SETTINGS = Path(COMPAT_DATA) / "pfx/drive_c/users/steamuser/Saved Games/Order of the Sinking Star/settings.menu_state"


def to_wine_path(p: Path) -> str:
    return "Z:" + str(p.resolve()).replace("/", "\\")


def tcp_cmd(payload: dict, timeout: float = 15.0) -> dict:
    with socket.create_connection(("127.0.0.1", 38917), timeout=timeout) as s:
        s.settimeout(timeout)
        s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            ch = s.recv(65536)
            if not ch:
                break
            buf += ch
    return json.loads(buf.decode("utf-8").splitlines()[0])


def sample_hwmon(samples: int = 6, interval: float = 0.35) -> dict:
    pw_path = Path("/sys/class/hwmon/hwmon7/power1_average")
    clk_path = Path("/sys/class/hwmon/hwmon7/freq1_input")
    tmp_path = Path("/sys/class/hwmon/hwmon7/temp1_input")
    pws, clks, tmps = [], [], []
    for _ in range(samples):
        try:
            if pw_path.exists():
                pws.append(int(pw_path.read_text().strip()) / 1_000_000.0)
            if clk_path.exists():
                clks.append(int(clk_path.read_text().strip()) / 1_000_000.0)
            if tmp_path.exists():
                tmps.append(int(tmp_path.read_text().strip()) / 1000.0)
        except Exception:
            pass
        time.sleep(interval)
    return {
        "apu_power_w": round(sum(pws) / len(pws), 2) if pws else 0.0,
        "gpu_clock_mhz": round(sum(clks) / len(clks), 1) if clks else 0.0,
        "gpu_temp_c": round(sum(tmps) / len(tmps), 1) if tmps else 0.0,
    }


def launch_proton(log_path: Path, proton_log_path: Path, extra_env: dict | None = None):
    env = os.environ.copy()
    env["STEAM_COMPAT_DATA_PATH"] = COMPAT_DATA
    env["STEAM_COMPAT_CLIENT_INSTALL_PATH"] = STEAM_CLIENT
    env["SteamAppId"] = "499170"
    env["SteamGameId"] = "499170"
    env["WINEDLLOVERRIDES"] = "dxgi=n,b"
    env["DISPLAY"] = ":0"
    env["SINKING_STAR_MOD_LOG"] = to_wine_path(log_path)
    if extra_env:
        env.update(extra_env)
    f_out = open(proton_log_path, "w", encoding="utf-8", errors="ignore")
    proc = subprocess.Popen(
        [PROTON_BIN, "run", str(GAME_DIR / "sinking_star.exe"), "-no_vsync", "-fullscreen", "-graphics", "Quality"],
        cwd=str(GAME_DIR),
        env=env,
        stdout=f_out,
        stderr=subprocess.STDOUT,
    )
    return proc, f_out


def kill_game(proc):
    subprocess.run(["pkill", "-f", "sinking_star.exe"], stderr=subprocess.DEVNULL)
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
    time.sleep(1.5)


def wait_frames(min_delta: int = 30, timeout: float = 65.0) -> dict | None:
    t0 = time.time()
    start_f = None
    last_f = -1
    while time.time() - t0 < timeout:
        try:
            r = tcp_cmd({"cmd": "ping"}, timeout=4.0)
            if r.get("ok"):
                f = r["data"]["frame"]
                if start_f is None:
                    start_f = f
                if f != last_f and (f - start_f) % 10 == 0:
                    print(f"  [t={time.time()-t0:4.1f}s] frame={f} (+{f-start_f})", flush=True)
                    last_f = f
                if f - start_f >= min_delta:
                    return r["data"]
        except Exception:
            pass
        time.sleep(0.8)
    return None


def run_sweep(cam, out_dir: Path, tag: str = "frame", total_frames: int = 12, amplitude: float = 0.12):
    out_dir.mkdir(parents=True, exist_ok=True)
    tcp_cmd({
        "cmd": "camera_sweep",
        "active": True,
        "center_pos": cam["pos"],
        "base_quat": cam["quat"],
        "fov": cam["fov"],
        "mode": "pan_yaw",
        "amplitude": amplitude,
        "total_frames": total_frames,
        "warmup_frames": 10,
        "capture_dir": to_wine_path(out_dir),
        "capture_tag": tag,
        "capture_every": 1,
    })
    t0 = time.time()
    while time.time() - t0 < 60.0:
        r = tcp_cmd({"cmd": "sweep_status"})["data"]
        if not r["sweep_active"]:
            return r["captured_files"]
        time.sleep(0.3)
    tcp_cmd({"cmd": "camera_sweep", "active": False})
    return tcp_cmd({"cmd": "sweep_status"})["data"]["captured_files"]


def print_row(name: str, pr: dict, hw: dict):
    fs = pr["frame_stats"]
    p = pr["passes"]
    gpu = pr["gpu_total_ms"]
    up = p.get("upscaler", 0.0)
    mv = p.get("mv_reactive", 0.0)
    sc = gpu - up - mv
    print(
        f"  {name:26s} | FPS={fs['fps']:5.1f} (1%L={fs['one_pct_low_fps']:5.1f}) | "
        f"GPU={gpu:6.2f}ms (scene={sc:5.2f}, up={up:5.2f}, mv={mv:4.2f}) | "
        f"VRAM={fs['vram_usage_mb']:6.0f}MB | APU={hw['apu_power_w']:4.1f}W @{hw['gpu_clock_mhz']:4.0f}MHz {hw['gpu_temp_c']:4.1f}C",
        flush=True,
    )


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else "bench"
    out_root = PROJ_DIR / "runs" / "steamdeck_v1"
    out_root.mkdir(parents=True, exist_ok=True)
    backup_dir = PROJ_DIR / "runs" / "steamdeck_backup"
    backup_dir.mkdir(parents=True, exist_ok=True)
    bak_file = backup_dir / "settings.menu_state.orig"
    if SAVE_SETTINGS.exists() and not bak_file.exists():
        shutil.copy2(SAVE_SETTINGS, bak_file)

    shutil.copy2(PROJ_DIR / "build/dxgi.dll", GAME_DIR / "dxgi.dll")
    ini_dest = GAME_DIR / "sinking_star_upscaler.ini"

    if mode == "probe":
        # Test 4.1.2l-exact with full wait for RADV pipeline compilation
        shutil.copy2(PROJ_DIR / "build/fsr412_lite/exact/amd_fidelityfx_upscaler_dx12.dll", GAME_DIR / "amd_fidelityfx_upscaler_dx12.dll")
        shutil.copy2(PROJ_DIR / "configs/presets/steamdeck_fsr4_lite.ini", ini_dest)
        logp = out_root / "probe_mod.log"
        plog = out_root / "probe_proton.log"
        if logp.exists(): logp.unlink()
        proc, f_out = launch_proton(logp, plog, {"SINKING_STAR_FORCE_DYNAMIC_RESOLVE": "1"})
        try:
            print("Waiting up to 90s for Proton + FSR 4.1.2l-exact compile & frame advance...", flush=True)
            res = wait_frames(min_delta=60, timeout=90.0)
            print("WAIT_FRAMES:", res, flush=True)
            if res:
                st = tcp_cmd({"cmd": "status"})["data"]
                pr = tcp_cmd({"cmd": "get_profile"})["data"]
                hw = sample_hwmon(4, 0.3)
                print("STATUS:", json.dumps(st["upscaler"]), f"rt={st['render_w']}x{st['render_h']} disp={st['display_w']}x{st['display_h']} gfxMode={st['graphics_settings']['mode']}", flush=True)
                print_row("probe_fsr4_lite_exact_q", pr, hw)
        finally:
            kill_game(proc)
            f_out.close()
        if logp.exists():
            print("=== PROBE MOD.LOG TAIL ===")
            print("\n".join(logp.read_text(errors="ignore").splitlines()[-30:]))
        return 0

    # FULL BENCHMARK: Pass 1 (4.1.2l-exact + FSR 3.1.5 + Native) & Pass 2 (4.1.2l-lossy)
    results = {"device": "Steam Deck OLED (1280x800 @ 90Hz, RADV VANGOGH)", "configs": {}}
    if ini_dest.exists():
        ini_dest.unlink()  # Pure IPC control during benchmark

    # PASS 1: Native + FSR 4.1.2l-exact + FSR 3.1.5
    shutil.copy2(PROJ_DIR / "build/fsr412_lite/exact/amd_fidelityfx_upscaler_dx12.dll", GAME_DIR / "amd_fidelityfx_upscaler_dx12.dll")
    log1 = out_root / "bench_exact_mod.log"
    plog1 = out_root / "bench_exact_proton.log"
    if log1.exists(): log1.unlink()
    proc, f_out = launch_proton(log1, plog1, {"SINKING_STAR_FORCE_DYNAMIC_RESOLVE": "1"})
    cam = None
    try:
        print("=== PASS 1: Native + FSR 4.1.2l-exact + FSR 3.1.5 ===", flush=True)
        if not wait_frames(min_delta=60, timeout=70.0):
            raise RuntimeError("Game did not reach ready state in Pass 1")
        st0 = tcp_cmd({"cmd": "status"})["data"]
        cam = st0["camera"]
        print(f"Ready! level={st0['level_name']} disp={st0['display_w']}x{st0['display_h']} cam={cam}", flush=True)
        tcp_cmd({"cmd": "set_camera", "enabled": True, "pos": cam["pos"], "quat": cam["quat"], "fov": cam["fov"]})

        pass1_cfgs = [
            ("01_native_800p_quality",  {"mode": "off",   "render_w": 0,   "render_h": 0},   {"clear_overrides": True, "mode": 4, "msaa": True,  "enable_fxaa": True},  True),
            ("02_native_800p_balanced", {"mode": "off",   "render_w": 0,   "render_h": 0},   {"clear_overrides": True, "mode": 3, "msaa": True,  "enable_fxaa": True},  False),
            ("03_bal_fsr4l_exact_q",    {"mode": "fsr4",  "render_w": 854, "render_h": 534, "sharpness": 0.10}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 854, "render_h": 534}, True),
            ("04_bal_fsr4l_exact_b",    {"mode": "fsr4",  "render_w": 742, "render_h": 464, "sharpness": 0.10}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 742, "render_h": 464}, True),
            ("05_bal_fsr4l_exact_p",    {"mode": "fsr4",  "render_w": 640, "render_h": 400, "sharpness": 0.10}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 640, "render_h": 400}, False),
            ("06_perf_fsr4l_exact_q",   {"mode": "fsr4",  "render_w": 854, "render_h": 534, "sharpness": 0.10}, {"clear_overrides": True, "mode": 2, "msaa": False, "enable_fxaa": False, "render_w": 854, "render_h": 534}, False),
            ("07_bal_fsr31_q",          {"mode": "fsr31", "render_w": 854, "render_h": 534, "sharpness": 0.30}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 854, "render_h": 534}, True),
            ("08_bal_fsr31_b",          {"mode": "fsr31", "render_w": 742, "render_h": 464, "sharpness": 0.30}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 742, "render_h": 464}, False),
            ("09_perf_fsr31_q",         {"mode": "fsr31", "render_w": 854, "render_h": 534, "sharpness": 0.30}, {"clear_overrides": True, "mode": 2, "msaa": False, "enable_fxaa": False, "render_w": 854, "render_h": 534}, False),
        ]

        for name, ucfg, gcfg, do_sweep in pass1_cfgs:
            tcp_cmd({"cmd": "set_graphics", **gcfg})
            tcp_cmd({"cmd": "set_upscaler", **ucfg, "jitter": (ucfg["mode"] != "off"), "mip_bias": "auto"})
            # Wait for shader compilation & stabilization
            wait_frames(min_delta=35, timeout=90.0)
            tcp_cmd({"cmd": "reset_stats"})
            hw = sample_hwmon(samples=8, interval=0.35)
            st = tcp_cmd({"cmd": "status"})["data"]
            pr = tcp_cmd({"cmd": "get_profile"})["data"]
            print_row(name, pr, hw)
            entry = {"status": st, "profile": pr, "hwmon": hw}
            if do_sweep:
                r0 = st["upscaler"].get("reset_count", 0)
                files = run_sweep(cam, out_root / "sweeps" / name, "frame", total_frames=12, amplitude=0.12)
                st_a = tcp_cmd({"cmd": "status"})["data"]
                dr = st_a["upscaler"].get("reset_count", 0) - r0
                entry["sweep_frames"] = len(files)
                entry["delta_resets"] = dr
                print(f"    -> sweep {name}: {len(files)} frames, delta_resets={dr}", flush=True)
            results["configs"][name] = entry

        # Mid-pan debug MV+Reactive capture + moving character capture on FSR 4.1.2l-exact Q
        tcp_cmd({"cmd": "set_graphics", "clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 854, "render_h": 534})
        tcp_cmd({"cmd": "set_upscaler", "mode": "fsr4", "render_w": 854, "render_h": 534, "sharpness": 0.10, "jitter": True, "mip_bias": "auto"})
        wait_frames(min_delta=20, timeout=30.0)
        dbg_dir = out_root / "debug_motion"
        dbg_dir.mkdir(parents=True, exist_ok=True)
        tcp_cmd({"cmd": "camera_sweep", "active": True, "center_pos": cam["pos"], "base_quat": cam["quat"], "fov": cam["fov"], "mode": "pan_yaw", "amplitude": 0.15, "total_frames": 200, "warmup_frames": 4, "capture_dir": ""})
        time.sleep(0.4)
        tcp_cmd({"cmd": "capture_frame", "out_dir": to_wine_path(dbg_dir), "tag": "mid_pan", "count": 1, "include_debug": True})
        tcp_cmd({"cmd": "camera_sweep", "active": False})
    finally:
        kill_game(proc)
        f_out.close()

    # PASS 2: FSR 4.1.2l-lossy
    shutil.copy2(PROJ_DIR / "build/fsr412_lite/lossy/amd_fidelityfx_upscaler_dx12.dll", GAME_DIR / "amd_fidelityfx_upscaler_dx12.dll")
    log2 = out_root / "bench_lossy_mod.log"
    plog2 = out_root / "bench_lossy_proton.log"
    if log2.exists(): log2.unlink()
    proc2, f_out2 = launch_proton(log2, plog2, {})
    try:
        print("\n=== PASS 2: FSR 4.1.2l-lossy ===", flush=True)
        if not wait_frames(min_delta=60, timeout=70.0):
            raise RuntimeError("Game did not reach ready state in Pass 2")
        if cam is None:
            cam = tcp_cmd({"cmd": "status"})["data"]["camera"]
        tcp_cmd({"cmd": "set_camera", "enabled": True, "pos": cam["pos"], "quat": cam["quat"], "fov": cam["fov"]})

        pass2_cfgs = [
            ("10_bal_fsr4l_lossy_q", {"mode": "fsr4", "render_w": 854, "render_h": 534, "sharpness": 0.10}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 854, "render_h": 534}, True),
            ("11_bal_fsr4l_lossy_b", {"mode": "fsr4", "render_w": 742, "render_h": 464, "sharpness": 0.10}, {"clear_overrides": True, "mode": 3, "msaa": False, "enable_fxaa": False, "render_w": 742, "render_h": 464}, True),
        ]
        for name, ucfg, gcfg, do_sweep in pass2_cfgs:
            tcp_cmd({"cmd": "set_graphics", **gcfg})
            tcp_cmd({"cmd": "set_upscaler", **ucfg, "jitter": True, "mip_bias": "auto"})
            wait_frames(min_delta=35, timeout=90.0)
            tcp_cmd({"cmd": "reset_stats"})
            hw = sample_hwmon(samples=8, interval=0.35)
            st = tcp_cmd({"cmd": "status"})["data"]
            pr = tcp_cmd({"cmd": "get_profile"})["data"]
            print_row(name, pr, hw)
            entry = {"status": st, "profile": pr, "hwmon": hw}
            if do_sweep:
                r0 = st["upscaler"].get("reset_count", 0)
                files = run_sweep(cam, out_root / "sweeps" / name, "frame", total_frames=12, amplitude=0.12)
                st_a = tcp_cmd({"cmd": "status"})["data"]
                dr = st_a["upscaler"].get("reset_count", 0) - r0
                entry["sweep_frames"] = len(files)
                entry["delta_resets"] = dr
                print(f"    -> sweep {name}: {len(files)} frames, delta_resets={dr}", flush=True)
            results["configs"][name] = entry
    finally:
        kill_game(proc2)
        f_out2.close()
        if bak_file.exists():
            shutil.copy2(bak_file, SAVE_SETTINGS)

    (out_root / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    print(f"\nSaved complete Steam Deck results to {out_root / 'results.json'}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
