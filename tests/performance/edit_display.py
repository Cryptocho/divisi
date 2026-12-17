#!/usr/bin/env python3
"""Opt-in GUI gesture-to-visible-cutoff timing on private 2560x1440 Xvfb."""
from __future__ import annotations

import argparse
import array
import ctypes
import hashlib
import json
import math
import os
import signal
import stat
import subprocess
import tempfile
import sys
import time
from collections import deque
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / "tests/workflow"
PIPEWIRE_RUNNER = ROOT / "tests/pipewire/run-private.sh"
sys.path.insert(0, str(ROOT / "tests"))
from workflow.paths import OUTPUT_DIR  # noqa: E402

OUT_ROOT = OUTPUT_DIR / "performance/edit-display"
SCREEN = (2560, 1440, 24)
AF_UNIX_SUN_PATH_BYTES = 108  # Linux sun_path includes the trailing NUL byte.
RATE, QUANTUM = 48_000, 128
TRACK = "demo.chord_bus"
DEVICE, PARAM = "demo.chord_bus.filter", "cutoff"
ADDRESS = f"{DEVICE}/{PARAM}"
DIAL, READOUT = f"dial:{ADDRESS}", f"dialValue:{ADDRESS}"
DRAG_PIXELS = 16
POLL_MS, STABLE_SAMPLES, PIXEL_TIMEOUT_MS = 1.0, 3, 500

sys.dont_write_bytecode = True
sys.path.insert(0, str(WORKFLOW))
import no_agent as workflow  # noqa: E402
from workflowctl import DebugBridgeClient  # noqa: E402


class PixelUnavailable(RuntimeError):
    pass


def require(ok: bool, message: str) -> None:
    if not ok:
        raise RuntimeError(message)


def private_dir(path: Path) -> None:
    if path.is_symlink() or path.exists():
        raise FileExistsError(f"refusing to reuse private path: {path}")
    path.mkdir(mode=0o700)


def reject_symlink_components(path: Path) -> None:
    current = Path(path.anchor)
    for part in path.parts[1:]:
        current /= part
        if current.is_symlink():
            raise ValueError(f"refusing symlink path component: {current}")


def create_debug_socket_path() -> tuple[Path, Path]:
    runtime = Path(os.environ["XDG_RUNTIME_DIR"])
    reject_symlink_components(runtime)
    if not runtime.is_absolute() or not runtime.is_dir() or runtime.is_symlink():
        raise RuntimeError("private test runtime is not a real directory")
    if runtime.stat().st_mode & 0o077:
        raise RuntimeError("private test runtime permissions are not restricted")
    socket_dir = Path(tempfile.mkdtemp(prefix="d-", dir=runtime))
    try:
        socket_path = socket_dir / "s"
        encoded_length = len(os.fsencode(socket_path))
        if encoded_length + 1 > AF_UNIX_SUN_PATH_BYTES:
            raise ValueError(
                "private DebugBridge socket path exceeds the AF_UNIX limit "
                f"({encoded_length} encoded bytes plus NUL)")
        if socket_path.is_symlink() or socket_path.exists():
            raise FileExistsError(f"refusing to reuse DebugBridge socket: {socket_path}")
        return socket_dir, socket_path
    except BaseException:
        try:
            socket_dir.rmdir()
        except OSError:
            pass
        raise


def cleanup_debug_socket(socket_dir: Path, socket_path: Path) -> dict[str, Any]:
    cleanup: dict[str, Any] = {
        "socket_removed": False, "socket_absent": False, "directory_removed": False}
    try:
        socket_info = socket_path.lstat()
    except FileNotFoundError:
        cleanup["socket_absent"] = True
    else:
        if stat.S_ISSOCK(socket_info.st_mode):
            try:
                socket_path.unlink()
                cleanup["socket_removed"] = True
            except FileNotFoundError:
                cleanup["socket_absent"] = True
            except OSError as error:
                cleanup["socket_error"] = str(error)
        else:
            cleanup["socket_error"] = "refusing to unlink a non-socket path"
    try:
        socket_dir.rmdir()
        cleanup["directory_removed"] = True
    except FileNotFoundError:
        cleanup["directory_removed"] = True
    except OSError as error:
        cleanup["directory_error"] = str(error)
    return cleanup


