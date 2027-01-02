"""Run benchmark entry-point rollback against disposable files, no game/Proton."""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch, Mock

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("steamdeck_bench", ROOT / "tools/benchmark/steamdeck_bench.py")
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)


class BenchmarkRollback(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.game = self.root / "game"
        self.game.mkdir()
        (self.game / "sinking_star.exe").write_bytes(b"stock")
        self.prefix = self.root / "prefix"
        self.prefix.mkdir()
        self.settings = self.prefix / "pfx/drive_c/users/steamuser/Saved Games/Order of the Sinking Star/settings.menu_state"
        self.settings.parent.mkdir(parents=True)
        self.proxy = self.game / "dxgi.dll"
        self.ffx = self.game / "amd_fidelityfx_upscaler_dx12.dll"
        self.ini = self.game / "sinking_star_upscaler.ini"
        self.paths = [self.proxy, self.ffx, self.ini, self.settings]
        for i,p in enumerate(self.paths):
            p.write_bytes(f"previous {i}".encode())
        self.project = self.root / "project"
        for name in ("build/dxgi.dll", "build/fsr412_lite/exact/amd_fidelityfx_upscaler_dx12.dll",
                     "build/fsr412_lite/lossy/amd_fidelityfx_upscaler_dx12.dll", "configs/presets/steamdeck_fsr4_lite.ini"):
            p = self.project / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(f"benchmark {name}".encode())
        # A prior runner's stale backup must not be used for the next run.
        self.recovery = self.project / "runs/steamdeck_backup"
        self.recovery.mkdir(parents=True)
        (self.recovery / "settings.menu_state.orig").write_bytes(b"stale settings")
        self.state = self.game / ".sinking-star-upscaler-install/state"
        self.state.parent.mkdir()
        self.state.write_bytes(b"installer ownership record")
        for name, value in (("GAME_DIR", self.game), ("COMPAT_DATA", str(self.prefix)),
                            ("SAVE_SETTINGS", self.settings), ("PROJ_DIR", self.project)):
            p = patch.object(bench, name, value)
            p.start()
            self.addCleanup(p.stop)
        p = patch.object(bench.subprocess, "run", return_value=subprocess.CompletedProcess([], 1))
        p.start()
        self.addCleanup(p.stop)
        p = patch.object(bench, "kill_game")
        p.start()
        self.addCleanup(p.stop)

    def snap(self):
        return [p.read_bytes() if p.exists() else None for p in self.paths]

    def launch(self, *args):
        self.settings.write_bytes(b"benchmark settings")
        return Mock(), Mock()

    def verify(self, before):
        self.assertEqual(self.snap(), before)
        self.assertEqual(self.state.read_bytes(), b"installer ownership record")
        self.assertEqual(list(self.recovery.glob("recovery-*")), [])
        self.assertEqual((self.recovery / "settings.menu_state.orig").read_bytes(), b"stale settings")

    def test_probe_success_restores_overwritten_files(self):
        before = self.snap()
        with patch.object(bench, "launch_proton", side_effect=self.launch), patch.object(bench, "wait_frames", return_value=None):
            self.assertEqual(bench.main(["probe"]), 0)
        self.verify(before)

    def test_missing_originals_remain_missing(self):
        for p in self.paths:
            p.unlink()
        before = self.snap()
        with patch.object(bench, "launch_proton", side_effect=self.launch), patch.object(bench, "wait_frames", return_value=None):
            self.assertEqual(bench.main(["probe"]), 0)
        self.verify(before)

    def test_first_pass_abort_restores_all_files(self):
        before = self.snap()
        with patch.object(bench, "launch_proton", side_effect=self.launch), patch.object(bench, "wait_frames", return_value=None):
            with self.assertRaisesRegex(RuntimeError, "Pass 1"):
                bench.main(["bench"])
        self.verify(before)

    def test_launch_failure_before_inner_finally(self):
        before = self.snap()
        with patch.object(bench, "launch_proton", side_effect=OSError("launch failed")):
            with self.assertRaisesRegex(OSError, "launch failed"):
                bench.main(["probe"])
        self.verify(before)

    def test_second_pass_failure_restores_current_not_stale(self):
        before = self.snap()
        def respond(payload):
            return {"data": {"camera": {"pos":[0,0,0], "quat":[0,0,0,1], "fov":90},
                    "level_name":"fixture", "display_w":1280, "display_h":800,
                    "upscaler": {"reset_count":0}}}
        launches = 0
        def launch(*args):
            nonlocal launches
            launches += 1
            return self.launch(*args)
        with patch.object(bench, "launch_proton", side_effect=launch), \
             patch.object(bench, "wait_frames", side_effect=lambda *a,**k: launches != 2), \
             patch.object(bench, "tcp_cmd", side_effect=respond), \
             patch.object(bench, "sample_hwmon", return_value={}), \
             patch.object(bench, "print_row"), patch.object(bench, "run_sweep", return_value=[]), \
             patch.object(bench.time, "sleep"):
            with self.assertRaisesRegex(RuntimeError, "Pass 2"):
                bench.main(["bench"])
        self.assertEqual(launches, 2)
        self.verify(before)

    def test_full_completion_restores_all_files(self):
        before = self.snap()
        def respond(payload):
            return {"data": {"camera": {"pos":[0,0,0], "quat":[0,0,0,1], "fov":90},
                    "level_name":"fixture", "display_w":1280, "display_h":800,
                    "upscaler": {"reset_count":0}}}
        with patch.object(bench, "launch_proton", side_effect=self.launch), \
             patch.object(bench, "wait_frames", return_value=True), \
             patch.object(bench, "tcp_cmd", side_effect=respond), \
             patch.object(bench, "sample_hwmon", return_value={}), \
             patch.object(bench, "print_row"), patch.object(bench, "run_sweep", return_value=[]), \
             patch.object(bench.time, "sleep"):
            self.assertEqual(bench.main(["bench"]), 0)
        self.verify(before)
        self.assertTrue((self.project / "runs/steamdeck_v1/results.json").exists())

    def test_unfinished_snapshot_refuses_new_run(self):
        before = self.snap()
        (self.recovery / "recovery-previous").mkdir()
        with patch.object(bench, "launch_proton") as launch:
            with self.assertRaisesRegex(RuntimeError, "Unfinished benchmark recovery"):
                bench.main(["probe"])
            launch.assert_not_called()
        self.assertEqual(self.snap(), before)

    def test_recovery_files_record_original_paths(self):
        with self.assertRaisesRegex(RuntimeError, "Rollback incomplete"):
            with bench.preserve_files(self.paths, self.recovery):
                self.proxy.unlink()
                self.proxy.mkdir()
        recovery = next(self.recovery.glob("recovery-*"))
        records = json.loads((recovery / "files.json").read_text())
        self.assertEqual(Path(records[0]["path"]), self.proxy)
        self.assertEqual((recovery / records[0]["backup"]).read_bytes(), b"previous 0")

    def test_second_start_refuses_before_snapshot_and_lock_releases(self):
        before = self.snap()
        checks = 0

        def game_check(*args, **kwargs):
            nonlocal checks
            checks += 1
            if checks == 1:
                # Interleave a second start after the first entered main(),
                # but before any snapshot exists. A recovery-directory check
                # alone cannot distinguish these two starters.
                self.assertEqual(list(self.recovery.glob("recovery-*")), [])
                with self.assertRaisesRegex(RuntimeError, "Benchmark lock"):
                    bench.main(["probe"])
                self.assertEqual(self.snap(), before)
            return subprocess.CompletedProcess([], 1)

        with patch.object(bench.subprocess, "run", side_effect=game_check), \
             patch.object(bench, "launch_proton", side_effect=self.launch) as launch, \
             patch.object(bench, "wait_frames", return_value=None):
            self.assertEqual(bench.main(["probe"]), 0)
            self.verify(before)
            self.assertEqual(bench.main(["probe"]), 0)
            self.verify(before)
        self.assertEqual(checks, 2)
        self.assertEqual(launch.call_count, 2)

    def test_abrupt_lock_holder_exit_releases_lock_but_keeps_recovery(self):
        before = self.snap()
        # A child holds the real OS lock and leaves an incomplete journal,
        # like a killed benchmark. No real game or Proton process is started.
        code = """
import importlib.util, pathlib, sys
spec = importlib.util.spec_from_file_location("bench", sys.argv[1])
b = importlib.util.module_from_spec(spec)
spec.loader.exec_module(b)
with b.benchmark_lock(pathlib.Path(sys.argv[2])):
    (pathlib.Path(sys.argv[2]) / "recovery-interrupted").mkdir()
    print("locked", flush=True)
    sys.stdin.buffer.read()
"""
        child = subprocess.Popen(
            [sys.executable, "-c", code, str(spec.origin), str(self.recovery)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True,
        )
        try:
            self.assertEqual(child.stdout.readline().strip(), "locked")
            with self.assertRaisesRegex(RuntimeError, "Benchmark lock"):
                bench.main(["probe"])
        finally:
            child.kill()
            child.communicate(timeout=10)
        with self.assertRaisesRegex(RuntimeError, "Unfinished benchmark recovery"):
            bench.main(["probe"])
        self.assertEqual(self.snap(), before)
        self.assertTrue((self.recovery / "recovery-interrupted").is_dir())

    def test_running_game_refuses_before_mutation(self):
        before = self.snap()
        with patch.object(bench.subprocess, "run", return_value=subprocess.CompletedProcess([], 0)):
            with self.assertRaisesRegex(RuntimeError, "Close the running game"):
                bench.main(["probe"])
        self.verify(before)


if __name__ == "__main__":
    unittest.main()
