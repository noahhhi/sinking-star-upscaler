#!/usr/bin/env python3
"""
game_runner.py — Safe proxy DLL deployer, backup/restore manager & process lifecycle runner
for Order of the Sinking Star (`sinking_star.exe`, Steam AppID 499170).

Safety guarantees:
  1. Never modifies any game or save file on import, `status`, or `--self-test`.
  2. Before deploying `build/dxgi.dll` (and optional `amd_fidelityfx_upscaler_dx12.dll` /
     mod config), captures an immutable baseline manifest & byte-exact backup of:
       - Any pre-existing `<game_dir>/dxgi.dll` (or records `existed: false` so `restore`
         cleanly removes our deployed `dxgi.dll`)
       - Any pre-existing `<game_dir>/amd_fidelityfx_upscaler_dx12.dll` / mod config
       - User's 77-byte `<save_dir>/settings.menu_state` (and `<game_dir>/settings.menu_state`
         if present)
       - Read-only SHA-256 audit of `<game_dir>/d3d12.dll` (`SCSKiller`) and `scskiller.cfg`
         to guarantee coexisting third-party hooks are never altered.
  3. Idempotent across repeated deploys/crashes: re-deploying while our mod is already active
     never overwrites the vanilla baseline backup with our own modded DLL.
  4. Launches `sinking_star.exe` with `-no_vsync -fullscreen -graphics Quality` (or custom args),
     sets `SteamAppId=499170` in process environment so CLI flags aren't lost to a Steam stub
     relaunch, waits for `SinkingStarIPC` `ping`, monitors health via `psutil`, and cleanly
     closes + restores vanilla files on exit.
"""

from __future__ import annotations

import argparse
import ctypes
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from typing import Any
import uuid

import psutil

try:
    import win32con
    import win32gui
    import win32process

    HAS_WIN32GUI = True
except ImportError:  # pragma: no cover
    win32con = None  # type: ignore[assignment]
    win32gui = None  # type: ignore[assignment]
    win32process = None  # type: ignore[assignment]
    HAS_WIN32GUI = False

# Allow running both as `py -3.12 tools/control/game_runner.py` and `python -m tools.control.game_runner`
REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.control.ipc_client import (  # noqa: E402
    DEFAULT_PIPE_NAME,
    SinkingStarIPC,
    SinkingStarIPCError,
)


STEAM_APP_ID = "499170"
GAME_EXE_NAME = "sinking_star.exe"
DEFAULT_GAME_DIR = Path(
    os.environ.get(
        "SINKING_STAR_GAME_DIR",
        os.environ.get(
            "SINKING_STAR_DIR",
            r"D:\SteamLibrary\steamapps\common\Order of the Sinking Star",
        ),
    )
)
DEFAULT_LAUNCH_ARGS = ("-no_vsync", "-fullscreen", "-graphics", "Quality")
DEFAULT_BUILD_DLL = REPO_ROOT / "build" / "dxgi.dll"
DEFAULT_BACKUP_DIR = Path(
    os.environ.get("SINKING_STAR_BACKUP_DIR", str(REPO_ROOT / "tmp" / "game_backups"))
)


class GameRunnerError(RuntimeError):
    """Raised when deployment, backup/restore, or game execution fails."""


def _resolve_windows_saved_games_dir() -> Path:
    """Resolve KnownFolder `FOLDERID_SavedGames` (`{4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}`)."""
    try:

        class GUID(ctypes.Structure):
            _fields_ = [
                ("Data1", ctypes.c_ulong),
                ("Data2", ctypes.c_ushort),
                ("Data3", ctypes.c_ushort),
                ("Data4", ctypes.c_ubyte * 8),
            ]

        guid = GUID(
            0x4C5C32FF,
            0xBB9D,
            0x43B0,
            (ctypes.c_ubyte * 8)(0xB5, 0xB4, 0x2D, 0x72, 0xE5, 0x4E, 0xAA, 0xA4),
        )
        path_ptr = ctypes.c_wchar_p()
        shell32 = ctypes.windll.shell32
        ole32 = ctypes.windll.ole32
        hr = shell32.SHGetKnownFolderPath(ctypes.byref(guid), 0, None, ctypes.byref(path_ptr))
        if hr == 0 and path_ptr.value:
            resolved = Path(path_ptr.value)
            ole32.CoTaskMemFree(path_ptr)
            return resolved
    except Exception:
        pass
    return Path.home() / "Saved Games"