def prepare_output(requested: Path | None) -> tuple[Path, Path]:
    if requested is None:
        base = OUT_ROOT
        reject_symlink_components(base)
        base.mkdir(parents=True, exist_ok=True)
        reject_symlink_components(base)
        run_dir = Path(tempfile.mkdtemp(prefix="edit-display-run-", dir=base))
        return run_dir, run_dir / "report.json"
    output = Path(os.path.abspath(requested.expanduser()))
    reject_symlink_components(output)
    if output.is_symlink() or output.exists():
        raise ValueError(f"refusing existing --output path: {output}")
    if not output.parent.is_dir():
        raise ValueError(f"--output parent must already exist: {output.parent}")
    run_dir = Path(tempfile.mkdtemp(prefix="edit-display-run-", dir=output.parent))
    return run_dir, output


def write_json(path: Path, data: dict[str, Any]) -> None:
    if path.is_symlink() or path.exists():
        raise FileExistsError(f"refusing to overwrite report path: {path}")
    fd, temp_name = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    temp = Path(temp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            json.dump(data, stream, ensure_ascii=False, indent=2)
            stream.write("\n")
        os.link(temp, path)
    finally:
        temp.unlink(missing_ok=True)


def guard_private_pipewire() -> None:
    root = Path(os.environ.get("DIVISI_PRIVATE_ROOT", "/")).resolve()
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR", "/")).resolve()
    require(os.environ.get("DIVISI_PRIVATE_BUS") == "1" and
            os.environ.get("DIVISI_PRIVATE_PIPEWIRE") == "1" and
            os.environ.get("PIPEWIRE_REMOTE") == "pipewire-0" and
            runtime == root / "runtime" and
            Path(os.environ.get("PIPEWIRE_RUNTIME_DIR", "/")).resolve() == runtime and
            (root / "pipewire.conf").is_file(),
            "run through tests/pipewire/run-private.sh; refusing a non-private audio graph")
    require(not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"),
            "refusing an inherited user display")


class _ImageFunctions(ctypes.Structure):
    _fields_ = [("create", ctypes.c_void_p), ("destroy", ctypes.c_void_p),
                ("get_pixel", ctypes.c_void_p), ("put_pixel", ctypes.c_void_p),
                ("sub_image", ctypes.c_void_p), ("add_pixel", ctypes.c_void_p)]


class _Image(ctypes.Structure):
    _fields_ = [("width", ctypes.c_int), ("height", ctypes.c_int),
                ("xoffset", ctypes.c_int), ("format", ctypes.c_int),
                ("data", ctypes.c_void_p), ("byte_order", ctypes.c_int),
                ("bitmap_unit", ctypes.c_int), ("bitmap_bit_order", ctypes.c_int),
                ("bitmap_pad", ctypes.c_int), ("depth", ctypes.c_int),
                ("bytes_per_line", ctypes.c_int), ("bits_per_pixel", ctypes.c_int),
                ("red_mask", ctypes.c_ulong), ("green_mask", ctypes.c_ulong),
                ("blue_mask", ctypes.c_ulong), ("obdata", ctypes.c_void_p),
                ("functions", _ImageFunctions)]


class XvfbProbe:
    """Read one app-window crop with XGetImage and send held XTEST motion."""

    def __init__(self, auth: dict[str, str], window: int, crop: dict[str, float]) -> None:
        try:
            self.x = ctypes.CDLL("libX11.so.6")
            self.xt = ctypes.CDLL("libXtst.so.6")
            self._signatures()
        except (OSError, AttributeError) as error:
            raise PixelUnavailable(f"X11/XTEST pixel API unavailable: {error}") from error
        old = {key: os.environ.get(key) for key in ("DISPLAY", "XAUTHORITY")}
        try:
            os.environ.update(auth)
            self.d = self.x.XOpenDisplay(auth["DISPLAY"].encode())
        finally:
            for key, value in old.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value
        if not self.d:
            raise PixelUnavailable("cannot open the launched app's private Xvfb")
        self.down = False
        self.screen = self.x.XDefaultScreen(self.d)
        self.root = self.x.XDefaultRootWindow(self.d)
        self.window = window
        if (self.x.XDisplayWidth(self.d, self.screen), self.x.XDisplayHeight(self.d, self.screen)) != SCREEN[:2]:
            self.close()
            raise PixelUnavailable("private Xvfb is not 2560x1440")
        eb, er, major, minor = (ctypes.c_int() for _ in range(4))
        if not self.xt.XTestQueryExtension(self.d, *(ctypes.byref(v) for v in (eb, er, major, minor))):
            self.close()
            raise PixelUnavailable("private Xvfb has no XTEST extension")
        self.xtest_version = [major.value, minor.value]
        root, wx, wy, ww, wh, border, depth = (ctypes.c_ulong(), ctypes.c_int(), ctypes.c_int(),
            ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint())
        if not self.x.XGetGeometry(self.d, window, ctypes.byref(root), ctypes.byref(wx),
                                   ctypes.byref(wy), ctypes.byref(ww), ctypes.byref(wh),
                                   ctypes.byref(border), ctypes.byref(depth)):
            self.close()
            raise PixelUnavailable("cannot inspect the launched app window")
        self.window_size = [ww.value, wh.value]
        rx, ry, child = ctypes.c_int(), ctypes.c_int(), ctypes.c_ulong()
        if not self.x.XTranslateCoordinates(self.d, window, self.root, 0, 0,
                                            ctypes.byref(rx), ctypes.byref(ry), ctypes.byref(child)):
            self.close()
            raise PixelUnavailable("cannot map app-window coordinates to private Xvfb")
        self.origin = (rx.value, ry.value)
        self.cx, self.cy = math.floor(crop["x"]), math.floor(crop["y"])
        self.cw = math.ceil(crop["x"] + crop["width"]) - self.cx
        self.ch = math.ceil(crop["y"] + crop["height"]) - self.cy
        if (self.cw < 1 or self.ch < 1 or self.cw > 512 or self.ch > 96 or
                self.cx < 0 or self.cy < 0 or self.cx + self.cw > ww.value or self.cy + self.ch > wh.value):
            self.close()
            raise PixelUnavailable(f"parameter readout crop is outside the app window: {crop!r}")
        self.captures, self.last_capture, self.max_gap_ns = 0, None, 0
        self.format: dict[str, int] = {}

    def _signatures(self) -> None:
        x = self.x
        x.XOpenDisplay.argtypes = [ctypes.c_char_p]; x.XOpenDisplay.restype = ctypes.c_void_p
        x.XDefaultScreen.argtypes = [ctypes.c_void_p]; x.XDefaultScreen.restype = ctypes.c_int
        x.XDefaultRootWindow.argtypes = [ctypes.c_void_p]; x.XDefaultRootWindow.restype = ctypes.c_ulong
        x.XDisplayWidth.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XDisplayWidth.restype = ctypes.c_int
        x.XDisplayHeight.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XDisplayHeight.restype = ctypes.c_int
        x.XGetGeometry.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_uint),
            ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint)]
        x.XGetGeometry.restype = ctypes.c_int
        x.XTranslateCoordinates.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong,
            ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_ulong)]
        x.XTranslateCoordinates.restype = ctypes.c_int
        x.XGetImage.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
            ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong, ctypes.c_int]
        x.XGetImage.restype = ctypes.POINTER(_Image)
        x.XFlush.argtypes = [ctypes.c_void_p]; x.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        x.XCloseDisplay.argtypes = [ctypes.c_void_p]
        t = self.xt
        t.XTestQueryExtension.argtypes = [ctypes.c_void_p] + [ctypes.POINTER(ctypes.c_int)] * 4
        t.XTestQueryExtension.restype = ctypes.c_int
        t.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
                                            ctypes.c_int, ctypes.c_ulong]
        t.XTestFakeMotionEvent.restype = ctypes.c_int
        t.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
        t.XTestFakeButtonEvent.restype = ctypes.c_int

    def point(self, scene_x: float, scene_y: float) -> tuple[int, int]:
        return self.origin[0] + round(scene_x), self.origin[1] + round(scene_y)

    def move(self, x: int, y: int) -> None:
        if not self.xt.XTestFakeMotionEvent(self.d, self.screen, x, y, 0):
            raise PixelUnavailable("XTEST motion failed")
        self.x.XFlush(self.d)

    def press(self) -> None:
        if not self.xt.XTestFakeButtonEvent(self.d, 1, 1, 0):
            raise PixelUnavailable("XTEST button press failed")
        self.down = True
        self.x.XFlush(self.d)
        self.x.XSync(self.d, 0)

    def release(self) -> None:
        if self.d and self.down:
            self.xt.XTestFakeButtonEvent(self.d, 1, 0, 0)
            self.x.XFlush(self.d)
            self.down = False

    def capture(self) -> tuple[str, int]:
        image = self.x.XGetImage(self.d, self.window, self.cx, self.cy, self.cw, self.ch,
                                 ctypes.c_ulong(-1).value, 2)  # ZPixmap from this app window only.
        if not image:
            raise PixelUnavailable("XGetImage failed for the cutoff readout crop")
        try:
            view = image.contents
            if not view.functions.get_pixel or not view.functions.destroy:
                raise PixelUnavailable("XGetImage did not expose usable pixel/destruction functions")
            bpp = (view.bits_per_pixel + 7) // 8
            if not view.data or view.xoffset != 0 or bpp not in (1, 2, 3, 4):
                raise PixelUnavailable("XGetImage returned an unsupported pixel layout")
            row_bytes = self.cw * bpp
            if view.bytes_per_line < row_bytes:
                raise PixelUnavailable("XGetImage row is shorter than the requested crop")
            get_pixel = ctypes.CFUNCTYPE(ctypes.c_ulong, ctypes.POINTER(_Image),
                                         ctypes.c_int, ctypes.c_int)(view.functions.get_pixel)
            pixels = array.array("Q", (get_pixel(image, px, py)
                                       for py in range(self.ch) for px in range(self.cw)))
            if pixels.itemsize != 8:
                raise PixelUnavailable("host pixel word size is unsupported")
            signature = hashlib.blake2s(pixels.tobytes(), digest_size=16).hexdigest()
            self.format = {"depth": view.depth, "bits_per_pixel": view.bits_per_pixel}
        finally:
            destroy = image.contents.functions.destroy
            if destroy:
                ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(_Image))(destroy)(image)
        now = time.monotonic_ns()
        if self.last_capture is not None:
            self.max_gap_ns = max(self.max_gap_ns, now - self.last_capture)
        self.last_capture = now
        self.captures += 1
        return signature, now

    def close(self) -> None:
        if self.d:
            self.release()
            self.x.XCloseDisplay(self.d)
            self.d = None


