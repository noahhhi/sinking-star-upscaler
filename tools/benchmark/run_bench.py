#!/usr/bin/env python3
"""
run_bench.py — Automated D3D12 In-Process & PresentMon 2.0 Benchmark Harness
for Order of the Sinking Star.

Capabilities:
  - Accepts a scenario JSON (`--scenario`) and/or filtered preset IDs (`--presets`).
  - Connects to a live `SinkingStarIPC` session or auto-launches/restores via `GameRunner` (`--auto-launch`).
  - Applies deterministic scene state (`load_level`, static `set_camera`, or `camera_sweep`).
  - For each preset:
      1. Applies `set_graphics` & `set_upscaler` overrides
      2. Waits `warmup_sec` for render-target resize & temporal history stabilization
      3. Resets in-process profiler stats (`reset_stats`)
      4. Captures simultaneous PresentMon 2.0 CSV telemetry (with automatic non-elevated ETW
         graceful fallback when Administrator / Performance Log Users rights are absent)
      5. Collects in-process `get_profile` (18-bucket D3D12 GPU timestamps, draw/dispatch counts,
         CPU frame percentiles, VRAM usage/budget) and `status`
      6. Optionally captures representative lossless PNG frame(s) per preset
  - Emits structured `benchmark_results.json` + GitHub-Flavored Markdown comparison tables
    (`benchmark_summary.md`) under `runs/<timestamp>/`.
"""

from __future__ import annotations

import argparse
import csv
import ctypes
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.control.game_runner import (  # noqa: E402
    DEFAULT_BACKUP_DIR,
    DEFAULT_BUILD_DLL,
    DEFAULT_GAME_DIR,
    GAME_EXE_NAME,
    GameRunner,
)
from tools.control.ipc_client import (  # noqa: E402
    DEFAULT_PIPE_NAME,
    SinkingStarIPC,
    SinkingStarIPCError,
)


DEFAULT_PRESENTMON_PATH = Path(
    os.environ.get(
        "PRESENTMON_EXE",
        r"C:\Program Files\NVIDIA Corporation\FrameViewSDK\bin\PresentMon_x64.exe",
    )
)
DEFAULT_SCENARIO_JSON = REPO_ROOT / "configs" / "default_benchmark_scenarios.json"

PASS_DISPLAY_ORDER = (
    "shadows",
    "reflections",
    "ocean_fft",
    "volumetric_fog",
    "depth_prepass",
    "hbao",
    "main_opaque",
    "water_translucent",
    "outlines",
    "resolve",
    "bloom",
    "mv_reactive",
    "upscaler",
    "hdr_to_ldr",
    "fxaa",
    "blit",
    "ui",
    "other",
)


def is_process_elevated() -> bool:
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def compute_frame_time_stats(frame_times_ms: list[float], gpu_busy_ms: list[float] | None = None) -> dict[str, Any]:
    """Compute FPS, percentiles, and true 1% / 0.1% Low FPS from raw per-frame durations in ms."""
    arr = np.asarray([x for x in frame_times_ms if x > 0.0 and np.isfinite(x)], dtype=np.float64)
    if arr.size == 0:
        return {"samples": 0}

    avg_ms = float(np.mean(arr))
    fps = 1000.0 / avg_ms if avg_ms > 0.0 else 0.0
    p50 = float(np.percentile(arr, 50.0))
    p95 = float(np.percentile(arr, 95.0))
    p99 = float(np.percentile(arr, 99.0))
    p99_9 = float(np.percentile(arr, 99.9))
    min_ms = float(np.min(arr))
    max_ms = float(np.max(arr))

    # Worst 1% & 0.1% frame-count average (standard 1% Low / 0.1% Low FPS definition)
    sorted_desc = np.sort(arr)[::-1]
    n_1pct = max(1, int(np.ceil(arr.size * 0.01)))
    n_01pct = max(1, int(np.ceil(arr.size * 0.001)))
    worst_1pct_ms = float(np.mean(sorted_desc[:n_1pct]))
    worst_01pct_ms = float(np.mean(sorted_desc[:n_01pct]))

    out: dict[str, Any] = {
        "samples": int(arr.size),
        "fps": round(fps, 2),
        "avg_ms": round(avg_ms, 3),
        "p50_ms": round(p50, 3),
        "p95_ms": round(p95, 3),
        "p99_ms": round(p99, 3),
        "p99_9_ms": round(p99_9, 3),
        "min_ms": round(min_ms, 3),
        "max_ms": round(max_ms, 3),
        "one_pct_low_fps": round(1000.0 / worst_1pct_ms, 2) if worst_1pct_ms > 0 else 0.0,
        "point_one_pct_low_fps": round(1000.0 / worst_01pct_ms, 2) if worst_01pct_ms > 0 else 0.0,
        "p99_fps_equiv": round(1000.0 / p99, 2) if p99 > 0 else 0.0,
    }
    if gpu_busy_ms:
        g_arr = np.asarray([x for x in gpu_busy_ms if x >= 0.0 and np.isfinite(x)], dtype=np.float64)
        if g_arr.size > 0:
            out["gpu_busy_avg_ms"] = round(float(np.mean(g_arr)), 3)
            out["gpu_busy_p99_ms"] = round(float(np.percentile(g_arr, 99.0)), 3)
    return out