def resolve_default_save_dir() -> Path:
    env_override = os.environ.get("SINKING_STAR_SAVE_DIR")
    if env_override:
        return Path(env_override)
    return _resolve_windows_saved_games_dir() / "Order of the Sinking Star"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def find_running_game_processes(game_dir: Path | None = None) -> list[psutil.Process]:
    target_exe_norm = None
    if game_dir is not None:
        target_exe_norm = os.path.normcase(str((game_dir / GAME_EXE_NAME).resolve()))

    matches: list[psutil.Process] = []
    for proc in psutil.process_iter(["pid", "name", "exe"]):
        try:
            name = (proc.info.get("name") or "").lower()
            if name != GAME_EXE_NAME.lower():
                continue
            exe = proc.info.get("exe")
            if target_exe_norm and exe:
                if os.path.normcase(str(Path(exe).resolve())) != target_exe_norm:
                    continue
            matches.append(proc)
        except (psutil.NoSuchProcess, psutil.AccessDenied):
            continue
    return matches


def _send_wm_close_to_pid(pid: int) -> int:
    """Post `WM_CLOSE` to top-level windows owned by `pid`. Returns number of windows signaled."""
    if not HAS_WIN32GUI:
        return 0
    closed = 0

    def _enum_cb(hwnd: int, _: Any) -> bool:
        nonlocal closed
        try:
            if win32gui.IsWindowVisible(hwnd):
                _, win_pid = win32process.GetWindowThreadProcessId(hwnd)
                if int(win_pid) == int(pid):
                    win32gui.PostMessage(hwnd, win32con.WM_CLOSE, 0, 0)
                    closed += 1
        except Exception:
            pass
        return True

    try:
        win32gui.EnumWindows(_enum_cb, None)
    except Exception:
        pass
    return closed