def private_window(auth: dict[str, str], pid: int) -> tuple[int, str]:
    env = workflow.minimal_env()
    env.update(auth)
    try:
        search = workflow.command(["xdotool", "search", "--onlyvisible", "--pid", str(pid)],
                                  env=env, timeout=10)
    except OSError as error:
        raise PixelUnavailable(f"cannot query the private Xvfb window: {error}") from error
    windows = [line.strip() for line in search.stdout.splitlines() if line.strip().isdigit()]
    for candidate in reversed(windows):
        owner = workflow.command(["xdotool", "getwindowpid", candidate], env=env, timeout=10)
        if owner.returncode == 0 and owner.stdout.strip() == str(pid):
            title = workflow.command(["xdotool", "getwindowname", candidate], env=env, timeout=10)
            return int(candidate), title.stdout.strip()
    raise PixelUnavailable(f"no visible app window in the launched private Xvfb: {search.stdout!r}")


def stable_crop(probe: XvfbProbe, *, exact: str | None = None,
                changed_from: str | None = None, timeout_ms: int = 2500) -> str:
    previous, count = None, 0
    deadline = time.monotonic_ns() + timeout_ms * 1_000_000
    while time.monotonic_ns() < deadline:
        signature, _ = probe.capture()
        valid = (exact is None or signature == exact) and (changed_from is None or signature != changed_from)
        count = count + 1 if valid and signature == previous else (1 if valid else 0)
        previous = signature if valid else None
        if count >= STABLE_SAMPLES:
            return signature
        time.sleep(POLL_MS / 1000.0)
    raise PixelUnavailable("XGetImage crop did not show the requested stable endpoint")