def parse_presentmon_csv(csv_path: Path) -> dict[str, Any]:
    """Parse PresentMon 2.0 or 1.x CSV output into summary statistics."""
    if not csv_path.is_file() or csv_path.stat().st_size == 0:
        return {"available": False, "reason": "PresentMon CSV missing or empty"}

    frame_times: list[float] = []
    gpu_busy: list[float] = []
    cpu_busy: list[float] = []
    display_lat: list[float] = []
    present_modes: set[str] = set()

    with csv_path.open("r", encoding="utf-8-sig", newline="") as fp:
        reader = csv.DictReader(fp)
        if not reader.fieldnames:
            return {"available": False, "reason": "PresentMon CSV has no header"}

        fields = set(reader.fieldnames)
        ft_col = (
            "FrameTime"
            if "FrameTime" in fields
            else ("MsBetweenPresents" if "MsBetweenPresents" in fields else None)
        )
        if ft_col is None:
            return {
                "available": False,
                "reason": f"Unrecognized PresentMon CSV columns: {reader.fieldnames[:8]}",
            }

        gpu_col = "GPUBusy" if "GPUBusy" in fields else ("MsGPUBusy" if "MsGPUBusy" in fields else None)
        cpu_col = "CPUBusy" if "CPUBusy" in fields else ("MsCPUBusy" if "MsCPUBusy" in fields else None)
        lat_col = (
            "DisplayLatency"
            if "DisplayLatency" in fields
            else ("MsUntilDisplayed" if "MsUntilDisplayed" in fields else None)
        )
        mode_col = "PresentMode" if "PresentMode" in fields else None

        for row in reader:
            raw_ft = row.get(ft_col)
            if not raw_ft or raw_ft == "NA":
                continue
            try:
                ft_val = float(raw_ft)
            except ValueError:
                continue
            if ft_val <= 0.0:
                continue
            frame_times.append(ft_val)

            if gpu_col and row.get(gpu_col) not in (None, "", "NA"):
                try:
                    gpu_busy.append(float(row[gpu_col]))
                except ValueError:
                    pass
            if cpu_col and row.get(cpu_col) not in (None, "", "NA"):
                try:
                    cpu_busy.append(float(row[cpu_col]))
                except ValueError:
                    pass
            if lat_col and row.get(lat_col) not in (None, "", "NA"):
                try:
                    display_lat.append(float(row[lat_col]))
                except ValueError:
                    pass
            if mode_col and row.get(mode_col):
                present_modes.add(row[mode_col])

    if not frame_times:
        return {"available": False, "reason": "PresentMon CSV contained 0 valid frame rows"}

    stats = compute_frame_time_stats(frame_times, gpu_busy)
    if cpu_busy:
        stats["cpu_busy_avg_ms"] = round(float(np.mean(cpu_busy)), 3)
    if display_lat:
        stats["display_latency_avg_ms"] = round(float(np.mean(display_lat)), 3)
    if present_modes:
        stats["present_modes"] = sorted(present_modes)

    return {
        "available": True,
        "csv_path": str(csv_path),
        "metrics": stats,
    }