class GameDeploymentManager:
    """
    Manages atomic backup, deployment, and restoration of `dxgi.dll`, optional companion
    upscaler DLLs/configs, and `settings.menu_state`.
    """

    PROTECTED_GAME_FILES = ("d3d12.dll", "scskiller.cfg", GAME_EXE_NAME)

    def __init__(
        self,
        game_dir: Path = DEFAULT_GAME_DIR,
        save_dir: Path | None = None,
        backup_dir: Path = DEFAULT_BACKUP_DIR,
    ) -> None:
        self.game_dir = Path(game_dir).resolve()
        self.save_dir = (Path(save_dir) if save_dir is not None else resolve_default_save_dir()).resolve()
        # Scope backup subfolder by a short hash of (game_dir, save_dir) so sandboxes & real installs never collide
        scope_key = hashlib.sha256(
            f"{os.path.normcase(str(self.game_dir))}|{os.path.normcase(str(self.save_dir))}".encode("utf-8")
        ).hexdigest()[:12]
        self.backup_root = Path(backup_dir).resolve() / f"install_{scope_key}"
        self.files_dir = self.backup_root / "vanilla_files"
        self.manifest_path = self.backup_root / "baseline_manifest.json"
        self.active_path = self.backup_root / "active_deployment.json"

    @property
    def game_exe(self) -> Path:
        return self.game_dir / GAME_EXE_NAME

    def assert_game_not_running(self) -> None:
        running = find_running_game_processes(self.game_dir)
        if running:
            pids = ", ".join(str(p.pid) for p in running)
            raise GameRunnerError(
                f"Refusing to modify files while {GAME_EXE_NAME} is running (PID: {pids}). "
                f"Close the game first."
            )

    def load_manifest(self) -> dict[str, Any] | None:
        if not self.manifest_path.is_file():
            return None
        return json.loads(self.manifest_path.read_text(encoding="utf-8"))

    def load_active_deployment(self) -> dict[str, Any] | None:
        if not self.active_path.is_file():
            return None
        return json.loads(self.active_path.read_text(encoding="utf-8"))

    def _tracked_targets(
        self,
        extra_files: dict[str, Path] | None = None,
    ) -> dict[str, Path]:
        targets: dict[str, Path] = {
            "game_dxgi_dll": self.game_dir / "dxgi.dll",
            "game_fsr_dll": self.game_dir / "amd_fidelityfx_upscaler_dx12.dll",
            "save_menu_state": self.save_dir / "settings.menu_state",
            "game_menu_state": self.game_dir / "settings.menu_state",
        }
        if extra_files:
            for dest_rel, _src in extra_files.items():
                rel_clean = Path(dest_rel).name
                if rel_clean.lower() in {p.lower() for p in self.PROTECTED_GAME_FILES}:
                    raise GameRunnerError(f"Refusing to overwrite protected file '{rel_clean}'")
                key = f"extra_{rel_clean}"
                targets[key] = self.game_dir / rel_clean
        return targets

    def _write_json_atomic(self, path: Path, payload: dict[str, Any]) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(f".{uuid.uuid4().hex[:8]}.tmp")
        tmp.write_text(json.dumps(payload, indent=2, ensure_ascii=False), encoding="utf-8")
        os.replace(tmp, path)

    def capture_or_refresh_baseline(
        self,
        deploy_sources: dict[str, Path],
        extra_files: dict[str, Path] | None = None,
    ) -> dict[str, Any]:
        """
        Ensure an accurate vanilla baseline backup exists before deployment.
        - If no baseline exists yet (or previous deployment was cleanly restored), captures
          all pre-existing files into `vanilla_files/`.
        - Safety check: if a previous session crashed while `active_deployment.json` was present,
          we keep the original vanilla DLL baseline intact so our modded `dxgi.dll` never
          overwrites the vanilla backup.
        """
        self.files_dir.mkdir(parents=True, exist_ok=True)
        existing_manifest = self.load_manifest()
        active_dep = self.load_active_deployment()
        deployed_hashes: set[str] = set()
        if active_dep:
            for item in active_dep.get("deployed_files", {}).values():
                if isinstance(item, dict) and item.get("sha256"):
                    deployed_hashes.add(str(item["sha256"]))
        for src in deploy_sources.values():
            if src.is_file():
                deployed_hashes.add(sha256_file(src))

        targets = self._tracked_targets(extra_files)
        entries: dict[str, Any] = (
            dict(existing_manifest.get("entries", {})) if existing_manifest else {}
        )

        for key, target_path in targets.items():
            is_settings = key.endswith("menu_state")
            already_recorded = key in entries

            # Never overwrite an already-captured baseline (DLLs or settings.menu_state) while a mod deployment is still active!
            if already_recorded and active_dep is not None:
                continue

            # Even if active_deployment.json was somehow deleted, do not record our own build/dxgi.dll as vanilla!
            if (
                not is_settings
                and already_recorded
                and target_path.is_file()
                and sha256_file(target_path) in deployed_hashes
            ):
                continue

            if target_path.is_file():
                file_hash = sha256_file(target_path)
                if not already_recorded and not is_settings and file_hash in deployed_hashes:
                    # Target already matches the mod binary we are about to deploy and no prior backup existed
                    entries[key] = {
                        "target_path": str(target_path),
                        "existed_before_mod": False,
                        "note": "Matched mod binary hash on initial scan; treated as mod-deployed",
                    }
                    continue

                backup_name = f"{key}__{target_path.name}.bak"
                backup_file = self.files_dir / backup_name
                shutil.copy2(target_path, backup_file)
                entries[key] = {
                    "target_path": str(target_path),
                    "existed_before_mod": True,
                    "backup_file": str(backup_file),
                    "sha256": file_hash,
                    "size": target_path.stat().st_size,
                }
            else:
                entries[key] = {
                    "target_path": str(target_path),
                    "existed_before_mod": False,
                    "backup_file": None,
                    "sha256": None,
                    "size": 0,
                }

        protected_audit: dict[str, Any] = {}
        for prot_name in self.PROTECTED_GAME_FILES:
            p = self.game_dir / prot_name
            if p.is_file():
                protected_audit[prot_name] = {
                    "path": str(p),
                    "size": p.stat().st_size,
                    "sha256": sha256_file(p),
                }

        manifest = {
            "created_at_utc": (
                existing_manifest.get("created_at_utc")
                if existing_manifest
                else datetime.now(timezone.utc).isoformat()
            ),
            "updated_at_utc": datetime.now(timezone.utc).isoformat(),
            "game_dir": str(self.game_dir),
            "save_dir": str(self.save_dir),
            "entries": entries,
            "protected_audit": protected_audit,
        }
        self._write_json_atomic(self.manifest_path, manifest)
        return manifest

    def deploy(
        self,
        dxgi_dll: Path = DEFAULT_BUILD_DLL,
        fsr_dll: Path | None = None,
        config_file: Path | None = None,
        extra_files: dict[str, Path] | None = None,
    ) -> dict[str, Any]:
        """Back up vanilla state and deploy `build/dxgi.dll` (+ optional FSR DLL / config) to `game_dir`."""
        if not self.game_dir.is_dir() or not self.game_exe.is_file():
            raise GameRunnerError(f"Game executable not found at '{self.game_exe}'")

        dxgi_src = Path(dxgi_dll).resolve()
        if not dxgi_src.is_file():
            raise GameRunnerError(f"Proxy DLL to deploy does not exist: '{dxgi_src}'")

        self.assert_game_not_running()

        merged_extras: dict[str, Path] = {}
        if config_file is not None:
            cfg_src = Path(config_file).resolve()
            if not cfg_src.is_file():
                raise GameRunnerError(f"Config file not found: '{cfg_src}'")
            merged_extras[cfg_src.name] = cfg_src
        if extra_files:
            for dest_name, src_path in extra_files.items():
                resolved_src = Path(src_path).resolve()
                if not resolved_src.is_file():
                    raise GameRunnerError(f"Extra file to deploy not found: '{resolved_src}'")
                merged_extras[Path(dest_name).name] = resolved_src

        deploy_sources: dict[str, Path] = {"game_dxgi_dll": dxgi_src}
        if fsr_dll is not None:
            fsr_src = Path(fsr_dll).resolve()
            if not fsr_src.is_file():
                raise GameRunnerError(f"FSR upscaler DLL not found: '{fsr_src}'")
            deploy_sources["game_fsr_dll"] = fsr_src
        for dest_name, src_path in merged_extras.items():
            deploy_sources[f"extra_{dest_name}"] = src_path

        manifest = self.capture_or_refresh_baseline(deploy_sources, merged_extras)

        deployed_record: dict[str, Any] = {}
        # 1. Copy dxgi.dll
        dest_dxgi = self.game_dir / "dxgi.dll"
        shutil.copy2(dxgi_src, dest_dxgi)
        deployed_record["game_dxgi_dll"] = {
            "source": str(dxgi_src),
            "target": str(dest_dxgi),
            "sha256": sha256_file(dest_dxgi),
            "size": dest_dxgi.stat().st_size,
        }

        # 2. Optional amd_fidelityfx_upscaler_dx12.dll
        if fsr_dll is not None:
            fsr_src = Path(fsr_dll).resolve()
            dest_fsr = self.game_dir / "amd_fidelityfx_upscaler_dx12.dll"
            shutil.copy2(fsr_src, dest_fsr)
            deployed_record["game_fsr_dll"] = {
                "source": str(fsr_src),
                "target": str(dest_fsr),
                "sha256": sha256_file(dest_fsr),
                "size": dest_fsr.stat().st_size,
            }

        # 3. Optional config / extra files
        for dest_name, src_path in merged_extras.items():
            dest_path = self.game_dir / dest_name
            shutil.copy2(src_path, dest_path)
            deployed_record[f"extra_{dest_name}"] = {
                "source": str(src_path),
                "target": str(dest_path),
                "sha256": sha256_file(dest_path),
                "size": dest_path.stat().st_size,
            }

        active_info = {
            "deployed_at_utc": datetime.now(timezone.utc).isoformat(),
            "game_dir": str(self.game_dir),
            "save_dir": str(self.save_dir),
            "manifest_path": str(self.manifest_path),
            "deployed_files": deployed_record,
        }
        self._write_json_atomic(self.active_path, active_info)
        return {"manifest": manifest, "active_deployment": active_info}

    def restore(self, restore_settings: bool = True) -> dict[str, Any]:
        """
        Restore `game_dir` and `settings.menu_state` to their exact pre-deployment state
        and verify protected files (`d3d12.dll` / `scskiller.cfg`) were untouched.
        """
        self.assert_game_not_running()
        manifest = self.load_manifest()
        if manifest is None:
            return {
                "restored": False,
                "reason": f"No backup manifest found at '{self.manifest_path}'; nothing to restore.",
            }

        restored_files: list[str] = []
        removed_files: list[str] = []

        for key, info in manifest.get("entries", {}).items():
            if not restore_settings and key.endswith("menu_state"):
                continue
            target = Path(info["target_path"])
            existed = bool(info.get("existed_before_mod", False))
            if existed:
                bfile = Path(info["backup_file"])
                if not bfile.is_file():
                    raise GameRunnerError(f"Missing backup file '{bfile}' required to restore '{target}'")
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(bfile, target)
                expected_hash = info.get("sha256")
                if expected_hash and sha256_file(target) != expected_hash:
                    raise GameRunnerError(f"SHA-256 mismatch after restoring '{target}'")
                restored_files.append(str(target))
            else:
                if target.is_file():
                    target.unlink()
                    removed_files.append(str(target))

        # Audit protected third-party files (e.g. SCSKiller d3d12.dll)
        protected_verified: dict[str, bool] = {}
        for prot_name, audit in manifest.get("protected_audit", {}).items():
            p = Path(audit["path"])
            ok = p.is_file() and sha256_file(p) == audit["sha256"]
            protected_verified[prot_name] = ok

        if self.active_path.is_file():
            self.active_path.unlink()

        return {
            "restored": True,
            "restored_files": restored_files,
            "removed_mod_files": removed_files,
            "protected_files_intact": protected_verified,
        }

    def inspect_status(self, pipe_name: str = DEFAULT_PIPE_NAME) -> dict[str, Any]:
        running = find_running_game_processes(self.game_dir)
        ipc = SinkingStarIPC(pipe_name=pipe_name, connect_timeout=0.4, io_timeout=1.5)
        ping_info = None
        try:
            ping_info = ipc.ping(timeout=0.4)
        except SinkingStarIPCError:
            ping_info = None

        dxgi_path = self.game_dir / "dxgi.dll"
        save_settings = self.save_dir / "settings.menu_state"
        return {
            "game_dir": str(self.game_dir),
            "game_exe_exists": self.game_exe.is_file(),
            "save_dir": str(self.save_dir),
            "save_menu_state_exists": save_settings.is_file(),
            "save_menu_state_size": save_settings.stat().st_size if save_settings.is_file() else 0,
            "game_dxgi_present": dxgi_path.is_file(),
            "game_dxgi_sha256": sha256_file(dxgi_path) if dxgi_path.is_file() else None,
            "scskiller_d3d12_present": (self.game_dir / "d3d12.dll").is_file(),
            "backup_manifest_present": self.manifest_path.is_file(),
            "active_deployment": self.load_active_deployment(),
            "running_pids": [p.pid for p in running],
            "ipc_ping": ping_info,
        }