def cutoff_value(bridge: DebugBridgeClient) -> dict[str, Any]:
    fields = workflow.read_item(bridge, READOUT, ["value", "display"])
    try:
        return {"value": float(fields["value"]), "display": str(fields["display"])}
    except (KeyError, TypeError, ValueError) as error:
        raise PixelUnavailable(f"the actual cutoff readout is not readable: {fields!r}") from error


def summary(values: list[float]) -> dict[str, Any]:
    if not values:
        return {"sample_count": 0, "p50_ms": None, "p95_ms": None, "max_ms": None}
    values = sorted(values)
    pick = lambda p: values[min(len(values) - 1, max(0, math.ceil(p * len(values)) - 1))]
    return {"sample_count": len(values), "p50_ms": pick(0.50),
            "p95_ms": pick(0.95), "max_ms": values[-1]}


class PixelTracker:
    def __init__(self, signatures: dict[str, str], events: list[dict[str, Any]]) -> None:
        self.by_signature = {value: key for key, value in signatures.items()}
        self.events = events
        self.pending: deque[dict[str, Any]] = deque()
        self.current = "A"
        self.candidate, self.stable = None, 0
        self.latencies: list[float] = []
        self.coalesced = 0

    def add(self, event: dict[str, Any]) -> None:
        self.pending.append(event)

    def sample(self, signature: str, timestamp_ns: int) -> None:
        target = self.by_signature.get(signature)
        if target is None or target == self.current:
            self.candidate, self.stable = None, 0
            return
        self.stable = self.stable + 1 if target == self.candidate else 1
        self.candidate = target
        if self.stable < STABLE_SAMPLES:
            return
        self.current, self.candidate, self.stable = target, None, 0
        matching = [index for index, item in enumerate(self.pending) if item["target"] == target]
        if not matching:
            return
        matched_index = matching[-1]
        for _ in range(matched_index):
            missed = self.pending.popleft()
            missed.update(status="missed", reason="intervening target was not stably visible")
            self.coalesced += 1
        matched = self.pending.popleft()
        latency = (timestamp_ns - matched["started_ns"]) / 1_000_000.0
        matched.update(status="visible", latency_ms=latency)
        self.latencies.append(latency)

    def finish(self) -> None:
        while self.pending:
            self.pending.popleft().update(status="missed", reason="target not stable before observation deadline")


