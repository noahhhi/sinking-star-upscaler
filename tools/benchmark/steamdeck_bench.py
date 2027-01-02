#!/usr/bin/env python3
"""Quick live probe + full benchmark runner for Steam Deck OLED (SteamOS / Proton / VKD3D-Proton)."""
import argparse
from contextlib import contextmanager
import json
import os
import shutil
import signal
import tempfile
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
    try:
        proc = subprocess.Popen(
            [PROTON_BIN, "run", str(GAME_DIR / "sinking_star.exe"), "-no_vsync", "-fullscreen", "-graphics", "Quality"],
            cwd=str(GAME_DIR),
            env=env,
            stdout=f_out,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
    except BaseException:
        f_out.close()
        raise
    return proc, f_out


def kill_game(proc):
    # Kill only the process group created by launch_proton, not other games
    # matching the same executable name.
    if proc is None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        pass
    # A Proton child may survive after the leader exits.
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    proc.wait(timeout=5)
    time.sleep(1.5)


@contextmanager
def benchmark_lock(recovery_root):
    """Serialize cooperating benchmark starts through restoration.

    The lock file is persistent; closing the handle (including process
    termination) releases its OS lock. Never unlink the lock file while
    another process might have it open. Recovery snapshots are separate.
    """
    recovery_root.mkdir(parents=True, exist_ok=True)
    with (recovery_root / "benchmark.lock").open("a+b") as handle:
        try:
            if os.name == "nt":
                # Windows is used by the offline fixture suite.
                import msvcrt
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            raise RuntimeError("Benchmark lock unavailable; another benchmark may be running.") from exc
        yield


@contextmanager
def preserve_files(paths, recovery_root):
    """Snapshot exactly this run's files before touching any of them.

    Keep an on-disk recovery directory if restoration fails or the process
    is killed; a later run must never reuse an earlier settings backup.
    """
    paths = [Path(p) for p in paths]
    for path in paths:
        if path.is_symlink() or (path.exists() and not path.is_file()):
            raise RuntimeError(f"Not a regular file: {path}")
    recovery_root.mkdir(parents=True, exist_ok=True)
    recovery = Path(tempfile.mkdtemp(prefix="recovery-", dir=recovery_root))
    records = []
    try:
        for i, path in enumerate(paths):
            backup = recovery / str(i) if path.exists() else None
            if backup is not None:
                shutil.copy2(path, backup)
            records.append((path, backup))
        (recovery / "files.json").write_text(json.dumps([
            {"path": str(path), "backup": backup.name if backup else None}
            for path, backup in records], indent=2), encoding="utf-8")
    except BaseException:
        shutil.rmtree(recovery)
        raise
    print(f"Benchmark recovery snapshot: {recovery}", flush=True)
    try:
        yield
    finally:
        failures = []
        for path, backup in records:
            try:
                if path.is_symlink() or (path.exists() and not path.is_file()):
                    raise RuntimeError(f"Unexpected non-regular target: {path}")
                if backup:
                    path.parent.mkdir(parents=True, exist_ok=True)
                    # Atomic same-directory replacement, also on other filesystems.
                    fd, temp = tempfile.mkstemp(prefix=".sinking-star-bench-", dir=path.parent)
                    os.close(fd)
                    try:
                        shutil.copy2(backup, temp)
                        os.replace(temp, path)
                    finally:
                        Path(temp).unlink(missing_ok=True)
                else:
                    path.unlink(missing_ok=True)
            except Exception as exc:
                failures.append(f"{path}: {exc}")
        if failures:
            raise RuntimeError(f"Rollback incomplete; preserve {recovery}: " + "; ".join(failures))
        shutil.rmtree(recovery)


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


def main(argv=None):
    global GAME_DIR, COMPAT_DATA, SAVE_SETTINGS
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", nargs="?", choices=("bench", "probe"), default="bench")
    parser.add_argument("--game-dir", type=Path, default=GAME_DIR)
    parser.add_argument("--compat-data", type=Path, default=Path(COMPAT_DATA))
    args = parser.parse_args(argv)
    GAME_DIR = args.game_dir.resolve()
    COMPAT_DATA = str(args.compat_data.resolve())
    SAVE_SETTINGS = Path(COMPAT_DATA) / "pfx/drive_c/users/steamuser/Saved Games/Order of the Sinking Star/settings.menu_state"
    if not (GAME_DIR / "sinking_star.exe").is_file():
        raise RuntimeError(f"Invalid game directory: {GAME_DIR}")
    if not Path(COMPAT_DATA).is_dir():
        raise RuntimeError(f"Invalid Proton compatdata directory: {COMPAT_DATA}")
    recovery_root = PROJ_DIR / "runs" / "steamdeck_backup"
    with benchmark_lock(recovery_root):
        # Refuse an already running game instead of killing it. The user must
        # also avoid starting the game, Steam verification or an installer while
        # this temporary overlay is active.
        game_check = subprocess.run(["pgrep", "-f", r"(^|[/\\])sinking_star\.exe([[:space:]]|$)"],
                                    capture_output=True)
        if game_check.returncode == 0:
            raise RuntimeError("Close the running game before benchmarking.")
        if game_check.returncode != 1:
            raise RuntimeError("Could not check for a running game; refusing to benchmark.")
        out_root = PROJ_DIR / "runs" / "steamdeck_v1"
        out_root.mkdir(parents=True, exist_ok=True)
        # Existing snapshots imply an interrupted run. Do not mask it with a
        # new run; the files.json records the exact paths and absent files.
        if recovery_root.exists() and any(recovery_root.glob("recovery-*")):
            raise RuntimeError(f"Unfinished benchmark recovery in {recovery_root}; restore it first.")
        with preserve_files([
            GAME_DIR / "dxgi.dll",
            GAME_DIR / "amd_fidelityfx_upscaler_dx12.dll",
            GAME_DIR / "sinking_star_upscaler.ini",
            SAVE_SETTINGS,
        ], recovery_root):
            return run_benchmark(args.mode, out_root)


def run_benchmark(mode, out_root):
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

    (out_root / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    print(f"\nSaved complete Steam Deck results to {out_root / 'results.json'}", flush=True)
    return 0


def interrupt_on_term(signum, frame):
    raise KeyboardInterrupt("Benchmark terminated")


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, interrupt_on_term)
    sys.exit(main())
