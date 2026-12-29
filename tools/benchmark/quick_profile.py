import json
import os
import subprocess
import sys
import time
from pathlib import Path

import win32file
import win32pipe
import pywintypes

PIPE_NAME = r"\\.\pipe\SinkingStarModIPC"
GAME_DIR = Path(r"D:\SteamLibrary\steamapps\common\Order of the Sinking Star")


def send_cmd(obj):
    last_err = None
    for _ in range(50):
        try:
            h = win32file.CreateFile(
                PIPE_NAME,
                win32file.GENERIC_READ | win32file.GENERIC_WRITE,
                0,
                None,
                win32file.OPEN_EXISTING,
                0,
                None,
            )
            try:
                win32file.WriteFile(h, (json.dumps(obj) + "\n").encode("utf-8"))
                buf = b""
                while b"\n" not in buf:
                    _, data = win32file.ReadFile(h, 65536)
                    buf += data
                return json.loads(buf.split(b"\n", 1)[0].decode("utf-8"))
            finally:
                win32file.CloseHandle(h)
        except pywintypes.error as e:
            last_err = e
            if e.winerror == 231:  # ERROR_PIPE_BUSY
                try:
                    win32pipe.WaitNamedPipe(PIPE_NAME, 1000)
                except Exception:
                    time.sleep(0.05)
                continue
            raise
    raise last_err


def print_profile(title, pr, st=None):
    d = pr["data"]
    fs = d["frame_stats"]
    print(f"\n=== {title} ===")
    if st:
        sd = st["data"]
        print(
            f"Level: {sd['level_name']} | in_gameplay={sd['in_gameplay']} | "
            f"RT={sd['render_w']}x{sd['render_h']} -> Disp={sd['display_w']}x{sd['display_h']}"
        )
        print(f"Camera: {sd['camera']}")
    print(
        f"FPS: {fs['fps']:.2f} | avg: {fs['avg_ms']:.2f} ms | p95: {fs['p95_ms']:.2f} ms | "
        f"1%Low: {fs['one_pct_low_fps']:.2f} FPS | GPU: {d['gpu_total_ms']:.3f} ms | "
        f"VRAM: {fs['vram_usage_mb']:.1f} MB | draws={d['draw_calls']} dispatches={d['dispatches']} (n={d['gpu_frames_sampled']})"
    )
    for k, v in sorted(d["passes"].items(), key=lambda kv: -kv[1]):
        if v > 0.002:
            pct = (100.0 * v / d["gpu_total_ms"]) if d["gpu_total_ms"] > 0 else 0.0
            print(f"  {k:20s}: {v:7.3f} ms ({pct:5.1f}%)")