class PresentMonCollector:
    """Non-blocking wrapper around `PresentMon_x64.exe` with graceful non-elevated ETW fallback."""

    def __init__(self, exe_path: Path = DEFAULT_PRESENTMON_PATH, enabled: bool = True) -> None:
        self.exe_path = Path(exe_path)
        self.enabled = bool(enabled)
        self._elevated = is_process_elevated()
        self._etw_denied_cached = False

    def capture(
        self,
        csv_path: Path,
        duration_sec: float,
        process_name: str = GAME_EXE_NAME,
        process_id: int | None = None,
    ) -> dict[str, Any]:
        if not self.enabled:
            return {"available": False, "reason": "PresentMon disabled via CLI"}
        if not self.exe_path.is_file():
            return {"available": False, "reason": f"PresentMon binary not found at '{self.exe_path}'"}
        if self._etw_denied_cached:
            return {
                "available": False,
                "elevated": self._elevated,
                "reason": "Skipped after prior ETW permission denial (run elevated or add user to 'Performance Log Users')",
            }

        csv_path.parent.mkdir(parents=True, exist_ok=True)
        timed_int = max(1, int(round(duration_sec)))
        session_name = f"SinkingStarBench_{os.getpid()}"

        cmd = [
            str(self.exe_path),
            "--output_file",
            str(csv_path),
            "--timed",
            str(timed_int),
            "--qpc_time_ms",
            "--exclude_dropped",
            "--no_console_stats",
            "--session_name",
            session_name,
            "--stop_existing_session",
            "--terminate_after_timed",
            "--terminate_on_proc_exit",
        ]
        if process_id is not None:
            cmd.extend(["--process_id", str(int(process_id))])
        else:
            cmd.extend(["--process_name", process_name])

        try:
            proc = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                timeout=timed_int + 12.0,
                check=False,
            )
        except subprocess.TimeoutExpired:
            return {
                "available": False,
                "elevated": self._elevated,
                "reason": f"PresentMon timed out after {timed_int + 12.0:.1f}s",
            }
        except OSError as exc:
            # WinError 740 = ERROR_ELEVATION_REQUIRED
            if getattr(exc, "winerror", None) == 740:
                self._etw_denied_cached = True
            return {
                "available": False,
                "elevated": self._elevated,
                "reason": f"Failed to start PresentMon: {exc}",
            }

        stderr_clean = (proc.stderr or "").strip()
        stdout_clean = (proc.stdout or "").strip()
        combined_msg = f"{stderr_clean} {stdout_clean}".strip()

        if proc.returncode != 0:
            lower_msg = combined_msg.lower()
            if (
                not self._elevated
                or "access" in lower_msg
                or "admin" in lower_msg
                or "privilege" in lower_msg
                or "permission" in lower_msg
                or "session" in lower_msg
            ):
                self._etw_denied_cached = True
                return {
                    "available": False,
                    "elevated": self._elevated,
                    "returncode": proc.returncode,
                    "reason": (
                        "PresentMon ETW session could not start without Administrator / 'Performance Log Users' "
                        f"privileges (rc={proc.returncode}: {combined_msg[:240]})"
                    ),
                }
            return {
                "available": False,
                "elevated": self._elevated,
                "returncode": proc.returncode,
                "reason": f"PresentMon exited with code {proc.returncode}: {combined_msg[:240]}",
            }

        parsed = parse_presentmon_csv(csv_path)
        parsed["elevated"] = self._elevated
        return parsed


def load_scenario_config(
    scenario_path: Path | None,
    preset_filter: list[str] | None = None,
    warmup_override: float | None = None,
    duration_override: float | None = None,
) -> dict[str, Any]:
    path_to_load = Path(scenario_path) if scenario_path else DEFAULT_SCENARIO_JSON
    if not path_to_load.is_file():
        raise FileNotFoundError(f"Scenario configuration file not found: '{path_to_load}'")

    scenario = json.loads(path_to_load.read_text(encoding="utf-8"))
    if warmup_override is not None:
        scenario["warmup_sec"] = float(warmup_override)
    if duration_override is not None:
        scenario["duration_sec"] = float(duration_override)

    all_presets: list[dict[str, Any]] = list(scenario.get("presets", []))
    if preset_filter:
        by_id = {p["id"]: p for p in all_presets}
        selected: list[dict[str, Any]] = []
        for pid in preset_filter:
            if pid not in by_id:
                known = ", ".join(by_id.keys())
                raise KeyError(f"Unknown preset '{pid}'. Available presets in {path_to_load.name}: {known}")
            selected.append(by_id[pid])
        scenario["presets"] = selected

    if not scenario.get("presets"):
        raise ValueError("Scenario contains zero presets to benchmark")
    return scenario