class GameRunner:
    """
    High-level context manager that deploys `dxgi.dll`, launches `sinking_star.exe`,
    awaits IPC readiness, monitors process health, and guarantees clean termination + restoration.
    """

    def __init__(
        self,
        game_dir: Path = DEFAULT_GAME_DIR,
        save_dir: Path | None = None,
        backup_dir: Path = DEFAULT_BACKUP_DIR,
        dxgi_dll: Path = DEFAULT_BUILD_DLL,
        fsr_dll: Path | None = None,
        config_file: Path | None = None,
        launch_args: list[str] | tuple[str, ...] = DEFAULT_LAUNCH_ARGS,
        pipe_name: str = DEFAULT_PIPE_NAME,
        ipc_ready_timeout: float = 45.0,
        restore_on_exit: bool = True,
        mod_log_path: Path | None = None,
        inject_steam_app_env: bool = True,
    ) -> None:
        self.deployer = GameDeploymentManager(
            game_dir=game_dir,
            save_dir=save_dir,
            backup_dir=backup_dir,
        )
        self.dxgi_dll = Path(dxgi_dll).resolve()
        self.fsr_dll = Path(fsr_dll).resolve() if fsr_dll else None
        self.config_file = Path(config_file).resolve() if config_file else None
        self.launch_args = list(launch_args)
        self.pipe_name = pipe_name
        self.ipc_ready_timeout = float(ipc_ready_timeout)
        self.restore_on_exit = bool(restore_on_exit)
        self.mod_log_path = Path(mod_log_path).resolve() if mod_log_path else None
        self.inject_steam_app_env = bool(inject_steam_app_env)

        self.ipc = SinkingStarIPC(pipe_name=self.pipe_name)
        self._popen: subprocess.Popen[bytes] | None = None
        self._ps_proc: psutil.Process | None = None
        self._deployed_by_us = False

    def __enter__(self) -> GameRunner:
        self.start()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.stop()

    @property
    def pid(self) -> int | None:
        if self._ps_proc is not None:
            return int(self._ps_proc.pid)
        if self._popen is not None:
            return int(self._popen.pid)
        return None

    def start(self) -> dict[str, Any]:
        """Deploy mod files, launch `sinking_star.exe`, and wait until `SinkingStarIPC` responds to `ping`."""
        self.deployer.deploy(
            dxgi_dll=self.dxgi_dll,
            fsr_dll=self.fsr_dll,
            config_file=self.config_file,
        )
        self._deployed_by_us = True

        env = os.environ.copy()
        if self.inject_steam_app_env:
            env.setdefault("SteamAppId", STEAM_APP_ID)
            env.setdefault("SteamGameId", STEAM_APP_ID)
        if self.mod_log_path is not None:
            self.mod_log_path.parent.mkdir(parents=True, exist_ok=True)
            env["SINKING_STAR_MOD_LOG"] = str(self.mod_log_path)

        cmd = [str(self.deployer.game_exe), *self.launch_args]
        try:
            self._popen = subprocess.Popen(
                cmd,
                cwd=str(self.deployer.game_dir),
                env=env,
            )
            self._ps_proc = psutil.Process(self._popen.pid)
            return self._wait_until_ipc_ready()
        except Exception:
            self.stop()
            raise

    def _wait_until_ipc_ready(self) -> dict[str, Any]:
        deadline = time.monotonic() + self.ipc_ready_timeout
        last_err: Exception | None = None

        while time.monotonic() < deadline:
            # Check if IPC is already answering
            try:
                ping_data = self.ipc.ping(timeout=0.5)
                ipc_pid = ping_data.get("pid")
                if ipc_pid and (self._ps_proc is None or self._ps_proc.pid != int(ipc_pid)):
                    try:
                        self._ps_proc = psutil.Process(int(ipc_pid))
                    except psutil.NoSuchProcess:
                        pass
                return ping_data
            except Exception as exc:
                last_err = exc

            # Verify child process hasn't crashed prematurely
            if self._ps_proc is not None and not self._ps_proc.is_running():
                # Check if Steam relaunched a sibling `sinking_star.exe`
                siblings = find_running_game_processes(self.deployer.game_dir)
                if siblings:
                    self._ps_proc = siblings[0]
                else:
                    rc = self._popen.poll() if self._popen else None
                    raise GameRunnerError(
                        f"{GAME_EXE_NAME} exited prematurely (exit_code={rc}) before IPC became ready"
                    )

            time.sleep(0.25)

        raise GameRunnerError(
            f"Timed out waiting {self.ipc_ready_timeout:.1f}s for SinkingStarIPC ping "
            f"(PID={self.pid}, last_error={last_err})"
        )

    def check_health(self) -> dict[str, Any]:
        """Return live process CPU/RAM/status metrics and IPC responsiveness."""
        proc = self._ps_proc
        if proc is None:
            procs = find_running_game_processes(self.deployer.game_dir)
            proc = procs[0] if procs else None
            self._ps_proc = proc

        if proc is None or not proc.is_running():
            return {"running": False, "pid": None, "ipc_alive": False}

        try:
            with proc.oneshot():
                mem_mb = proc.memory_info().rss / (1024.0 * 1024.0)
                status_str = proc.status()
                num_threads = proc.num_threads()
        except (psutil.NoSuchProcess, psutil.AccessDenied):
            return {"running": False, "pid": proc.pid, "ipc_alive": False}

        ping_data = None
        try:
            ping_data = self.ipc.ping(timeout=1.0)
        except SinkingStarIPCError:
            ping_data = None

        return {
            "running": True,
            "pid": proc.pid,
            "status": status_str,
            "rss_mb": round(mem_mb, 2),
            "threads": num_threads,
            "ipc_alive": ping_data is not None,
            "ipc_ping": ping_data,
        }

    def terminate_game(self, graceful_timeout: float = 6.0, kill_timeout: float = 4.0) -> None:
        """Gracefully close `sinking_star.exe` (WM_CLOSE -> terminate -> kill)."""
        self.ipc.close()
        targets: dict[int, psutil.Process] = {}
        if self._ps_proc is not None and self._ps_proc.is_running():
            targets[self._ps_proc.pid] = self._ps_proc
        for p in find_running_game_processes(self.deployer.game_dir):
            targets[p.pid] = p

        if not targets:
            self._popen = None
            self._ps_proc = None
            return

        for pid in list(targets):
            _send_wm_close_to_pid(pid)

        _, alive = psutil.wait_procs(list(targets.values()), timeout=graceful_timeout)
        for p in alive:
            try:
                p.terminate()
            except (psutil.NoSuchProcess, psutil.AccessDenied):
                pass

        if alive:
            _, still_alive = psutil.wait_procs(alive, timeout=kill_timeout)
            for p in still_alive:
                try:
                    p.kill()
                except (psutil.NoSuchProcess, psutil.AccessDenied):
                    pass
            if still_alive:
                psutil.wait_procs(still_alive, timeout=2.0)

        self._popen = None
        self._ps_proc = None

    def stop(self) -> dict[str, Any] | None:
        """Terminate launched game process and optionally restore vanilla files."""
        self.terminate_game()
        restore_result = None
        if self._deployed_by_us and self.restore_on_exit:
            restore_result = self.deployer.restore(restore_settings=True)
            self._deployed_by_us = False
        return restore_result