def main():
    root = Path(__file__).resolve().parents[2]
    runs_dir = root / "runs" / "baseline_profile"
    runs_dir.mkdir(parents=True, exist_ok=True)
    log_path = runs_dir / "mod_baseline.log"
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
        while time.time() - t0 < 45.0:
            if proc.poll() is not None:
                print(f"Game exited prematurely with code {proc.returncode}")
                break
            try:
                r = send_cmd({"cmd": "ping"})
                if r.get("ok") and r["data"]["frame"] >= 60:
                    print(f"Game ready at t={time.time()-t0:.1f}s frame={r['data']['frame']}")
                    ready = True
                    break
            except Exception:
                pass
            time.sleep(0.5)

        if not ready:
            return 1

        # 1. Title / initial scene
        time.sleep(2.0)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(4.0)
        st0 = send_cmd({"cmd": "status"})
        pr0 = send_cmd({"cmd": "get_profile"})
        print_profile("1. Initial Scene (4K Quality Stock)", pr0, st0)
        results["initial_4k_stock"] = {"status": st0["data"], "profile": pr0["data"]}
        cap0 = send_cmd({"cmd": "capture_frame", "out_dir": str(runs_dir), "tag": "01_initial_4k_stock", "count": 1})
        print("Capture 1:", cap0)

        # Press Enter to enter gameplay (Continue)
        send_cmd({"cmd": "send_key", "vk": 0x0D, "hold_ms": 120})
        time.sleep(2.5)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(4.0)
        st1 = send_cmd({"cmd": "status"})
        pr1 = send_cmd({"cmd": "get_profile"})
        print_profile("2. Gameplay Overworld (4K Quality Stock)", pr1, st1)
        results["gameplay_4k_stock"] = {"status": st1["data"], "profile": pr1["data"]}
        cap1 = send_cmd({"cmd": "capture_frame", "out_dir": str(runs_dir), "tag": "02_gameplay_4k_stock", "count": 1})
        print("Capture 2:", cap1)

        # Lock camera on current gameplay view for apples-to-apples A/B comparisons!
        cam = st1["data"].get("camera")
        if cam and cam.get("fov", 0) > 0:
            send_cmd({
                "cmd": "set_camera",
                "enabled": True,
                "pos": cam["pos"],
                "quat": cam["quat"],
                "fov": cam["fov"],
            })
            print("Locked camera for apples-to-apples A/B sweep")

        # 3. A/B: MSAA Off + FXAA Off at 4K
        sw1 = send_cmd({"cmd": "set_graphics", "msaa": False, "enable_fxaa": False})
        print("Switch 1:", sw1.get("ok"))
        time.sleep(1.0)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(3.5)
        pr2 = send_cmd({"cmd": "get_profile"})
        print_profile("3. 4K Quality + MSAA Off + FXAA Off", pr2)
        results["4k_no_msaa_no_fxaa"] = pr2["data"]

        # 4. A/B: + Reflections 1920x1080 x2
        sw2 = send_cmd({"cmd": "set_graphics", "reflection_width": 1920, "reflection_height": 1080, "reflection_count": 2})
        print("Switch 2:", sw2.get("ok"))
        time.sleep(1.0)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(3.5)
        pr3 = send_cmd({"cmd": "get_profile"})
        print_profile("4. + Reflections 1920x1080 x2", pr3)
        results["4k_no_msaa_refl_1080x2"] = pr3["data"]

        # 5. A/B: + Volumetric Fog 160x90x64 + Shadow 2048 + EVSM 1024 + FFT 512 + Ocean 2
        sw3 = send_cmd({
            "cmd": "set_graphics",
            "volumetric_fog_size": [160, 90, 64],
            "shadow_size": 2048,
            "evsm_size": 1024,
            "shore_and_fft_size": 512,
            "ocean_count": 2,
        })
        print("Switch 3:", sw3.get("ok"))
        time.sleep(1.0)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(3.5)
        pr4 = send_cmd({"cmd": "get_profile"})
        print_profile("5. + Optimized Fog/Shadow/EVSM/Ocean", pr4)
        results["4k_optimized_all"] = pr4["data"]

        # 6. A/B: Custom Internal Render Res 2560x1440 (DLSS Quality input res)
        sw4 = send_cmd({"cmd": "set_graphics", "render_w": 2560, "render_h": 1440})
        print("Switch 4 (2560x1440):", sw4.get("ok"))
        time.sleep(1.0)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(3.5)
        pr5 = send_cmd({"cmd": "get_profile"})
        print_profile("6. Internal 2560x1440 (Quality DLSS/FSR Input) + Optimized", pr5)
        results["1440p_optimized"] = pr5["data"]

        # 7. A/B: Custom Internal Render Res 1920x1080 (DLSS Performance input res)
        sw5 = send_cmd({"cmd": "set_graphics", "render_w": 1920, "render_h": 1080})
        print("Switch 5 (1920x1080):", sw5.get("ok"))
        time.sleep(1.0)
        send_cmd({"cmd": "reset_stats"})
        time.sleep(3.5)
        pr6 = send_cmd({"cmd": "get_profile"})
        print_profile("7. Internal 1920x1080 (Perf DLSS/FSR Input) + Optimized", pr6)
        results["1080p_optimized"] = pr6["data"]

        out_json = runs_dir / "baseline_profile.json"
        out_json.write_text(json.dumps(results, indent=2), encoding="utf-8")
        print(f"\nSaved full baseline profile to {out_json}")
        return 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
        if log_path.exists():
            print("\n=== Mod Log Tail ===")
            lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
            for ln in lines[-25:]:
                print(ln)


if __name__ == "__main__":
    sys.exit(main())
