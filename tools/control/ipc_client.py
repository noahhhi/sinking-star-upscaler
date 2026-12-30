#!/usr/bin/env python3
"""
ipc_client.py — Programmatic Named Pipe IPC client & CLI for Order of the Sinking Star.

Communicates with our injected `dxgi.dll` proxy over `\\\\.\\pipe\\SinkingStarModIPC`
using newline-terminated UTF-8 JSON requests and responses:
    Request:  {"cmd": "<command>", ...}\n
    Response: {"ok": true, "data": ...}\n  or  {"ok": false, "error": "..."}\n

Primary transport uses `pywin32` (`win32file` / `win32pipe` / `pywintypes`), with
automatic retry/backoff across transient pipe-busy / pipe-recreation windows and
a pure-`ctypes` Win32 `kernel32` fallback if `pywin32` is absent.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import socket
import sys
import threading
import time
from typing import Any

if os.name == "nt":
    from ctypes import wintypes
else:  # pragma: no cover - Linux / SteamOS uses TCP loopback transport
    wintypes = None  # type: ignore[assignment]

try:
    import pywintypes
    import win32file
    import win32pipe

    HAS_PYWIN32 = True
except ImportError:  # pragma: no cover - fallback when pywin32 is unavailable
    pywintypes = None  # type: ignore[assignment]
    win32file = None  # type: ignore[assignment]
    win32pipe = None  # type: ignore[assignment]
    HAS_PYWIN32 = False


DEFAULT_PIPE_NAME = os.environ.get(
    "SINKING_STAR_IPC_PIPE",
    r"\\.\pipe\SinkingStarModIPC" if os.name == "nt" else "tcp://127.0.0.1:38917",
)

# Win32 error constants
ERROR_FILE_NOT_FOUND = 2
ERROR_ACCESS_DENIED = 5
ERROR_BROKEN_PIPE = 109
ERROR_SEM_TIMEOUT = 121
ERROR_PIPE_BUSY = 231
ERROR_MORE_DATA = 234
ERROR_PIPE_NOT_CONNECTED = 233

TRANSIENT_PIPE_ERRORS = {
    ERROR_FILE_NOT_FOUND,
    ERROR_PIPE_BUSY,
    ERROR_SEM_TIMEOUT,
    ERROR_PIPE_NOT_CONNECTED,
}

GRAPHICS_MODE_MAP: dict[str, int] = {
    "automatic": 0,
    "auto": 0,
    "0": 0,
    "very_performance": 1,
    "veryperformance": 1,
    "1": 1,
    "performance": 2,
    "perf": 2,
    "2": 2,
    "balanced": 3,
    "3": 3,
    "quality": 4,
    "4": 4,
}

VK_NAME_MAP: dict[str, int] = {
    "BACKSPACE": 0x08,
    "TAB": 0x09,
    "ENTER": 0x0D,
    "RETURN": 0x0D,
    "SHIFT": 0x10,
    "CTRL": 0x11,
    "ALT": 0x12,
    "PAUSE": 0x13,
    "ESC": 0x1B,
    "ESCAPE": 0x1B,
    "SPACE": 0x20,
    "PGUP": 0x21,
    "PGDN": 0x22,
    "END": 0x23,
    "HOME": 0x24,
    "LEFT": 0x25,
    "UP": 0x26,
    "RIGHT": 0x27,
    "DOWN": 0x28,
    "F1": 0x70,
    "F2": 0x71,
    "F3": 0x72,
    "F4": 0x73,
    "F5": 0x74,
    "F6": 0x75,
    "F7": 0x76,
    "F8": 0x77,
    "F9": 0x78,
    "F10": 0x79,
    "F11": 0x7A,
    "F12": 0x7B,
}


class SinkingStarIPCError(RuntimeError):
    """Base exception for SinkingStarModIPC errors."""


class IPCConnectionError(SinkingStarIPCError):
    """Raised when the named pipe cannot be opened or disconnects mid-call."""


class IPCTimeoutError(IPCConnectionError):
    """Raised when connecting or awaiting an IPC response exceeds timeout."""


class IPCCommandError(SinkingStarIPCError):
    """Raised when the mod returns `{"ok": false, "error": "..."}`."""

    def __init__(self, cmd: str, error_msg: str, response: dict[str, Any] | None = None) -> None:
        super().__init__(f"IPC command '{cmd}' failed: {error_msg}")
        self.cmd = cmd
        self.error_msg = error_msg
        self.response = response or {}


def parse_bool_str(val: str | bool) -> bool:
    if isinstance(val, bool):
        return val
    norm = val.strip().lower()
    if norm in ("1", "true", "yes", "on", "enable", "enabled"):
        return True
    if norm in ("0", "false", "no", "off", "disable", "disabled"):
        return False
    raise argparse.ArgumentTypeError(f"Expected boolean value (on/off/true/false/1/0), got '{val}'")


def parse_resolution_pair(val: str) -> tuple[int, int]:
    parts = val.lower().replace(",", "x").split("x")
    if len(parts) != 2:
        raise argparse.ArgumentTypeError(f"Expected WxH resolution (e.g. 2560x1440), got '{val}'")
    try:
        return int(parts[0].strip()), int(parts[1].strip())
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"Invalid resolution '{val}'") from exc


def resolve_graphics_mode(mode: int | str) -> int:
    if isinstance(mode, int):
        if 0 <= mode <= 4:
            return mode
        raise ValueError(f"Graphics mode integer must be in 0..4, got {mode}")
    key = mode.strip().lower().replace("-", "_").replace(" ", "_")
    if key in GRAPHICS_MODE_MAP:
        return GRAPHICS_MODE_MAP[key]
    raise ValueError(
        f"Unknown graphics mode '{mode}'. Valid modes: Automatic(0), Very_Performance(1), "
        f"Performance(2), Balanced(3), Quality(4)."
    )


def resolve_vk_code(vk: int | str) -> int:
    if isinstance(vk, int):
        return vk
    raw = vk.strip()
    if raw.lower().startswith("0x"):
        return int(raw, 16)
    if raw.isdigit():
        return int(raw, 10)
    upper = raw.upper()
    if upper in VK_NAME_MAP:
        return VK_NAME_MAP[upper]
    if len(upper) == 1 and ("A" <= upper <= "Z" or "0" <= upper <= "9"):
        return ord(upper)
    raise ValueError(f"Unrecognized virtual-key specifier: '{vk}'")


class _CtypesPipeTransport:
    """Pure-ctypes Win32 kernel32 Named Pipe fallback if pywin32 is unavailable."""

    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    OPEN_EXISTING = 3
    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

    def __init__(self) -> None:
        self._k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self._k32.CreateFileW.argtypes = [
            wintypes.LPCWSTR,
            wintypes.DWORD,
            wintypes.DWORD,
            wintypes.LPVOID,
            wintypes.DWORD,
            wintypes.DWORD,
            wintypes.HANDLE,
        ]
        self._k32.CreateFileW.restype = wintypes.HANDLE
        self._k32.WaitNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD]
        self._k32.WaitNamedPipeW.restype = wintypes.BOOL
        self._k32.WriteFile.argtypes = [
            wintypes.HANDLE,
            wintypes.LPCVOID,
            wintypes.DWORD,
            ctypes.POINTER(wintypes.DWORD),
            wintypes.LPVOID,
        ]
        self._k32.WriteFile.restype = wintypes.BOOL
        self._k32.FlushFileBuffers.argtypes = [wintypes.HANDLE]
        self._k32.FlushFileBuffers.restype = wintypes.BOOL
        self._k32.ReadFile.argtypes = [
            wintypes.HANDLE,
            wintypes.LPVOID,
            wintypes.DWORD,
            ctypes.POINTER(wintypes.DWORD),
            wintypes.LPVOID,
        ]
        self._k32.ReadFile.restype = wintypes.BOOL
        self._k32.CloseHandle.argtypes = [wintypes.HANDLE]
        self._k32.CloseHandle.restype = wintypes.BOOL

    def open(self, pipe_name: str) -> int:
        handle = self._k32.CreateFileW(
            pipe_name,
            self.GENERIC_READ | self.GENERIC_WRITE,
            0,
            None,
            self.OPEN_EXISTING,
            0,
            None,
        )
        if handle == self.INVALID_HANDLE_VALUE or handle is None:
            err = ctypes.get_last_error()
            raise OSError(err, f"CreateFileW({pipe_name}) failed with WinError {err}")
        return int(handle)

    def wait_pipe(self, pipe_name: str, wait_ms: int) -> None:
        self._k32.WaitNamedPipeW(pipe_name, max(1, int(wait_ms)))

    def write(self, handle: int, payload: bytes) -> None:
        written = wintypes.DWORD(0)
        ok = self._k32.WriteFile(handle, payload, len(payload), ctypes.byref(written), None)
        if not ok:
            err = ctypes.get_last_error()
            raise OSError(err, f"WriteFile failed with WinError {err}")
        self._k32.FlushFileBuffers(handle)

    def read_chunk(self, handle: int, chunk_size: int = 65536) -> bytes:
        buf = ctypes.create_string_buffer(chunk_size)
        read_bytes = wintypes.DWORD(0)
        ok = self._k32.ReadFile(handle, buf, chunk_size, ctypes.byref(read_bytes), None)
        if not ok:
            err = ctypes.get_last_error()
            if err != ERROR_MORE_DATA:
                raise OSError(err, f"ReadFile failed with WinError {err}")
        return buf.raw[: read_bytes.value]

    def close(self, handle: int) -> None:
        self._k32.CloseHandle(handle)


class SinkingStarIPC:
    """
    Client for `\\\\.\\pipe\\SinkingStarModIPC`.

    By default (`persistent=False`), each `request()` opens the pipe, exchanges one
    newline-delimited JSON message, and immediately closes the handle so single-instance
    pipe loops in `dxgi.dll` are never monopolized across independent CLI/tool processes.
    Pass `persistent=True` inside a `with SinkingStarIPC(persistent=True) as ipc:` block
    to reuse a single handle across a tight command burst.
    """

    def __init__(
        self,
        pipe_name: str = DEFAULT_PIPE_NAME,
        connect_timeout: float = 5.0,
        io_timeout: float = 35.0,
        retry_interval: float = 0.05,
        max_retries: int = 3,
        persistent: bool = False,
        use_pywin32: bool = True,
    ) -> None:
        self.pipe_name = pipe_name
        self.connect_timeout = float(connect_timeout)
        self.io_timeout = float(io_timeout)
        self.retry_interval = float(retry_interval)
        self.max_retries = int(max_retries)
        self.persistent = bool(persistent)
        self._is_tcp = pipe_name.startswith("tcp://")
        self._tcp_host = "127.0.0.1"
        self._tcp_port = 38917
        if self._is_tcp:
            hp = pipe_name[len("tcp://"):]
            if ":" in hp:
                h_part, p_part = hp.rsplit(":", 1)
                self._tcp_host = h_part or "127.0.0.1"
                self._tcp_port = int(p_part)
            elif hp:
                self._tcp_host = hp
        self._use_pywin32 = bool(not self._is_tcp and use_pywin32 and HAS_PYWIN32)
        self._ctypes_fallback = None if (self._is_tcp or self._use_pywin32) else _CtypesPipeTransport()

        self._handle: Any = None
        self._rx_buffer = bytearray()
        self._lock = threading.RLock()

    def __enter__(self) -> SinkingStarIPC:
        if self.persistent:
            self.connect()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    # ------------------------------------------------------------------
    # Low-level Win32 pipe lifecycle
    # ------------------------------------------------------------------
    def _extract_winerror(self, exc: BaseException) -> int | None:
        if HAS_PYWIN32 and isinstance(exc, pywintypes.error):
            return int(exc.winerror)
        if isinstance(exc, OSError):
            if getattr(exc, "winerror", None) is not None:
                return int(exc.winerror)
            if exc.errno is not None:
                return int(exc.errno)
        return None

    def _open_handle_once(self) -> Any:
        if self._is_tcp:
            sock = socket.create_connection((self._tcp_host, self._tcp_port), timeout=min(2.0, max(0.2, self.connect_timeout)))
            sock.settimeout(self.io_timeout)
            return sock
        if self._use_pywin32:
            return win32file.CreateFile(
                self.pipe_name,
                win32file.GENERIC_READ | win32file.GENERIC_WRITE,
                0,
                None,
                win32file.OPEN_EXISTING,
                0,
                None,
            )
        assert self._ctypes_fallback is not None
        return self._ctypes_fallback.open(self.pipe_name)

    def _wait_pipe_once(self, wait_ms: int) -> None:
        try:
            if self._use_pywin32:
                win32pipe.WaitNamedPipe(self.pipe_name, max(1, wait_ms))
            else:
                assert self._ctypes_fallback is not None
                self._ctypes_fallback.wait_pipe(self.pipe_name, max(1, wait_ms))
        except Exception:
            time.sleep(min(self.retry_interval, wait_ms / 1000.0))

    def _close_raw_handle(self, handle: Any) -> None:
        if handle is None:
            return
        try:
            if self._is_tcp:
                handle.close()
            elif self._use_pywin32:
                win32file.CloseHandle(handle)
            else:
                assert self._ctypes_fallback is not None
                self._ctypes_fallback.close(handle)
        except Exception:
            pass

    def connect(self, timeout: float | None = None) -> None:
        """Open a handle to the named pipe with retry across BUSY / recreation gaps."""
        with self._lock:
            if self._handle is not None:
                return
            budget = self.connect_timeout if timeout is None else float(timeout)
            deadline = time.monotonic() + max(0.0, budget)
            last_exc: BaseException | None = None

            while True:
                try:
                    self._handle = self._open_handle_once()
                    self._rx_buffer.clear()
                    return
                except Exception as exc:
                    last_exc = exc
                    winerr = self._extract_winerror(exc)
                    now = time.monotonic()
                    if self._is_tcp:
                        if now >= deadline:
                            break
                        time.sleep(min(self.retry_interval, max(0.02, deadline - now)))
                        continue
                    if now >= deadline or (winerr is not None and winerr not in TRANSIENT_PIPE_ERRORS):
                        break
                    remaining_ms = int(max(1.0, min(250.0, (deadline - now) * 1000.0)))
                    if winerr == ERROR_PIPE_BUSY:
                        self._wait_pipe_once(remaining_ms)
                    else:
                        time.sleep(min(self.retry_interval, max(0.005, deadline - now)))

            winerr = self._extract_winerror(last_exc) if last_exc else None
            if winerr in TRANSIENT_PIPE_ERRORS:
                raise IPCTimeoutError(
                    f"Timed out connecting to Named Pipe '{self.pipe_name}' after {budget:.2f}s "
                    f"(last WinError={winerr}: {last_exc})"
                ) from last_exc
            raise IPCConnectionError(
                f"Failed to connect to Named Pipe '{self.pipe_name}': {last_exc}"
            ) from last_exc

    def close(self) -> None:
        with self._lock:
            h, self._handle = self._handle, None
            self._rx_buffer.clear()
            self._close_raw_handle(h)

    def _exchange_line_on_handle(self, handle: Any, line_bytes: bytes, rx_buf: bytearray) -> bytes:
        if self._is_tcp:
            handle.sendall(line_bytes)
            while True:
                nl_idx = rx_buf.find(b"\n")
                if nl_idx != -1:
                    raw_line = bytes(rx_buf[:nl_idx]).rstrip(b"\r")
                    del rx_buf[: nl_idx + 1]
                    return raw_line
                data = handle.recv(65536)
                if not data:
                    raise IPCConnectionError("TCP IPC closed by server before newline terminator")
                rx_buf.extend(data)

        if self._use_pywin32:
            win32file.WriteFile(handle, line_bytes)
            try:
                win32file.FlushFileBuffers(handle)
            except Exception:
                pass
        else:
            assert self._ctypes_fallback is not None
            self._ctypes_fallback.write(handle, line_bytes)

        while True:
            nl_idx = rx_buf.find(b"\n")
            if nl_idx != -1:
                raw_line = bytes(rx_buf[:nl_idx]).rstrip(b"\r")
                del rx_buf[: nl_idx + 1]
                return raw_line

            if self._use_pywin32:
                hr, chunk = win32file.ReadFile(handle, 65536)
                _ = hr
                data = bytes(chunk)
            else:
                assert self._ctypes_fallback is not None
                data = self._ctypes_fallback.read_chunk(handle, 65536)

            if not data:
                raise IPCConnectionError("Named pipe closed by server before newline terminator")
            rx_buf.extend(data)

    def request(
        self,
        cmd: str,
        params: dict[str, Any] | None = None,
        *,
        connect_timeout: float | None = None,
        io_timeout: float | None = None,
        raise_on_error: bool = True,
    ) -> dict[str, Any]:
        """
        Send `{"cmd": cmd, **params}` and parse the JSON response.
        Returns the full response dict `{"ok": bool, "data": ...}` (or raises `IPCCommandError`
        when `ok == False` and `raise_on_error == True`).
        """
        payload_obj: dict[str, Any] = {"cmd": cmd}
        if params:
            for k, v in params.items():
                if v is not None:
                    payload_obj[k] = v
        encoded = (json.dumps(payload_obj, ensure_ascii=False, separators=(",", ":")) + "\n").encode("utf-8")
        eff_io_timeout = self.io_timeout if io_timeout is None else float(io_timeout)

        with self._lock:
            attempts = max(1, self.max_retries)
            last_err: BaseException | None = None

            for attempt in range(attempts):
                ephemeral_handle: Any = None
                try:
                    if self.persistent:
                        if self._handle is None:
                            self.connect(timeout=connect_timeout)
                        active_handle = self._handle
                        active_buf = self._rx_buffer
                    else:
                        # Open dedicated short-lived handle for this request
                        tmp_client = SinkingStarIPC(
                            pipe_name=self.pipe_name,
                            connect_timeout=self.connect_timeout if connect_timeout is None else connect_timeout,
                            io_timeout=eff_io_timeout,
                            retry_interval=self.retry_interval,
                            max_retries=1,
                            persistent=True,
                            use_pywin32=self._use_pywin32,
                        )
                        tmp_client.connect(timeout=connect_timeout)
                        ephemeral_handle = tmp_client._handle
                        tmp_client._handle = None
                        active_handle = ephemeral_handle
                        active_buf = bytearray()

                    result_box: dict[str, Any] = {}

                    def _io_worker() -> None:
                        try:
                            result_box["line"] = self._exchange_line_on_handle(
                                active_handle, encoded, active_buf
                            )
                        except BaseException as worker_exc:
                            result_box["exc"] = worker_exc

                    worker = threading.Thread(target=_io_worker, name="SinkingStarIPC-IO", daemon=True)
                    worker.start()
                    worker.join(timeout=eff_io_timeout)

                    if worker.is_alive():
                        # Close handle to abort blocked synchronous ReadFile/WriteFile
                        if self.persistent:
                            self.close()
                        else:
                            self._close_raw_handle(ephemeral_handle)
                            ephemeral_handle = None
                        raise IPCTimeoutError(
                            f"IPC command '{cmd}' timed out waiting for response after {eff_io_timeout:.1f}s"
                        )

                    if "exc" in result_box:
                        raise result_box["exc"]

                    raw_line: bytes = result_box["line"]
                    try:
                        resp = json.loads(raw_line.decode("utf-8"))
                    except Exception as parse_exc:
                        raise SinkingStarIPCError(
                            f"Malformed JSON response for '{cmd}': {raw_line!r}"
                        ) from parse_exc

                    if not isinstance(resp, dict):
                        raise SinkingStarIPCError(f"Unexpected non-object IPC response: {resp!r}")

                    if raise_on_error and not resp.get("ok", False):
                        raise IPCCommandError(cmd, str(resp.get("error", "unknown error")), resp)
                    return resp

                except (IPCTimeoutError, IPCCommandError):
                    raise
                except Exception as exc:
                    last_err = exc
                    winerr = self._extract_winerror(exc)
                    if self.persistent:
                        self.close()
                    if attempt + 1 < attempts and winerr in (
                        ERROR_BROKEN_PIPE,
                        ERROR_PIPE_NOT_CONNECTED,
                        ERROR_PIPE_BUSY,
                        ERROR_FILE_NOT_FOUND,
                    ):
                        time.sleep(self.retry_interval * (attempt + 1))
                        continue
                    raise IPCConnectionError(
                        f"IPC transport error during '{cmd}': {exc}"
                    ) from exc
                finally:
                    if ephemeral_handle is not None:
                        self._close_raw_handle(ephemeral_handle)

            raise IPCConnectionError(f"IPC command '{cmd}' failed after {attempts} attempts: {last_err}")

    # ------------------------------------------------------------------
    # Typed High-Level Mod Commands
    # ------------------------------------------------------------------
    def ping(self, timeout: float = 2.0) -> dict[str, Any]:
        return self.request("ping", connect_timeout=timeout, io_timeout=max(2.0, timeout))["data"]

    def is_alive(self, timeout: float = 0.5) -> bool:
        try:
            self.ping(timeout=timeout)
            return True
        except SinkingStarIPCError:
            return False

    def wait_ready(
        self,
        timeout: float = 30.0,
        poll_interval: float = 0.25,
        require_build_verified: bool = False,
        require_frames: int = 0,
    ) -> dict[str, Any]:
        deadline = time.monotonic() + timeout
        last_err: Exception | None = None
        while time.monotonic() < deadline:
            try:
                info = self.ping(timeout=min(1.0, max(0.2, deadline - time.monotonic())))
                if require_build_verified and not info.get("build_verified", False):
                    raise SinkingStarIPCError(f"Mod attached (PID={info.get('pid')}) but build_verified is False")
                if int(info.get("frame", 0)) >= require_frames:
                    return info
            except IPCCommandError:
                raise
            except Exception as exc:
                last_err = exc
            time.sleep(poll_interval)
        raise IPCTimeoutError(
            f"SinkingStarIPC did not become ready on '{self.pipe_name}' within {timeout:.1f}s (last error: {last_err})"
        )

    def status(self) -> dict[str, Any]:
        return self.request("status")["data"]

    def get_profile(self) -> dict[str, Any]:
        return self.request("get_profile")["data"]

    def reset_stats(self) -> dict[str, Any]:
        return self.request("reset_stats")["data"]

    def set_graphics(
        self,
        *,
        mode: int | str | None = None,
        render_w: int | None = None,
        render_h: int | None = None,
        msaa: bool | None = None,
        enable_fxaa: bool | None = None,
        reflection_width: int | None = None,
        reflection_height: int | None = None,
        reflection_count: int | None = None,
        volumetric_fog_size: list[int] | tuple[int, int, int] | None = None,
        shadow_size: int | None = None,
        evsm_size: int | None = None,
        ocean_count: int | None = None,
        shore_and_fft_size: int | None = None,
        omni_shadow_resolution: int | None = None,
        spot_shadow_resolution: int | None = None,
        enable_ao: bool | None = None,
        enable_bloom: bool | None = None,
        soft_shadows: bool | None = None,
        enable_local_shadows: bool | None = None,
        clear_overrides: bool | None = None,
        extra: dict[str, Any] | None = None,
    ) -> dict[str, Any]:
        params: dict[str, Any] = {}
        if clear_overrides is not None:
            params["clear_overrides"] = bool(clear_overrides)
        if mode is not None:
            params["mode"] = resolve_graphics_mode(mode)
        if render_w is not None or render_h is not None:
            if render_w is None or render_h is None:
                raise ValueError("Both render_w and render_h must be specified together")
            params["render_w"] = int(render_w)
            params["render_h"] = int(render_h)
        if msaa is not None:
            params["msaa"] = bool(msaa)
        if enable_fxaa is not None:
            params["enable_fxaa"] = bool(enable_fxaa)
        if reflection_width is not None:
            params["reflection_width"] = int(reflection_width)
        if reflection_height is not None:
            params["reflection_height"] = int(reflection_height)
        if reflection_count is not None:
            params["reflection_count"] = int(reflection_count)
        if volumetric_fog_size is not None:
            fog = [int(x) for x in volumetric_fog_size]
            if len(fog) != 3:
                raise ValueError(f"volumetric_fog_size requires 3 ints [x, y, z], got {fog}")
            params["volumetric_fog_size"] = fog
        if shadow_size is not None:
            params["shadow_size"] = int(shadow_size)
        if evsm_size is not None:
            params["evsm_size"] = int(evsm_size)
        if ocean_count is not None:
            params["ocean_count"] = int(ocean_count)
        if shore_and_fft_size is not None:
            params["shore_and_fft_size"] = int(shore_and_fft_size)
        if omni_shadow_resolution is not None:
            params["omni_shadow_resolution"] = int(omni_shadow_resolution)
        if spot_shadow_resolution is not None:
            params["spot_shadow_resolution"] = int(spot_shadow_resolution)
        if enable_ao is not None:
            params["enable_ao"] = bool(enable_ao)
        if enable_bloom is not None:
            params["enable_bloom"] = bool(enable_bloom)
        if soft_shadows is not None:
            params["soft_shadows"] = bool(soft_shadows)
        if enable_local_shadows is not None:
            params["enable_local_shadows"] = bool(enable_local_shadows)
        if extra:
            params.update(extra)
        return self.request("set_graphics", params, io_timeout=max(self.io_timeout, 15.0))["data"]

    def set_upscaler(
        self,
        *,
        mode: str | None = None,
        render_w: int | None = None,
        render_h: int | None = None,
        dlss_preset: str | None = None,
        jitter: bool | None = None,
        jitter_sign_x: float | None = None,
        jitter_sign_y: float | None = None,
        mip_bias: float | str | None = None,
        mip_bias_extra: float | None = None,
        reactive_scale: float | None = None,
        reactive_threshold: float | None = None,
        sharpness: float | None = None,
        use_engine_exposure: bool | None = None,
        reset: bool | None = None,
        dynamic_mv: bool | None = None,
        extra: dict[str, Any] | None = None,
    ) -> dict[str, Any]:
        params: dict[str, Any] = {}
        if mode is not None:
            m = mode.strip().lower()
            if m not in ("off", "dlss", "fsr31", "fsr4"):
                raise ValueError(f"Invalid upscaler mode '{mode}'. Expected off|dlss|fsr31|fsr4.")
            params["mode"] = m
        if render_w is not None or render_h is not None:
            if render_w is None or render_h is None:
                raise ValueError("Both render_w and render_h must be specified together")
            params["render_w"] = int(render_w)
            params["render_h"] = int(render_h)
        if dlss_preset is not None:
            preset = dlss_preset.strip()
            preset_norm = "latest" if preset.lower() == "latest" else preset.upper()
            if preset_norm not in ("J", "K", "L", "M", "latest"):
                raise ValueError(f"Invalid dlss_preset '{dlss_preset}'. Expected J|K|L|M|latest.")
            params["dlss_preset"] = preset_norm
        if jitter is not None:
            params["jitter"] = bool(jitter)
        if jitter_sign_x is not None:
            params["jitter_sign_x"] = float(jitter_sign_x)
        if jitter_sign_y is not None:
            params["jitter_sign_y"] = float(jitter_sign_y)
        if mip_bias is not None:
            if isinstance(mip_bias, str):
                if mip_bias.strip().lower() == "auto":
                    params["mip_bias"] = "auto"
                else:
                    params["mip_bias"] = float(mip_bias)
            else:
                params["mip_bias"] = float(mip_bias)
        if mip_bias_extra is not None:
            params["mip_bias_extra"] = float(mip_bias_extra)
        if reactive_scale is not None:
            params["reactive_scale"] = float(reactive_scale)
        if reactive_threshold is not None:
            params["reactive_threshold"] = float(reactive_threshold)
        if sharpness is not None:
            params["sharpness"] = float(sharpness)
        if use_engine_exposure is not None:
            params["use_engine_exposure"] = bool(use_engine_exposure)
        if reset is not None:
            params["reset"] = bool(reset)
        if dynamic_mv is not None:
            params["dynamic_mv"] = bool(dynamic_mv)
        if extra:
            params.update(extra)
        return self.request("set_upscaler", params, io_timeout=max(self.io_timeout, 15.0))["data"]

    def set_camera(
        self,
        *,
        enabled: bool = True,
        pos: list[float] | tuple[float, float, float] | None = None,
        quat: list[float] | tuple[float, float, float, float] | None = None,
        fov: float | None = None,
        use_menu_em: bool | None = None,
    ) -> dict[str, Any]:
        params: dict[str, Any] = {"enabled": bool(enabled)}
        if pos is not None:
            if len(pos) != 3:
                raise ValueError("pos must have 3 floats [x, y, z]")
            params["pos"] = [float(v) for v in pos]
        if quat is not None:
            if len(quat) != 4:
                raise ValueError("quat must have 4 floats [x, y, z, w]")
            params["quat"] = [float(v) for v in quat]
        if fov is not None:
            params["fov"] = float(fov)
        if use_menu_em is not None:
            params["use_menu_em"] = bool(use_menu_em)
        return self.request("set_camera", params)["data"]

    def camera_sweep(
        self,
        *,
        active: bool = True,
        center_pos: list[float] | tuple[float, float, float] | None = None,
        base_quat: list[float] | tuple[float, float, float, float] | None = None,
        fov: float | None = None,
        mode: str = "pan_yaw",
        amplitude: float | None = None,
        total_frames: int | None = None,
        warmup_frames: int | None = None,
        capture_dir: str | None = None,
        capture_tag: str | None = None,
        capture_every: int | None = None,
        use_menu_em: bool | None = None,
    ) -> dict[str, Any]:
        if mode not in ("pan_yaw", "orbit", "strafe", "zoom"):
            raise ValueError(f"Invalid sweep mode '{mode}'. Expected pan_yaw|orbit|strafe|zoom.")
        params: dict[str, Any] = {"active": bool(active), "mode": mode}
        if center_pos is not None:
            if len(center_pos) != 3:
                raise ValueError("center_pos must have 3 floats [x, y, z]")
            params["center_pos"] = [float(v) for v in center_pos]
        if base_quat is not None:
            if len(base_quat) != 4:
                raise ValueError("base_quat must have 4 floats [x, y, z, w]")
            params["base_quat"] = [float(v) for v in base_quat]
        if fov is not None:
            params["fov"] = float(fov)
        if amplitude is not None:
            params["amplitude"] = float(amplitude)
        if total_frames is not None:
            params["total_frames"] = int(total_frames)
        if warmup_frames is not None:
            params["warmup_frames"] = int(warmup_frames)
        if capture_dir is not None:
            params["capture_dir"] = str(os.path.abspath(capture_dir)) if capture_dir else ""
        if capture_tag is not None:
            params["capture_tag"] = str(capture_tag)
        if capture_every is not None:
            params["capture_every"] = int(capture_every)
        if use_menu_em is not None:
            params["use_menu_em"] = bool(use_menu_em)
        return self.request("camera_sweep", params)["data"]

    def sweep_status(self) -> dict[str, Any]:
        return self.request("sweep_status")["data"]

    def wait_for_sweep(self, timeout: float = 120.0, poll_interval: float = 0.25) -> dict[str, Any]:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            st = self.sweep_status()
            if not st.get("sweep_active", False):
                return st
            time.sleep(poll_interval)
        raise IPCTimeoutError(f"camera_sweep did not complete within {timeout:.1f}s")

    def send_key(self, vk: int | str, hold_ms: int = 80) -> dict[str, Any]:
        vk_code = resolve_vk_code(vk)
        return self.request("send_key", {"vk": vk_code, "hold_ms": int(hold_ms)})["data"]

    def capture_frame(
        self,
        out_dir: str,
        tag: str = "frame",
        count: int = 1,
        include_hdr: bool = False,
        include_debug: bool = False,
    ) -> dict[str, Any]:
        abs_dir = os.path.abspath(out_dir)
        os.makedirs(abs_dir, exist_ok=True)
        params = {
            "out_dir": abs_dir,
            "tag": str(tag),
            "count": int(count),
            "include_hdr": bool(include_hdr),
            "include_debug": bool(include_debug),
        }
        return self.request("capture_frame", params, io_timeout=max(self.io_timeout, 45.0))["data"]

    def load_level(self, level: str) -> dict[str, Any]:
        return self.request("load_level", {"level": str(level)}, io_timeout=max(self.io_timeout, 25.0))["data"]


# ----------------------------------------------------------------------
# Self-Test using a real local Win32 Named Pipe Server
# ----------------------------------------------------------------------
def run_self_test() -> int:
    if not HAS_PYWIN32:
        raise RuntimeError("pywin32 is required on Windows for Named Pipe self-test")

    test_pipe = rf"\\.\pipe\SinkingStarModIPC_SelfTest_{os.getpid()}"
    stop_evt = threading.Event()
    server_ready = threading.Event()
    handled_cmds: list[str] = []

    def _mock_pipe_server() -> None:
        while not stop_evt.is_set():
            hpipe = win32pipe.CreateNamedPipe(
                test_pipe,
                win32pipe.PIPE_ACCESS_DUPLEX,
                win32pipe.PIPE_TYPE_BYTE | win32pipe.PIPE_READMODE_BYTE | win32pipe.PIPE_WAIT,
                win32pipe.PIPE_UNLIMITED_INSTANCES,
                65536,
                65536,
                0,
                None,
            )
            server_ready.set()
            try:
                win32pipe.ConnectNamedPipe(hpipe, None)
            except pywintypes.error as exc:
                if exc.winerror != 535:  # ERROR_PIPE_CONNECTED
                    win32file.CloseHandle(hpipe)
                    continue

            if stop_evt.is_set():
                win32file.CloseHandle(hpipe)
                break

            buf = bytearray()
            try:
                while True:
                    _, chunk = win32file.ReadFile(hpipe, 4096)
                    if not chunk:
                        break
                    buf.extend(chunk)
                    while True:
                        nl = buf.find(b"\n")
                        if nl == -1:
                            break
                        line = bytes(buf[:nl]).rstrip(b"\r").decode("utf-8")
                        del buf[: nl + 1]
                        if not line:
                            continue
                        req = json.loads(line)
                        cmd = req.get("cmd", "")
                        handled_cmds.append(cmd)
                        if cmd == "ping":
                            resp = {"ok": True, "data": {"pid": os.getpid(), "build_verified": True, "frame": 120}}
                        elif cmd == "status":
                            resp = {
                                "ok": True,
                                "data": {
                                    "frame": 124,
                                    "fps": 142.5,
                                    "avg_ms": 7.02,
                                    "display_w": 3840,
                                    "display_h": 2160,
                                    "render_w": 2560,
                                    "render_h": 1440,
                                    "upscaler": {"mode": "dlss", "dlss_preset": "K"},
                                },
                            }
                        elif cmd == "get_profile":
                            resp = {
                                "ok": True,
                                "data": {
                                    "gpu_total_ms": 5.84,
                                    "passes": {"main_opaque": 2.1, "reflections": 0.9, "upscaler": 0.85},
                                    "draw_calls": 1420,
                                    "dispatches": 48,
                                    "frame_stats": {"fps": 142.5, "avg_ms": 7.02, "p99_ms": 8.31},
                                },
                            }
                        elif cmd == "fail_test":
                            resp = {"ok": False, "error": "simulated failure"}
                        else:
                            resp = {"ok": True, "data": {"echo_cmd": cmd, "received": req}}
                        out = (json.dumps(resp) + "\n").encode("utf-8")
                        win32file.WriteFile(hpipe, out)
                        win32file.FlushFileBuffers(hpipe)
            except pywintypes.error:
                pass
            finally:
                try:
                    win32pipe.DisconnectNamedPipe(hpipe)
                except Exception:
                    pass
                win32file.CloseHandle(hpipe)

    srv_thread = threading.Thread(target=_mock_pipe_server, daemon=True)
    srv_thread.start()
    server_ready.wait(timeout=3.0)

    try:
        client = SinkingStarIPC(pipe_name=test_pipe, connect_timeout=2.0, io_timeout=5.0)
        ping_data = client.wait_ready(timeout=2.0, require_build_verified=True, require_frames=10)
        assert ping_data["pid"] == os.getpid()
        assert client.status()["render_w"] == 2560
        prof = client.get_profile()
        assert abs(prof["gpu_total_ms"] - 5.84) < 1e-6

        gfx = client.set_graphics(mode="Quality", render_w=3840, render_h=2160, msaa=False, reflection_count=2)
        assert gfx["received"]["mode"] == 4 and gfx["received"]["msaa"] is False

        up = client.set_upscaler(mode="dlss", render_w=2560, render_h=1440, dlss_preset="K", mip_bias="auto")
        assert up["received"]["dlss_preset"] == "K" and up["received"]["mip_bias"] == "auto"

        # Verify persistent session burst
        with SinkingStarIPC(pipe_name=test_pipe, persistent=True) as burst:
            assert burst.send_key("ENTER")["received"]["vk"] == 0x0D
            assert burst.reset_stats()["echo_cmd"] == "reset_stats"

        # Verify IPCCommandError handling
        try:
            client.request("fail_test")
            raise AssertionError("Expected IPCCommandError was not raised")
        except IPCCommandError as exc:
            assert "simulated failure" in str(exc)

        print(f"[ipc_client self-test] PASS — verified {len(handled_cmds)} commands over {test_pipe}")
        return 0
    finally:
        stop_evt.set()
        try:
            # Poke pipe to wake ConnectNamedPipe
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
        srv_thread.join(timeout=2.0)


# ----------------------------------------------------------------------
# CLI Entry Point
# ----------------------------------------------------------------------
def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="ipc_client.py",
        description="Named Pipe IPC client for Order of the Sinking Star dxgi.dll hook.",
    )
    parser.add_argument("--pipe", default=DEFAULT_PIPE_NAME, help=f"Named pipe path (default: {DEFAULT_PIPE_NAME})")
    parser.add_argument("--timeout", type=float, default=5.0, help="Pipe connection timeout in seconds")
    parser.add_argument("--io-timeout", type=float, default=35.0, help="Command response timeout in seconds")
    parser.add_argument("--compact", action="store_true", help="Print single-line compact JSON output")
    parser.add_argument("--self-test", action="store_true", help="Run local Win32 Named Pipe self-test and exit")

    sub = parser.add_subparsers(dest="subcmd")

    sub.add_parser("ping", help="Ping the injected mod and verify PE build & frame count")
    sub.add_parser("status", help="Query full frame stats, resolution, camera, graphics & upscaler state")
    sub.add_parser("profile", aliases=["get-profile"], help="Query per-pass D3D12 GPU timestamps & frame percentiles")
    sub.add_parser("reset-stats", help="Reset accumulated CPU frame-time & GPU timestamp statistics")
    sub.add_parser("sweep-status", help="Query active camera_sweep progress and captured files")

    p_gfx = sub.add_parser("set-graphics", help="Override graphics settings / internal render resolution")
    p_gfx.add_argument("--mode", help="Preset: Automatic|Very_Performance|Performance|Balanced|Quality (or 0..4)")
    p_gfx.add_argument("--render-res", type=parse_resolution_pair, help="Internal render resolution WxH (e.g. 2560x1440)")
    p_gfx.add_argument("--render-w", type=int, help="Internal render width")
    p_gfx.add_argument("--render-h", type=int, help="Internal render height")
    p_gfx.add_argument("--msaa", type=parse_bool_str, help="Enable/disable hardware MSAA (on/off)")
    p_gfx.add_argument("--fxaa", type=parse_bool_str, help="Enable/disable post-tonemap FXAA (on/off)")
    p_gfx.add_argument("--reflection-res", type=parse_resolution_pair, help="Planar reflection WxH")
    p_gfx.add_argument("--reflection-width", type=int)
    p_gfx.add_argument("--reflection-height", type=int)
    p_gfx.add_argument("--reflection-count", type=int, help="Active planar reflection count (0..4)")
    p_gfx.add_argument("--fog-size", type=int, nargs=3, metavar=("X", "Y", "Z"), help="Volumetric fog grid size")
    p_gfx.add_argument("--shadow-size", type=int, help="Directional sun shadow map resolution")
    p_gfx.add_argument("--evsm-size", type=int, help="EVSM shadow resolution")
    p_gfx.add_argument("--ocean-count", type=int, help="FFT ocean cascade count (0..4)")
    p_gfx.add_argument("--shore-fft-size", type=int, help="Shore & ocean FFT texture resolution")
    p_gfx.add_argument("--omni-shadow-res", type=int, help="Omni light shadow resolution")
    p_gfx.add_argument("--spot-shadow-res", type=int, help="Spot light shadow resolution")
    p_gfx.add_argument("--ao", type=parse_bool_str, help="Enable/disable HBAO (on/off)")
    p_gfx.add_argument("--bloom", type=parse_bool_str, help="Enable/disable bloom (on/off)")
    p_gfx.add_argument("--soft-shadows", type=parse_bool_str, help="Enable/disable PCSS soft shadows (on/off)")
    p_gfx.add_argument("--local-shadows", type=parse_bool_str, help="Enable/disable local shadows (on/off)")
    p_gfx.add_argument("--clear-overrides", action="store_true", help="Clear all active graphics overrides first")

    p_up = sub.add_parser("set-upscaler", help="Configure DLSS / FSR 3.1 / FSR 4 temporal upscaling")
    p_up.add_argument("--mode", choices=["off", "dlss", "fsr31", "fsr4"], help="Upscaler backend")
    p_up.add_argument("--render-res", type=parse_resolution_pair, help="Internal render resolution WxH (e.g. 2560x1440)")
    p_up.add_argument("--render-w", type=int, help="Internal render width")
    p_up.add_argument("--render-h", type=int, help="Internal render height")
    p_up.add_argument("--preset", dest="dlss_preset", help="DLSS Transformer preset: J|K|L|M|latest")
    p_up.add_argument("--jitter", type=parse_bool_str, help="Enable/disable sub-pixel Halton camera jitter")
    p_up.add_argument("--jitter-sign-x", type=float)
    p_up.add_argument("--jitter-sign-y", type=float)
    p_up.add_argument("--mip-bias", help="Texture mip LOD bias float or 'auto'")
    p_up.add_argument("--mip-bias-extra", type=float, help="Additional offset added to auto mip bias")
    p_up.add_argument("--reactive-scale", type=float, help="Reactive mask multiplier")
    p_up.add_argument("--reactive-threshold", type=float, help="Reactive mask threshold")
    p_up.add_argument("--sharpness", type=float, help="Optional sharpness [0.0 .. 1.0]")
    p_up.add_argument("--engine-exposure", type=parse_bool_str, help="Use engine scene_luminance exposure (on/off)")
    p_up.add_argument("--dynamic-mv", type=parse_bool_str, help="Enable dynamic object motion vectors (on/off)")
    p_up.add_argument("--reset", action="store_true", help="Force temporal history reset on next frame")

    p_cam = sub.add_parser("set-camera", help="Lock or release deterministic runtime camera override")
    p_cam.add_argument("--enabled", type=parse_bool_str, default=True, help="Enable/disable camera lock (default: on)")
    p_cam.add_argument("--pos", type=float, nargs=3, metavar=("X", "Y", "Z"), help="Camera world position")
    p_cam.add_argument("--quat", type=float, nargs=4, metavar=("X", "Y", "Z", "W"), help="Camera orientation quaternion")
    p_cam.add_argument("--fov", type=float, help="Vertical FOV in radians")
    p_cam.add_argument("--use-menu-em", action="store_true", help="Target menu 3D background Entity_Manager")

    p_swp = sub.add_parser("camera-sweep", help="Run a deterministic multi-frame camera sweep (with optional capture)")
    p_swp.add_argument("--active", type=parse_bool_str, default=True, help="Start or stop sweep (default: on)")
    p_swp.add_argument("--mode", choices=["pan_yaw", "orbit", "strafe", "zoom"], default="pan_yaw")
    p_swp.add_argument("--center-pos", type=float, nargs=3, metavar=("X", "Y", "Z"))
    p_swp.add_argument("--base-quat", type=float, nargs=4, metavar=("X", "Y", "Z", "W"))
    p_swp.add_argument("--fov", type=float, default=0.8)
    p_swp.add_argument("--amplitude", type=float, default=0.20)
    p_swp.add_argument("--total-frames", type=int, default=60)
    p_swp.add_argument("--warmup-frames", type=int, default=12)
    p_swp.add_argument("--capture-dir", default="", help="Optional directory to capture sweep frames")
    p_swp.add_argument("--capture-tag", default="sweep")
    p_swp.add_argument("--capture-every", type=int, default=1)
    p_swp.add_argument("--use-menu-em", action="store_true")
    p_swp.add_argument("--wait", action="store_true", help="Block until sweep finishes and print final sweep_status")

    p_cap = sub.add_parser("capture", aliases=["capture-frame"], help="Capture lossless PNG frame(s) from D3D12")
    p_cap.add_argument("--out-dir", default="captures", help="Destination directory (default: ./captures)")
    p_cap.add_argument("--tag", default="frame", help="Filename prefix tag")
    p_cap.add_argument("--count", type=int, default=1, help="Number of consecutive frames to capture")
    p_cap.add_argument("--include-hdr", action="store_true", help="Also dump pre-tonemap linear HDR buffer")
    p_cap.add_argument("--include-debug", action="store_true", help="Also dump depth / motion-vector / reactive debug views")

    p_key = sub.add_parser("send-key", help="Send a virtual key press to the game window")
    p_key.add_argument("vk", help="VK integer, hex (0x0D), or key name (ENTER, ESCAPE, SPACE, F1..F12)")
    p_key.add_argument("--hold-ms", type=int, default=80, help="Key hold duration in milliseconds")

    p_lvl = sub.add_parser("load-level", help="Trigger in-engine level load (e.g. overworld, intro)")
    p_lvl.add_argument("level", help="Target level name")

    p_raw = sub.add_parser("raw", help="Send an arbitrary JSON command payload")
    p_raw.add_argument("cmd", help="IPC command string")
    p_raw.add_argument("--params", default="{}", help="JSON dictionary of extra fields")

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if not args.subcmd:
        parser.print_help()
        return 1

    ipc = SinkingStarIPC(
        pipe_name=args.pipe,
        connect_timeout=args.timeout,
        io_timeout=args.io_timeout,
    )

    try:
        cmd = args.subcmd
        if cmd == "ping":
            data = ipc.ping(timeout=args.timeout)
        elif cmd == "status":
            data = ipc.status()
        elif cmd in ("profile", "get-profile"):
            data = ipc.get_profile()
        elif cmd == "reset-stats":
            data = ipc.reset_stats()
        elif cmd == "sweep-status":
            data = ipc.sweep_status()
        elif cmd == "set-graphics":
            rw, rh = args.render_res if args.render_res else (args.render_w, args.render_h)
            ref_w, ref_h = (
                args.reflection_res
                if args.reflection_res
                else (args.reflection_width, args.reflection_height)
            )
            data = ipc.set_graphics(
                mode=args.mode,
                render_w=rw,
                render_h=rh,
                msaa=args.msaa,
                enable_fxaa=args.fxaa,
                reflection_width=ref_w,
                reflection_height=ref_h,
                reflection_count=args.reflection_count,
                volumetric_fog_size=args.fog_size,
                shadow_size=args.shadow_size,
                evsm_size=args.evsm_size,
                ocean_count=args.ocean_count,
                shore_and_fft_size=args.shore_fft_size,
                omni_shadow_resolution=args.omni_shadow_res,
                spot_shadow_resolution=args.spot_shadow_res,
                enable_ao=args.ao,
                enable_bloom=args.bloom,
                soft_shadows=args.soft_shadows,
                enable_local_shadows=args.local_shadows,
                clear_overrides=True if args.clear_overrides else None,
            )
        elif cmd == "set-upscaler":
            rw, rh = args.render_res if args.render_res else (args.render_w, args.render_h)
            data = ipc.set_upscaler(
                mode=args.mode,
                render_w=rw,
                render_h=rh,
                dlss_preset=args.dlss_preset,
                jitter=args.jitter,
                jitter_sign_x=args.jitter_sign_x,
                jitter_sign_y=args.jitter_sign_y,
                mip_bias=args.mip_bias,
                mip_bias_extra=args.mip_bias_extra,
                reactive_scale=args.reactive_scale,
                reactive_threshold=args.reactive_threshold,
                sharpness=args.sharpness,
                use_engine_exposure=args.engine_exposure,
                dynamic_mv=args.dynamic_mv,
                reset=True if args.reset else None,
            )
        elif cmd == "set-camera":
            data = ipc.set_camera(
                enabled=args.enabled,
                pos=args.pos,
                quat=args.quat,
                fov=args.fov,
                use_menu_em=True if args.use_menu_em else None,
            )
        elif cmd == "camera-sweep":
            data = ipc.camera_sweep(
                active=args.active,
                center_pos=args.center_pos,
                base_quat=args.base_quat,
                fov=args.fov,
                mode=args.mode,
                amplitude=args.amplitude,
                total_frames=args.total_frames,
                warmup_frames=args.warmup_frames,
                capture_dir=args.capture_dir,
                capture_tag=args.capture_tag,
                capture_every=args.capture_every,
                use_menu_em=True if args.use_menu_em else None,
            )
            if args.wait and args.active:
                data = ipc.wait_for_sweep(timeout=max(args.io_timeout, args.total_frames * 0.5 + 15.0))
        elif cmd in ("capture", "capture-frame"):
            data = ipc.capture_frame(
                out_dir=args.out_dir,
                tag=args.tag,
                count=args.count,
                include_hdr=args.include_hdr,
                include_debug=args.include_debug,
            )
        elif cmd == "send-key":
            data = ipc.send_key(args.vk, hold_ms=args.hold_ms)
        elif cmd == "load-level":
            data = ipc.load_level(args.level)
        elif cmd == "raw":
            extra_params = json.loads(args.params)
            if not isinstance(extra_params, dict):
                raise ValueError("--params must decode to a JSON object")
            data = ipc.request(args.cmd, extra_params)["data"]
        else:
            parser.error(f"Unhandled subcommand: {cmd}")
            return 2

        if args.compact:
            print(json.dumps(data, ensure_ascii=False))
        else:
            print(json.dumps(data, indent=2, ensure_ascii=False))
        return 0
    except SinkingStarIPCError as exc:
        print(json.dumps({"ok": False, "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