def format_markdown_report(report: dict[str, Any]) -> str:
    lines: list[str] = []
    scen = report["scenario"]
    results: list[dict[str, Any]] = report["results"]
    baseline_id = scen.get("baseline_preset")
    baseline = next((r for r in results if r["id"] == baseline_id), results[0] if results else None)
    base_fps = float(baseline["frame_stats"].get("fps", 0.0)) if baseline else 0.0
    base_vram = float(baseline["frame_stats"].get("vram_usage_mb", 0.0)) if baseline else 0.0

    lines.append(f"# Benchmark Report — `{scen.get('name', 'SinkingStarBench')}`")
    lines.append("")
    lines.append(f"- **Timestamp (UTC)**: `{report['timestamp_utc']}`")
    lines.append(f"- **Level / Scene**: `{report.get('environment', {}).get('level_name', 'unknown')}` "
                 f"(Display `{report.get('environment', {}).get('display_res', 'N/A')}`)")
    lines.append(f"- **Warmup / Sample Window**: `{scen.get('warmup_sec', 4.0):.1f}s` warmup, "
                 f"`{scen.get('duration_sec', 15.0):.1f}s` measurement")
    pm_any = any(r.get("presentmon", {}).get("available", False) for r in results)
    if pm_any:
        lines.append("- **PresentMon 2.0 ETW**: Active (CSV frame times & GPU Busy captured)")
    else:
        pm_reason = (
            results[0].get("presentmon", {}).get("reason", "unavailable")
            if results
            else "unavailable"
        )
        lines.append(f"- **PresentMon 2.0 ETW**: Graceful fallback to in-process D3D12 profiler (`{pm_reason}`)")
    lines.append("")

    # Table 1: Executive Performance & Frame Pacing Table
    lines.append("## 1. Frame Rate, Frame Pacing & VRAM Comparison")
    lines.append("")
    headers = [
        "Preset",
        "Upscaler",
        "Render Res",
        "Avg FPS",
        "Speedup",
        "Avg ms",
        "P50 ms",
        "P95 ms",
        "P99 ms",
        "1% Low FPS",
        "0.1% Low FPS",
        "GPU ms",
        "Draws",
        "VRAM (MB)",
    ]
    if pm_any:
        headers.extend(["PM FPS", "PM 1% Low"])
    lines.append("| " + " | ".join(headers) + " |")
    lines.append("| " + " | ".join(["---"] * 3 + ["---:"] * (len(headers) - 3)) + " |")

    for r in results:
        fs = r["frame_stats"]
        gp = r["gpu_profile"]
        st = r["status"]
        up = st.get("upscaler", {})
        up_mode = up.get("mode", "off").upper()
        if up_mode == "DLSS":
            up_str = f"DLSS ({up.get('dlss_preset', 'K')})"
        else:
            up_str = up_mode
        res_str = f"{st.get('render_w', 0)}x{st.get('render_h', 0)}"
        fps = float(fs.get("fps", 0.0))
        speedup = f"{fps / base_fps:.2f}x" if base_fps > 0 else "1.00x"
        vram = float(fs.get("vram_usage_mb", 0.0))
        vram_delta = vram - base_vram
        vram_str = f"{vram:.0f} ({vram_delta:+.0f})" if baseline and r is not baseline and base_vram > 0 else f"{vram:.0f}"

        row = [
            f"`{r['id']}`",
            up_str,
            res_str,
            f"**{fps:.1f}**",
            speedup,
            f"{fs.get('avg_ms', 0.0):.2f}",
            f"{fs.get('p50_ms', 0.0):.2f}",
            f"{fs.get('p95_ms', 0.0):.2f}",
            f"{fs.get('p99_ms', 0.0):.2f}",
            f"{fs.get('one_pct_low_fps', 0.0):.1f}",
            f"{fs.get('point_one_pct_low_fps', 0.0):.1f}",
            f"{gp.get('gpu_total_ms', 0.0):.2f}",
            f"{gp.get('draw_calls', 0)}",
            vram_str,
        ]
        if pm_any:
            pm = r.get("presentmon", {})
            if pm.get("available"):
                pm_m = pm["metrics"]
                row.extend([f"{pm_m.get('fps', 0.0):.1f}", f"{pm_m.get('one_pct_low_fps', 0.0):.1f}"])
            else:
                row.extend(["N/A", "N/A"])
        lines.append("| " + " | ".join(row) + " |")

    lines.append("")

    # Table 2: Per-Pass GPU Timestamp Breakdown
    lines.append("## 2. Per-Pass D3D12 GPU Timestamp Breakdown (ms)")
    lines.append("")
    # Include passes that have > 0.001 ms in at least one preset (always keeping key passes)
    active_passes: list[str] = []
    for p_name in PASS_DISPLAY_ORDER:
        if any(float(r["gpu_profile"].get("passes", {}).get(p_name, 0.0)) > 0.0005 for r in results):
            active_passes.append(p_name)
    if not active_passes:
        active_passes = ["shadows", "reflections", "volumetric_fog", "main_opaque", "water_translucent", "upscaler", "fxaa"]

    p_headers = ["Preset", "GPU Total", *active_passes]
    lines.append("| " + " | ".join(p_headers) + " |")
    lines.append("| --- | " + " | ".join(["---:"] * (len(p_headers) - 1)) + " |")

    for r in results:
        gp = r["gpu_profile"]
        passes = gp.get("passes", {})
        p_row = [f"`{r['id']}`", f"**{gp.get('gpu_total_ms', 0.0):.2f}**"]
        for p_name in active_passes:
            p_row.append(f"{float(passes.get(p_name, 0.0)):.2f}")
        lines.append("| " + " | ".join(p_row) + " |")

    lines.append("")
    return "\n".join(lines)