# ----------------------------------------------------------------------
# Sandbox Self-Test (Zero real game files touched!)
# ----------------------------------------------------------------------
def run_self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="sinking_star_runner_test_") as tmp_root_str:
        tmp_root = Path(tmp_root_str)
        fake_game = tmp_root / "GameRoot"
        fake_save = tmp_root / "SavedGames" / "Order of the Sinking Star"
        fake_build = tmp_root / "build"
        fake_backup = tmp_root / "backups"
        fake_game.mkdir(parents=True)
        fake_save.mkdir(parents=True)
        fake_build.mkdir(parents=True)

        # Populate fake game dir with exe + SCSKiller d3d12.dll + 77-byte settings.menu_state
        (fake_game / GAME_EXE_NAME).write_bytes(b"MZ_FAKE_SINKING_STAR_EXE")
        scskiller_bytes = b"MZ_SCSKILLER_D3D12_HOOK_ORIGINAL"
        (fake_game / "d3d12.dll").write_bytes(scskiller_bytes)
        (fake_game / "scskiller.cfg").write_text("[scskiller]\nmode=record\n", encoding="utf-8")

        orig_menu_state = bytes([9, 0, 0, 0]) + bytes(range(73))  # 77 bytes exact
        assert len(orig_menu_state) == 77
        (fake_save / "settings.menu_state").write_bytes(orig_menu_state)

        mod_dxgi_v1 = b"MZ_MOD_DXGI_PROXY_V1"
        mod_dxgi_v2 = b"MZ_MOD_DXGI_PROXY_V2_REDEPLOY"
        mod_fsr = b"MZ_AMD_FFX_UPSCALER_DX12"
        (fake_build / "dxgi.dll").write_bytes(mod_dxgi_v1)
        (fake_build / "amd_fidelityfx_upscaler_dx12.dll").write_bytes(mod_fsr)

        mgr = GameDeploymentManager(game_dir=fake_game, save_dir=fake_save, backup_dir=fake_backup)

        # Case 1: No pre-existing dxgi.dll -> deploy -> simulate crash & re-deploy v2 -> modify settings -> restore
        mgr.deploy(
            dxgi_dll=fake_build / "dxgi.dll",
            fsr_dll=fake_build / "amd_fidelityfx_upscaler_dx12.dll",
        )
        assert (fake_game / "dxgi.dll").read_bytes() == mod_dxgi_v1
        assert (fake_game / "amd_fidelityfx_upscaler_dx12.dll").read_bytes() == mod_fsr

        # Simulate game changing settings.menu_state and re-deploying v2 before restore
        (fake_save / "settings.menu_state").write_bytes(b"\xFF" * 77)
        (fake_build / "dxgi.dll").write_bytes(mod_dxgi_v2)
        mgr.deploy(dxgi_dll=fake_build / "dxgi.dll")
        assert (fake_game / "dxgi.dll").read_bytes() == mod_dxgi_v2

        res1 = mgr.restore()
        assert res1["restored"] is True
        assert not (fake_game / "dxgi.dll").exists(), "Non-preexisting dxgi.dll must be removed on restore"
        assert not (fake_game / "amd_fidelityfx_upscaler_dx12.dll").exists()
        assert (fake_save / "settings.menu_state").read_bytes() == orig_menu_state
        assert (fake_game / "d3d12.dll").read_bytes() == scskiller_bytes
        assert all(res1["protected_files_intact"].values())

        # Case 2: Pre-existing third-party dxgi.dll IS present -> must be backed up and restored byte-for-byte
        preexisting_dxgi = b"MZ_PREEXISTING_THIRD_PARTY_DXGI"
        (fake_game / "dxgi.dll").write_bytes(preexisting_dxgi)
        mgr2 = GameDeploymentManager(
            game_dir=fake_game, save_dir=fake_save, backup_dir=tmp_root / "backups2"
        )
        mgr2.deploy(dxgi_dll=fake_build / "dxgi.dll")
        assert (fake_game / "dxgi.dll").read_bytes() == mod_dxgi_v2
        res2 = mgr2.restore()
        assert res2["restored"] is True
        assert (fake_game / "dxgi.dll").read_bytes() == preexisting_dxgi

    print("[game_runner self-test] PASS — verified backup, idempotent deploy, settings & DLL restore in sandbox")
    return 0