def run_private(args: argparse.Namespace, out: Path, binary: Path) -> dict[str, Any]:
    private = out / "private"
    for path in (private, private / "home", private / "xdg", private / "xdg/config",
                 private / "xdg/data", private / "xdg/cache", private / "xdg/state"):
        private_dir(path)
    debug_socket_dir, debug_socket = create_debug_socket_path()
    gateway_socket = private / "gateway-runtime" / "gateway.sock"
    log_path = out / "desktop.log"
    proc = bridge = probe = None
    app_pid = None
    log = None
    result: dict[str, Any] = {"status": "failed"}
    close_result: dict[str, Any] = {"requested": False}
    try:
        env = workflow.phase_env("edit-display", out)
        env.update(QT_QPA_PLATFORM="xcb", QT_SCALE_FACTOR="1", QSG_RHI_BACKEND="opengl",
                   LIBGL_ALWAYS_SOFTWARE="1", DIVISI_DEV_BRIDGE="1")
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QUICK_BACKEND"):
            env.pop(key, None)
        app_args = [str(binary), "--demo", "--debug-socket", str(debug_socket)]
        command = ["xvfb-run", "-a", "-s",
                   f"-screen 0 {SCREEN[0]}x{SCREEN[1]}x{SCREEN[2]}", *app_args]
        log = log_path.open("wb")
        os.chmod(log_path, 0o600)
        nodes = workflow.call(["pw-cli", "ls", "Node"], timeout=10)
        require("divisi-test-sink" in nodes, "private PipeWire null sink is missing")
        workflow.call(["pw-metadata", "-n", "settings", "0", "clock.force-rate",
                       str(RATE), "Spa:Int"], timeout=10)
        workflow.call(["pw-metadata", "-n", "settings", "0", "clock.force-quantum",
                       str(QUANTUM), "Spa:Int"], timeout=10)
        proc = subprocess.Popen(command, cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
                                stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        def connect() -> DebugBridgeClient:
            if proc and proc.poll() is not None:
                raise RuntimeError(f"xvfb-run exited early ({proc.returncode})")
            return DebugBridgeClient(str(debug_socket), timeout=2)

        bridge = workflow.wait_until(connect, 45, "DebugBridge", proc)

        def ready() -> bool:
            project = workflow.controller_stats(bridge).get("project", {})
            return bool(project.get("loading") is False and project.get("projectName") and
                        bridge.request("bounds", objectName=f"track:{TRACK}").get("visible"))

        workflow.wait_until(ready, 45, "private demo project", proc)
        engine = workflow.wait_until(lambda: _private_audio_ready(bridge), 40,
                                     "private 48kHz/128-frame PipeWire output", proc)
        app = workflow.app_process_for(binary, debug_socket)
        require(app, "could not identify the desktop launched in private Xvfb")
        app_pid = int(app[0]["pid"])
        argv = app[0]["argv"]
        require("--socket" not in argv and not any(arg in {"--agent", "--mcp"} for arg in argv),
                f"Gateway/Agent/SDK unexpectedly enabled: {argv!r}")
        require(not gateway_socket.exists(), f"unexpected Gateway socket: {gateway_socket}")
        auth = workflow.private_window_environment(app_pid)
        window, title = private_window(auth, app_pid)

        bridge.request("click", objectName=f"track:{TRACK}")
        dial = bridge.request("bounds", objectName=DIAL)
        readout = bridge.request("bounds", objectName=READOUT)
        dial_rect, crop = dial.get("bounds", {}), readout.get("bounds", {})
        require(dial.get("visible") and dial.get("enabled") and float(dial.get("height", 0)) > 60,
                f"cutoff dial is not editable: {dial!r}")
        require(readout.get("visible") and crop.get("width", 0) > 0 and crop.get("height", 0) > 0,
                f"cutoff value is not visibly inspectable: {readout!r}")
        probe = XvfbProbe(auth, window, crop)
        mouse_x = round(float(dial_rect["x"]) + float(dial["width"]) / 2)
        mouse_y = round(float(dial_rect["y"]) + float(dial["height"]) * 0.55)
        px, py = probe.point(mouse_x, mouse_y)
        probe.move(px, py)
        probe.press()
        bridge.request("waitFrame", timeoutMs=3000)
        endpoint_a = stable_crop(probe)
        value_a = cutoff_value(bridge)
        probe.move(px, py - DRAG_PIXELS)
        endpoint_b = stable_crop(probe, changed_from=endpoint_a, timeout_ms=PIXEL_TIMEOUT_MS)
        value_b = cutoff_value(bridge)
        if (endpoint_a == endpoint_b or value_a["display"] == value_b["display"] or
                math.isclose(value_a["value"], value_b["value"], rel_tol=0, abs_tol=1e-9)):
            raise PixelUnavailable("readable cutoff endpoints did not produce distinct XGetImage pixels")
        probe.move(px, py)
        stable_crop(probe, exact=endpoint_a, timeout_ms=PIXEL_TIMEOUT_MS)
        returned_a = cutoff_value(bridge)
        if (returned_a["display"] != value_a["display"] or
                not math.isclose(returned_a["value"], value_a["value"], rel_tol=0, abs_tol=0.1)):
            raise PixelUnavailable("held-drag calibration failed to return to endpoint A")

        endpoints = {"A": {**value_a, "crop_signature": endpoint_a},
                     "B": {**value_b, "crop_signature": endpoint_b}}
        events: list[dict[str, Any]] = []
        tracker = PixelTracker({"A": endpoint_a, "B": endpoint_b}, events)
        interval_ns = int(1_000_000_000 / args.rate_hz)
        schedule_start = time.monotonic_ns()
        starts, lateness = [], []
        for index in range(args.iterations):
            due = schedule_start + index * interval_ns
            while time.monotonic_ns() < due:
                time.sleep(min(POLL_MS / 1000, max(0.0001, (due - time.monotonic_ns()) / 1e9)))
            started = time.monotonic_ns()
            target = "B" if index % 2 == 0 else "A"
            event = {"index": index, "target": target,
                     "target_value": endpoints[target]["value"],
                     "target_display": endpoints[target]["display"],
                     "started_ns": started, "status": "pending"}
            events.append(event)
            tracker.add(event)
            starts.append(started)
            lateness.append(max(0.0, (started - due) / 1e6))
            target_y = py - DRAG_PIXELS if target == "B" else py
            if not probe.xt.XTestFakeMotionEvent(probe.d, probe.screen, px, target_y, 0):
                raise PixelUnavailable("XTEST motion failed during the measured drag stream")
            probe.x.XFlush(probe.d)
            next_due = schedule_start + (index + 1) * interval_ns
            while time.monotonic_ns() < next_due:
                signature, seen = probe.capture()
                tracker.sample(signature, seen)
                remaining = next_due - time.monotonic_ns()
                if remaining > 0:
                    time.sleep(min(POLL_MS / 1000, max(0.0001, remaining / 1e9)))

        until = time.monotonic_ns() + PIXEL_TIMEOUT_MS * 1_000_000
        while tracker.pending and time.monotonic_ns() < until:
            signature, seen = probe.capture()
            tracker.sample(signature, seen)
            time.sleep(POLL_MS / 1000)
        tracker.finish()
        final_readout = cutoff_value(bridge)
        expected_visible = endpoints[tracker.current]
        if (final_readout["display"] != expected_visible["display"] or
                not math.isclose(final_readout["value"], expected_visible["value"],
                                 rel_tol=0, abs_tol=0.1)):
            raise PixelUnavailable("final readable cutoff does not match the last stable XGetImage endpoint")
        intervals = [(b - a) / 1e6 for a, b in zip(starts, starts[1:])]
        duration = (starts[-1] - starts[0]) / 1e9 if len(starts) > 1 else 0
        result = {
            "status": "measured", "pixel_measurement_available": True,
            "measurement_semantics": "monotonic start before XTEST motion to the third consecutive XGetImage crop matching the calibrated endpoint; conservative upper bound to a virtual framebuffer",
            "target": {"device_id": DEVICE, "parameter": PARAM, "dial_object": DIAL,
                       "readout_object": READOUT, "parameter_is_not_a_meter": True},
            "environment": {"display": "private Xvfb; never caller DISPLAY",
                            "screen": list(SCREEN), "window_id": window, "window_title": title,
                            "pipewire": "private null output sink; no microphone or capture input used",
                            "sample_rate": RATE, "quantum": QUANTUM,
                            "gateway": False, "gateway_socket_absent": True,
                            "agent_sdk": False, "microphone_used": False},
            "input": {"method": "XTEST", "gesture": "left button held; alternate two cutoff endpoints",
                      "button_held_through_stream": True, "target_rate_hz": args.rate_hz,
                      "attempted_gestures": len(events)},
            "calibration": {"drag_delta_pixels": DRAG_PIXELS,
                            "crop_source": "XGetImage of dialValue Entry in the app window",
                            "crop_window_pixels": {"x": probe.cx, "y": probe.cy,
                                                   "width": probe.cw, "height": probe.ch},
                            "pixel_format": probe.format,
                            "endpoint_a_return_verified": True, "endpoints": endpoints},
            "latency_ms": summary(tracker.latencies),
            "missed_updates": sum(event["status"] == "missed" for event in events),
            "coalesced_or_unobserved_updates": tracker.coalesced,
            "cadence": {"target_interval_ms": interval_ns / 1e6,
                        "achieved_rate_hz": (len(starts) - 1) / duration if duration > 0 else None,
                        "input_interval_ms": summary(intervals),
                        "schedule_lateness_ms": summary(lateness)},
            "polling_and_limits": {"poll_interval_target_ms": POLL_MS,
                                   "stable_matching_samples": STABLE_SAMPLES,
                                   "pixel_timeout_ms": PIXEL_TIMEOUT_MS,
                                   "max_capture_gap_ms": probe.max_gap_ns / 1e6,
                                   "pixel_samples": probe.captures,
                                   "max_iterations": 1000,
                                   "hardware_latency_claim": False},
            "event_results": events,
        }
        result["authenticity_crosscheck"] = {
            "readable_ui_values": {"A": value_a, "B": value_b, "final": final_readout},
            "final_stable_pixel_endpoint": tracker.current,
            "final_readable_value_matches_pixels": True,
            "pixel_endpoints_distinct": endpoint_a != endpoint_b,
            "meter_or_hover_used": False,
        }
        result["pipewire_stats"] = engine.get("pipewire", {})
    except PixelUnavailable as error:
        result = {"status": "pixel_measurement_unavailable", "pixel_measurement_available": False,
                  "reason": str(error),
                  "latency_ms": summary([]),
                  "note": "No GUI latency was inferred without stable target pixels and readable endpoint calibration."}
    finally:
        if probe is not None:
            probe.release()
            probe.close()
        if bridge is not None:
            try:
                bridge.close()
            except OSError:
                pass
        if proc is not None and proc.poll() is None:
            try:
                close_result = workflow.request_native_window_close(app_pid) if app_pid else {"requested": False}
                proc.wait(timeout=15)
            except BaseException:
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                    proc.wait(timeout=5)
                except (ProcessLookupError, subprocess.TimeoutExpired):
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
        if proc is not None:
            orderly = bool(close_result.get("event_sent")) and proc.returncode == 0
            result["shutdown"] = {"wm_delete_window": close_result,
                                  "xvfb_run_exit_code": proc.returncode,
                                  "orderly_wm_delete_exit": orderly}
            if not orderly:
                result["status"] = "failed"
        if log is not None:
            log.close()
        result["debug_socket_cleanup"] = cleanup_debug_socket(debug_socket_dir, debug_socket)
        cleanup = result["debug_socket_cleanup"]
        if not ((cleanup["socket_removed"] or cleanup["socket_absent"]) and
                cleanup["directory_removed"]):
            result["status"] = "failed"
        import shutil
        shutil.rmtree(private, ignore_errors=True)
    return result


def _private_audio_ready(bridge: DebugBridgeClient) -> dict[str, Any] | bool:
    engine = workflow.engine_stats(bridge)
    pw = engine.get("pipewire", {})
    if (engine.get("pipewire_connected") is True and pw.get("state") == "streaming" and
            int(pw.get("sample_rate", 0)) == RATE and int(pw.get("quantum", 0)) == QUANTUM):
        return engine
    return False


def inner_main(args: argparse.Namespace) -> int:
    guard_private_pipewire()
    out = Path(os.path.abspath(args.out))
    if (out.is_symlink() or not out.is_dir() or
            not out.name.startswith("edit-display-run-")):
        raise RuntimeError("inner mode requires a fresh run directory created by the outer --run command")
    reject_symlink_components(out)
    report = run_private(args, out, args.binary.resolve())
    print(json.dumps(report, ensure_ascii=False), flush=True)
    return 0 if report.get("status") in {"measured", "pixel_measurement_unavailable"} else 1


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", action="store_true", help="explicitly launch private Xvfb/PipeWire")
    parser.add_argument("--binary", type=Path,
                        default=workflow.DESKTOP)
    parser.add_argument("--iterations", type=int, default=120)
    parser.add_argument("--rate-hz", type=float, default=60.0)
    parser.add_argument("--output", type=Path,
                        help="JSON report file (must be new; private scratch is created beside it)")
    parser.add_argument("--_inner", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--out", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if sys.prefix == sys.base_prefix:
        parser.error("use a virtualenv Python interpreter")
    if not 1 <= args.iterations <= 1000 or not math.isfinite(args.rate_hz) or not 1 <= args.rate_hz <= 120:
        parser.error("iterations must be 1..1000 and rate-hz must be 1..120")
    if args._inner and (not args.run or args.out is None):
        parser.error("private inner mode requires --run and --out")
    return args


def outer_main(args: argparse.Namespace) -> int:
    if not args.run:
        print(json.dumps({"status": "not_run", "run_flag_required": True,
                          "screen": f"{SCREEN[0]}x{SCREEN[1]}x{SCREEN[2]}",
                          "target": ADDRESS, "binary": str(args.binary.resolve()),
                          "note": "No desktop, PipeWire, or Xvfb was started."}, ensure_ascii=False, indent=2))
        return 0
    binary = args.binary.resolve()
    if not binary.is_file() or not os.access(binary, os.X_OK):
        print(f"desktop binary is not executable: {binary}", file=sys.stderr)
        return 2
    try:
        run_dir, output = prepare_output(args.output)
    except (OSError, ValueError) as error:
        print(f"unsafe --output path: {error}", file=sys.stderr)
        return 2
    env = workflow.minimal_env()
    env["TMPDIR"] = "/tmp"
    command = ["bash", str(PIPEWIRE_RUNNER), sys.executable, str(Path(__file__).resolve()),
               "--_inner", "--run", "--out", str(run_dir), "--binary", str(binary),
               "--iterations", str(args.iterations), "--rate-hz", str(args.rate_hz)]
    started = datetime.now(timezone.utc)
    try:
        completed = subprocess.run(command, cwd=ROOT, env=env, text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   timeout=240, check=False)
        measurement = None
        for line in reversed(completed.stdout.splitlines()):
            try:
                candidate = json.loads(line)
                if isinstance(candidate, dict) and "status" in candidate:
                    measurement = candidate
                    break
            except json.JSONDecodeError:
                continue
        measurement = measurement or {"status": "failed", "error": completed.stdout[-4000:]}
        report = {"schema": "divisi.display_latency/v1", "started_at_utc": started.isoformat(),
                  "finished_at_utc": datetime.now(timezone.utc).isoformat(),
                  "mode": "gui_gesture_to_xvfb_pixels", "binary": str(binary),
                  "output_file": str(output), "scratch_run_dir": str(run_dir),
                  "parameters": {"iterations": args.iterations, "rate_hz": args.rate_hz},
                  "run_command": command, "wrapper_exit_code": completed.returncode,
                  "wrapper_stderr": completed.stderr[-4000:], "measurement": measurement}
        write_json(output, report)
        print(output)
        return 0 if measurement.get("status") in {"measured", "pixel_measurement_unavailable"} else 1
    except (OSError, subprocess.TimeoutExpired, ValueError) as error:
        if output.exists() or output.is_symlink():
            print(f"refusing to overwrite --output path: {output}", file=sys.stderr)
            return 2
        failure = {"schema": "divisi.display_latency/v1", "status": "failed",
                   "error": f"{type(error).__name__}: {error}", "output_file": str(output),
                   "scratch_run_dir": str(run_dir), "run_command": command}
        try:
            write_json(output, failure)
        except OSError as write_error:
            print(f"measurement failed ({error}); report could not be written: {write_error}", file=sys.stderr)
            return 1
        print(output)
        return 1


def main() -> int:
    args = parse_args()
    return inner_main(args) if args._inner else outer_main(args)


if __name__ == "__main__":
    raise SystemExit(main())