def run_benchmark_suite(
    ipc: SinkingStarIPC,
    scenario: dict[str, Any],
    out_dir: Path,
    presentmon: PresentMonCollector | None = None,
    capture_frames: int = 0,
) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    warmup_sec = float(scenario.get("warmup_sec", 4.0))
    duration_sec = float(scenario.get("duration_sec", 15.0))

    ping_info = ipc.wait_ready(timeout=15.0)
    game_pid = int(ping_info["pid"]) if "pid" in ping_info else None

    # Optional level load & camera lock from scenario
    if scenario.get("level"):
        ipc.load_level(str(scenario["level"]))
        time.sleep(2.0)

    if isinstance(scenario.get("camera"), dict):
        cam_cfg = scenario["camera"]
        ipc.set_camera(
            enabled=cam_cfg.get("enabled", True),
            pos=cam_cfg.get("pos"),
            quat=cam_cfg.get("quat"),
            fov=cam_cfg.get("fov"),
            use_menu_em=cam_cfg.get("use_menu_em"),
        )

    init_status = ipc.status()
    env_meta = {
        "pid": game_pid,
        "build_verified": ping_info.get("build_verified", False),
        "pe_timestamp": ping_info.get("pe_timestamp"),
        "level_name": init_status.get("level_name", ""),
        "in_gameplay": init_status.get("in_gameplay", False),
        "display_res": f"{init_status.get('display_w', 0)}x{init_status.get('display_h', 0)}",
        "vram_budget_mb": init_status.get("vram_budget_mb", 0.0),
        "elevated": is_process_elevated(),
    }

    results: list[dict[str, Any]] = []
    baseline_fps: float | None = None
    baseline_id = scenario.get("baseline_preset")

    for idx, preset in enumerate(scenario["presets"], start=1):
        preset_id = str(preset["id"])
        label = str(preset.get("label", preset_id))
        print(f"[{idx}/{len(scenario['presets'])}] Benchmarking '{preset_id}' ({label})...", flush=True)

        gfx_cfg = dict(preset.get("graphics", {}))
        up_cfg = dict(preset.get("upscaler", {}))

        # Apply graphics first, then upscaler (upscaler automatically disables MSAA & FXAA when mode != "off")
        if gfx_cfg:
            ipc.set_graphics(**gfx_cfg)
        if up_cfg:
            ipc.set_upscaler(**up_cfg)

        # Optional deterministic camera sweep during each preset
        sweep_cfg = preset.get("camera_sweep") or scenario.get("camera_sweep")
        if warmup_sec > 0:
            time.sleep(warmup_sec)

        ipc.reset_stats()
        if isinstance(sweep_cfg, dict):
            ipc.camera_sweep(**sweep_cfg)

        pm_result: dict[str, Any] = {"available": False, "reason": "not collected"}
        pm_box: dict[str, Any] = {}

        if presentmon is not None and presentmon.enabled and duration_sec >= 1.0:
            pm_csv = out_dir / f"presentmon_{preset_id}.csv"

            def _pm_worker() -> None:
                pm_box["res"] = presentmon.capture(
                    csv_path=pm_csv,
                    duration_sec=duration_sec,
                    process_id=game_pid,
                )

            pm_thread = threading.Thread(target=_pm_worker, daemon=True)
            pm_thread.start()
            time.sleep(duration_sec)
            pm_thread.join(timeout=duration_sec + 15.0)
            pm_result = pm_box.get("res", {"available": False, "reason": "PresentMon worker timeout"})
        else:
            time.sleep(duration_sec)

        prof_data = ipc.get_profile()
        status_data = ipc.status()

        captured_files: list[str] = []
        if capture_frames > 0:
            cap_dir = out_dir / "captures" / preset_id
            cap_res = ipc.capture_frame(out_dir=str(cap_dir), tag=preset_id, count=capture_frames)
            captured_files = list(cap_res.get("files", []))

        frame_stats = dict(prof_data.get("frame_stats", {}))
        fps_val = float(frame_stats.get("fps", status_data.get("fps", 0.0)))
        if baseline_fps is None and (baseline_id is None or preset_id == baseline_id):
            baseline_fps = fps_val

        entry = {
            "id": preset_id,
            "label": label,
            "applied_graphics": gfx_cfg,
            "applied_upscaler": up_cfg,
            "frame_stats": frame_stats,
            "gpu_profile": {
                "gpu_total_ms": prof_data.get("gpu_total_ms", 0.0),
                "gpu_frames_sampled": prof_data.get("gpu_frames_sampled", 0),
                "draw_calls": prof_data.get("draw_calls", 0),
                "dispatches": prof_data.get("dispatches", 0),
                "passes": prof_data.get("passes", {}),
            },
            "status": status_data,
            "presentmon": pm_result,
            "captured_files": captured_files,
        }
        results.append(entry)
        print(
            f"    -> {fps_val:.1f} FPS ({frame_stats.get('avg_ms', 0.0):.2f} ms, "
            f"1% Low {frame_stats.get('one_pct_low_fps', 0.0):.1f} FPS, "
            f"GPU {prof_data.get('gpu_total_ms', 0.0):.2f} ms, "
            f"VRAM {frame_stats.get('vram_usage_mb', 0.0):.0f} MB)",
            flush=True,
        )

    # Compute speedup ratios relative to baseline
    if baseline_fps is None and results:
        baseline_fps = float(results[0]["frame_stats"].get("fps", 0.0))
    for r in results:
        fps = float(r["frame_stats"].get("fps", 0.0))
        r["speedup_vs_baseline"] = round(fps / baseline_fps, 4) if baseline_fps and baseline_fps > 0 else 1.0

    report = {
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "out_dir": str(out_dir.resolve()),
        "environment": env_meta,
        "scenario": scenario,
        "results": results,
    }

    json_path = out_dir / "benchmark_results.json"
    md_path = out_dir / "benchmark_summary.md"
    json_path.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    md_path.write_text(format_markdown_report(report), encoding="utf-8")
    return report