# ----------------------------------------------------------------------
# CLI Entry Point
# ----------------------------------------------------------------------
def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="game_runner.py",
        description="Safe proxy DLL deployment, backup/restore & process launcher for Order of the Sinking Star.",
    )
    parser.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR, help=f"Game directory (default: {DEFAULT_GAME_DIR})")
    parser.add_argument("--save-dir", type=Path, default=None, help="Save directory containing settings.menu_state (auto-detected if omitted)")
    parser.add_argument("--backup-dir", type=Path, default=DEFAULT_BACKUP_DIR, help=f"Backup directory (default: {DEFAULT_BACKUP_DIR})")
    parser.add_argument("--pipe", default=DEFAULT_PIPE_NAME, help=f"IPC Named Pipe (default: {DEFAULT_PIPE_NAME})")
    parser.add_argument("--self-test", action="store_true", help="Run isolated temp-directory backup/deploy/restore self-test")

    sub = parser.add_subparsers(dest="subcmd")

    sub.add_parser("status", help="Inspect game folder, backup state, running PID, and IPC ping (read-only)")

    p_dep = sub.add_parser("deploy", help="Back up vanilla state and deploy build/dxgi.dll (+ optional preset INI / FSR DLL)")
    p_dep.add_argument("--dll", type=Path, default=DEFAULT_BUILD_DLL, help=f"Path to proxy dxgi.dll (default: {DEFAULT_BUILD_DLL})")
    p_dep.add_argument("--fsr-dll", type=Path, default=None, help="Optional amd_fidelityfx_upscaler_dx12.dll to deploy")
    p_dep.add_argument("--config", type=Path, default=None, help="Optional mod config file to deploy")
    p_dep.add_argument("--preset", type=str, default=None, help="Preset name from configs/presets/<name>.ini -> deployed as sinking_star_upscaler.ini")

    p_rst = sub.add_parser("restore", help="Restore pre-existing dxgi.dll and user settings.menu_state")
    p_rst.add_argument("--keep-settings", action="store_true", help="Restore DLLs only without reverting settings.menu_state")

    p_run = sub.add_parser("launch", help="Deploy mod, launch sinking_star.exe, wait for IPC ready, monitor, and restore on exit")
    p_run.add_argument("--dll", type=Path, default=DEFAULT_BUILD_DLL, help=f"Path to proxy dxgi.dll (default: {DEFAULT_BUILD_DLL})")
    p_run.add_argument("--fsr-dll", type=Path, default=None, help="Optional amd_fidelityfx_upscaler_dx12.dll to deploy")
    p_run.add_argument("--config", type=Path, default=None, help="Optional mod config file to deploy")
    p_run.add_argument("--graphics", default="Quality", choices=["Automatic", "Very_Performance", "Performance", "Balanced", "Quality"])
    p_run.add_argument("--windowed", action="store_true", help="Launch with -windowed instead of -fullscreen")
    p_run.add_argument("--size", type=int, nargs=2, metavar=("W", "H"), help="Optional -size <W> <H>")
    p_run.add_argument("--extra-arg", action="append", default=[], help="Additional CLI argument for sinking_star.exe")
    p_run.add_argument("--ready-timeout", type=float, default=45.0, help="Seconds to wait for SinkingStarIPC ping")
    p_run.add_argument("--duration", type=float, default=0.0, help="If > 0, run for N seconds then cleanly exit & restore (0 = wait until Ctrl+C or game exit)")
    p_run.add_argument("--no-restore-on-exit", action="store_true", help="Leave mod deployed after game exits")
    p_run.add_argument("--mod-log", type=Path, default=REPO_ROOT / "tmp" / "sinking_star_mod.log", help="Log path for dxgi.dll")

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if not args.subcmd:
        parser.print_help()
        return 1

    mgr = GameDeploymentManager(
        game_dir=args.game_dir,
        save_dir=args.save_dir,
        backup_dir=args.backup_dir,
    )

    try:
        if args.subcmd == "status":
            print(json.dumps(mgr.inspect_status(pipe_name=args.pipe), indent=2, ensure_ascii=False))
            return 0

        if args.subcmd == "deploy":
            extras: dict[str, Path] = {}
            if args.preset:
                preset_path = REPO_ROOT / "configs" / "presets" / f"{args.preset}.ini"
                if not preset_path.is_file():
                    raise GameRunnerError(f"Preset INI not found: '{preset_path}'")
                extras["sinking_star_upscaler.ini"] = preset_path
            res = mgr.deploy(dxgi_dll=args.dll, fsr_dll=args.fsr_dll, config_file=args.config, extra_files=extras or None)
            print(json.dumps(res["active_deployment"], indent=2, ensure_ascii=False))
            return 0

        if args.subcmd == "restore":
            res = mgr.restore(restore_settings=not args.keep_settings)
            print(json.dumps(res, indent=2, ensure_ascii=False))
            return 0

        if args.subcmd == "launch":
            game_args = ["-no_vsync", "-windowed" if args.windowed else "-fullscreen", "-graphics", args.graphics]
            if args.size:
                game_args.extend(["-size", str(args.size[0]), str(args.size[1])])
            game_args.extend(args.extra_arg)

            runner = GameRunner(
                game_dir=args.game_dir,
                save_dir=args.save_dir,
                backup_dir=args.backup_dir,
                dxgi_dll=args.dll,
                fsr_dll=args.fsr_dll,
                config_file=args.config,
                launch_args=game_args,
                pipe_name=args.pipe,
                ipc_ready_timeout=args.ready_timeout,
                restore_on_exit=not args.no_restore_on_exit,
                mod_log_path=args.mod_log,
            )

            stop_requested = False

            def _sig_handler(signum: int, _frame: Any) -> None:
                nonlocal stop_requested
                _ = signum
                stop_requested = True

            old_int = signal.signal(signal.SIGINT, _sig_handler)
            old_term = signal.signal(signal.SIGTERM, _sig_handler)
            try:
                ping_info = runner.start()
                print(json.dumps({"event": "ipc_ready", "ping": ping_info}, ensure_ascii=False), flush=True)
                start_t = time.monotonic()
                while not stop_requested:
                    health = runner.check_health()
                    if not health["running"]:
                        print(json.dumps({"event": "game_exited"}, ensure_ascii=False), flush=True)
                        break
                    if args.duration > 0 and (time.monotonic() - start_t) >= args.duration:
                        print(json.dumps({"event": "duration_elapsed", "seconds": args.duration}, ensure_ascii=False), flush=True)
                        break
                    time.sleep(0.5)
            finally:
                signal.signal(signal.SIGINT, old_int)
                signal.signal(signal.SIGTERM, old_term)
                restore_info = runner.stop()
                if restore_info is not None:
                    print(json.dumps({"event": "restored", "details": restore_info}, ensure_ascii=False), flush=True)
            return 0

        parser.error(f"Unknown subcommand: {args.subcmd}")
        return 2
    except GameRunnerError as exc:
        print(json.dumps({"ok": False, "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