# ----------------------------------------------------------------------
# Built-In Self-Test (Mock IPC + PresentMon CSV Parser + Report Output)
# ----------------------------------------------------------------------
def run_self_test() -> int:
    import pywintypes
    import win32file
    import win32pipe

    test_pipe = rf"\\.\pipe\SinkingStarBench_SelfTest_{os.getpid()}"
    stop_evt = threading.Event()
    ready_evt = threading.Event()
    sim_state = {"mode": "off", "render_w": 3840, "render_h": 2160, "msaa": True}

    def _mock_server() -> None:
        while not stop_evt.is_set():
            hp = win32pipe.CreateNamedPipe(
                test_pipe,
                win32pipe.PIPE_ACCESS_DUPLEX,
                win32pipe.PIPE_TYPE_BYTE | win32pipe.PIPE_READMODE_BYTE | win32pipe.PIPE_WAIT,
                win32pipe.PIPE_UNLIMITED_INSTANCES,
                65536,
                65536,
                0,
                None,
            )
            ready_evt.set()
            try:
                win32pipe.ConnectNamedPipe(hp, None)
            except pywintypes.error as exc:
                if exc.winerror != 535:
                    win32file.CloseHandle(hp)
                    continue
            if stop_evt.is_set():
                win32file.CloseHandle(hp)
                break
            try:
                _, raw = win32file.ReadFile(hp, 16384)
                line = bytes(raw).splitlines()[0].decode("utf-8")
                req = json.loads(line)
                cmd = req.get("cmd")
                if cmd == "ping":
                    resp = {"ok": True, "data": {"pid": os.getpid(), "build_verified": True, "frame": 600}}
                elif cmd == "set_graphics":
                    if "render_w" in req:
                        sim_state["render_w"] = req["render_w"]
                        sim_state["render_h"] = req["render_h"]
                    if "msaa" in req:
                        sim_state["msaa"] = req["msaa"]
                    resp = {"ok": True, "data": {"render_w": sim_state["render_w"], "render_h": sim_state["render_h"]}}
                elif cmd == "set_upscaler":
                    sim_state["mode"] = req.get("mode", "off")
                    if "render_w" in req:
                        sim_state["render_w"] = req["render_w"]
                        sim_state["render_h"] = req["render_h"]
                    resp = {"ok": True, "data": {"mode": sim_state["mode"]}}
                elif cmd == "reset_stats":
                    resp = {"ok": True, "data": {"reset": True}}
                elif cmd in ("get_profile", "status"):
                    is_dlss = sim_state["mode"] == "dlss"
                    avg_ms = 4.65 if is_dlss else 8.90
                    fps = round(1000.0 / avg_ms, 2)
                    fs = {
                        "samples": 300,
                        "fps": fps,
                        "avg_ms": avg_ms,
                        "p50_ms": avg_ms * 0.99,
                        "p95_ms": avg_ms * 1.08,
                        "p99_ms": avg_ms * 1.15,
                        "one_pct_low_fps": round(1000.0 / (avg_ms * 1.15), 2),
                        "point_one_pct_low_fps": round(1000.0 / (avg_ms * 1.24), 2),
                        "vram_usage_mb": 4820.0 if is_dlss else 7450.0,
                        "vram_budget_mb": 31200.0,
                    }
                    if cmd == "get_profile":
                        resp = {
                            "ok": True,
                            "data": {
                                "gpu_total_ms": 4.20 if is_dlss else 8.40,
                                "gpu_frames_sampled": 300,
                                "draw_calls": 1380,
                                "dispatches": 54 if is_dlss else 32,
                                "passes": {
                                    "shadows": 0.65,
                                    "reflections": 0.55 if is_dlss else 2.15,
                                    "volumetric_fog": 0.42,
                                    "main_opaque": 1.35 if is_dlss else 3.80,
                                    "upscaler": 0.78 if is_dlss else 0.0,
                                    "hdr_to_ldr": 0.14,
                                    "fxaa": 0.0 if is_dlss else 0.31,
                                    "ui": 0.16,
                                },
                                "frame_stats": fs,
                            },
                        }
                    else:
                        resp = {
                            "ok": True,
                            "data": {
                                **fs,
                                "frame": 900,
                                "display_w": 3840,
                                "display_h": 2160,
                                "render_w": sim_state["render_w"],
                                "render_h": sim_state["render_h"],
                                "level_name": "overworld",
                                "in_gameplay": True,
                                "upscaler": {"mode": sim_state["mode"], "dlss_preset": "K"},
                            },
                        }
                else:
                    resp = {"ok": True, "data": {}}
                win32file.WriteFile(hp, (json.dumps(resp) + "\n").encode("utf-8"))
                win32file.FlushFileBuffers(hp)
            except Exception:
                pass
            finally:
                try:
                    win32pipe.DisconnectNamedPipe(hp)
                except Exception:
                    pass
                win32file.CloseHandle(hp)

    t = threading.Thread(target=_mock_server, daemon=True)
    t.start()
    ready_evt.wait(timeout=3.0)

    try:
        with tempfile.TemporaryDirectory(prefix="sinking_star_bench_test_") as tmp_str:
            tmp_dir = Path(tmp_str)

            # 1. Verify PresentMon v2 CSV parser
            sample_csv = tmp_dir / "pm_v2.csv"
            sample_csv.write_text(
                "Application,ProcessID,FrameTime,GPUBusy,CPUBusy,DisplayLatency,PresentMode\n"
                "sinking_star.exe,1234,5.0,4.5,1.2,7.5,Hardware: Independent Flip\n"
                "sinking_star.exe,1234,5.2,4.7,1.3,7.8,Hardware: Independent Flip\n"
                "sinking_star.exe,1234,6.1,5.3,1.4,8.6,Hardware: Independent Flip\n",
                encoding="utf-8",
            )
            pm_parsed = parse_presentmon_csv(sample_csv)
            assert pm_parsed["available"] is True
            assert pm_parsed["metrics"]["samples"] == 3
            assert pm_parsed["metrics"]["fps"] > 180.0

            # 2. Verify full benchmark loop & report generation
            scen = load_scenario_config(
                DEFAULT_SCENARIO_JSON,
                preset_filter=["native_4k_quality", "dlss_quality_4k_k"],
                warmup_override=0.05,
                duration_override=0.10,
            )
            ipc = SinkingStarIPC(pipe_name=test_pipe)
            pm_collector = PresentMonCollector(enabled=False)
            out_run = tmp_dir / "run_01"
            rep = run_benchmark_suite(ipc, scen, out_run, presentmon=pm_collector)

            assert (out_run / "benchmark_results.json").is_file()
            assert (out_run / "benchmark_summary.md").is_file()
            assert rep["results"][1]["speedup_vs_baseline"] > 1.8
            md_text = (out_run / "benchmark_summary.md").read_text(encoding="utf-8")
            assert "dlss_quality_4k_k" in md_text and "reflections" in md_text

        print("[run_bench self-test] PASS — verified PresentMon v2 CSV parser, mock IPC bench, JSON & Markdown tables")
        return 0
    finally:
        stop_evt.set()
        try:
            h = win32file.CreateFile(
                test_pipe,
                win32file.GENERIC_READ | win32file.GENERIC_WRITE,
                0,
                None,
                win32file.OPEN_EXISTING,
                0,
                None,
            )
            win32file.CloseHandle(h)
        except Exception:
            pass
        t.join(timeout=2.0)


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="run_bench.py",
        description="Automated D3D12 in-process + PresentMon 2.0 benchmark runner for Order of the Sinking Star.",
    )
    parser.add_argument("--scenario", type=Path, default=DEFAULT_SCENARIO_JSON, help=f"Scenario JSON path (default: {DEFAULT_SCENARIO_JSON})")
    parser.add_argument("--presets", nargs="+", help="Subset of preset IDs to run (space- or comma-separated)")
    parser.add_argument("--warmup", type=float, default=None, help="Override warmup duration per preset (seconds)")
    parser.add_argument("--duration", type=float, default=None, help="Override measurement duration per preset (seconds)")
    parser.add_argument("--out-dir", type=Path, default=None, help="Output directory (default: runs/bench_<timestamp>)")
    parser.add_argument("--pipe", default=DEFAULT_PIPE_NAME, help=f"IPC Named Pipe (default: {DEFAULT_PIPE_NAME})")
    parser.add_argument("--presentmon-path", type=Path, default=DEFAULT_PRESENTMON_PATH, help="Path to PresentMon_x64.exe")
    parser.add_argument("--no-presentmon", action="store_true", help="Disable external PresentMon CSV collection")
    parser.add_argument("--capture-frames", type=int, default=0, help="Capture N PNG frames at the end of each preset")

    # Optional auto-launch arguments
    parser.add_argument("--auto-launch", action="store_true", help="Deploy build/dxgi.dll, launch sinking_star.exe, benchmark, and restore on exit")
    parser.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR)
    parser.add_argument("--backup-dir", type=Path, default=DEFAULT_BACKUP_DIR)
    parser.add_argument("--dll", type=Path, default=DEFAULT_BUILD_DLL)
    parser.add_argument("--fsr-dll", type=Path, default=None)
    parser.add_argument("--self-test", action="store_true", help="Run offline benchmark harness self-test")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    preset_ids: list[str] | None = None
    if args.presets:
        preset_ids = []
        for item in args.presets:
            preset_ids.extend([tok.strip() for tok in item.split(",") if tok.strip()])

    scenario = load_scenario_config(
        scenario_path=args.scenario,
        preset_filter=preset_ids,
        warmup_override=args.warmup,
        duration_override=args.duration,
    )

    ts_slug = datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = Path(args.out_dir) if args.out_dir else (REPO_ROOT / "runs" / f"bench_{ts_slug}")
    pm_collector = PresentMonCollector(
        exe_path=args.presentmon_path,
        enabled=not args.no_presentmon,
    )

    try:
        if args.auto_launch:
            with GameRunner(
                game_dir=args.game_dir,
                backup_dir=args.backup_dir,
                dxgi_dll=args.dll,
                fsr_dll=args.fsr_dll,
                pipe_name=args.pipe,
                mod_log_path=out_dir / "sinking_star_mod.log",
            ) as runner:
                report = run_benchmark_suite(
                    ipc=runner.ipc,
                    scenario=scenario,
                    out_dir=out_dir,
                    presentmon=pm_collector,
                    capture_frames=args.capture_frames,
                )
        else:
            ipc = SinkingStarIPC(pipe_name=args.pipe)
            report = run_benchmark_suite(
                ipc=ipc,
                scenario=scenario,
                out_dir=out_dir,
                presentmon=pm_collector,
                capture_frames=args.capture_frames,
            )

        print(f"\nBenchmark complete. Results written to:\n  - {out_dir / 'benchmark_results.json'}\n  - {out_dir / 'benchmark_summary.md'}")
        _ = report
        return 0
    except (SinkingStarIPCError, FileNotFoundError, KeyError, ValueError) as exc:
        print(json.dumps({"ok": False, "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
