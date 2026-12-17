#!/usr/bin/env python3
"""Opt-in private XTest + live-playback / independent offline-observation concurrency test.

The measured gesture is sent to the real Qt Chord Bus cutoff control through XTEST,
while the app's Gateway/Observation provider runs two active pinned candidate render jobs with a bounded standby queue of at most two jobs. No parameter is set through DebugBridge.
This is a software-only QHD Xvfb/private-PipeWire test, not a hardware-latency measurement.
"""
from __future__ import annotations

import argparse
import array
import ctypes
import hashlib
import json
import math
import os
import re
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / "tests/workflow"
PIPEWIRE_RUNNER = ROOT / "tests/pipewire/run-private.sh"
sys.path.insert(0, str(ROOT / "tests"))
from workflow.paths import BINARY, OUTPUT_DIR  # noqa: E402

DEFAULT_BINARY = BINARY
OUT_ROOT = OUTPUT_DIR / "performance/gui-concurrent"
SCREEN = (2560, 1440, 24)
RATE, QUANTUM = 48_000, 128
STANDBY_JOBS, ACTIVE_WORKERS = 2, 2
MAX_OUTSTANDING_JOBS = STANDBY_JOBS + ACTIVE_WORKERS
TRACK = "demo.chord_bus"
BUS = TRACK
DEVICE, PARAM = "demo.chord_bus.filter", "cutoff"
DIAL, READOUT = f"dial:{DEVICE}/{PARAM}", f"dialValue:{DEVICE}/{PARAM}"
RENDER_SECONDS, RENDER_RATE, RENDER_FORMAT = 30.0, 48_000, "pcm16"
RENDER_FRAMES = int(RENDER_SECONDS * RENDER_RATE)
QUEUE_POLL_S, UI_POLL_S, ENGINE_POLL_S = 0.25, 0.37, 1.0
MAX_JOBS = 20_000
AF_UNIX_SUN_PATH_BYTES = 108

X11_THREADS_LOCK = threading.Lock()
X11_THREADS_INITIALIZED = False

sys.dont_write_bytecode = True
sys.path.insert(0, str(WORKFLOW))
sys.path.insert(0, str(ROOT / "python"))
import no_agent as workflow  # noqa: E402
from divisi.sdk import DivisiClient, DivisiError  # noqa: E402
from workflowctl import DebugBridgeClient  # noqa: E402


class TestFailure(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise TestFailure(message)


def finite_number(value: Any) -> float | None:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    number = float(value)
    return number if math.isfinite(number) else None


def number_at(mapping: Any, *keys: str) -> float | None:
    if not isinstance(mapping, dict):
        return None
    for key in keys:
        number = finite_number(mapping.get(key))
        if number is not None:
            return number
    return None


def private_dir(path: Path) -> None:
    if path.is_symlink() or path.exists():
        raise TestFailure("refusing to reuse a non-fresh private path")
    path.mkdir(mode=0o700)


def reject_symlink_components(path: Path) -> None:
    current = Path(path.anchor)
    for part in path.parts[1:]:
        current /= part
        if current.is_symlink():
            raise TestFailure("refusing a symlinked output/runtime path")


def safe_socket_path(path: Path) -> None:
    if len(os.fsencode(path)) + 1 > AF_UNIX_SUN_PATH_BYTES:
        raise TestFailure("private Unix socket path exceeds the platform limit")
    if path.is_symlink() or path.exists():
        raise TestFailure("refusing to reuse an existing private socket path")


def private_runtime() -> Path:
    root = Path(os.environ.get("DIVISI_PRIVATE_ROOT", "/")).resolve()
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR", "/")).resolve()
    require(os.environ.get("DIVISI_PRIVATE_BUS") == "1" and
            os.environ.get("DIVISI_PRIVATE_PIPEWIRE") == "1" and
            os.environ.get("PIPEWIRE_REMOTE") == "pipewire-0" and
            runtime == root / "runtime" and
            Path(os.environ.get("PIPEWIRE_RUNTIME_DIR", "/")).resolve() == runtime and
            (root / "pipewire.conf").is_file(),
            "private PipeWire isolation could not be proven")
    require(not any(os.environ.get(key) for key in
                    ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY")),
            "inherited display environment was not cleared")
    host_audio = ("PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR", "PIPEWIRE_CONFIG_PREFIX",
                  "PIPEWIRE_CONFIG_NAME", "WIREPLUMBER_CONFIG_DIR")
    require(not any(os.environ.get(key) for key in host_audio),
            "inherited host PipeWire redirect/configuration was not cleared")
    require(runtime.is_absolute() and runtime.is_dir() and not runtime.is_symlink() and
            stat.S_IMODE(runtime.stat().st_mode) & 0o077 == 0,
            "private runtime permissions are not owner-only")
    return runtime


def prepare_output(requested: Path | None) -> tuple[Path, Path]:
    if requested is None:
        reject_symlink_components(OUT_ROOT)
        OUT_ROOT.mkdir(parents=True, exist_ok=True)
        reject_symlink_components(OUT_ROOT)
        run_dir = Path(tempfile.mkdtemp(prefix="gui-concurrent-run-", dir=OUT_ROOT))
        return run_dir, run_dir / "report.json"
    output = Path(os.path.abspath(requested.expanduser()))
    reject_symlink_components(output)
    if output.exists() or output.is_symlink() or not output.parent.is_dir():
        raise TestFailure("--output must be a new file in an existing directory")
    run_dir = Path(tempfile.mkdtemp(prefix="gui-concurrent-run-", dir=output.parent))
    return run_dir, output


def write_json(path: Path, value: dict[str, Any]) -> None:
    if path.exists() or path.is_symlink():
        raise TestFailure("refusing to overwrite an existing report")
    fd, name = tempfile.mkstemp(prefix=".gui-concurrent-", dir=path.parent)
    temp = Path(name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            json.dump(value, stream, ensure_ascii=False, indent=2, allow_nan=False)
            stream.write("\n")
        os.link(temp, path)
    finally:
        temp.unlink(missing_ok=True)


def project_data(client: DivisiClient, branch: str, revision: str | None = None) -> dict[str, Any]:
    response = client.inspect(branch=branch, revision=revision, object="project")
    data = response.get("data")
    require(isinstance(data, dict), "SDK project inspection returned no project object")
    return data


def summary_data(client: DivisiClient, branch: str) -> dict[str, Any]:
    response = client.inspect(branch=branch, object="summary")
    data = response.get("data")
    require(isinstance(data, dict), "SDK summary inspection returned no summary object")
    return data


def history_revisions(client: DivisiClient) -> list[str]:
    response = client.history(branch="main", limit=1000)
    revisions = response.get("revisions")
    require(isinstance(revisions, list), "SDK main-history response is unavailable")
    return [str(item.get("revision", item.get("id", ""))) for item in revisions
            if isinstance(item, dict) and (item.get("revision") or item.get("id"))]


def device_cutoff(project: dict[str, Any]) -> float:
    device = next((item for item in project.get("devices", [])
                   if isinstance(item, dict) and item.get("id") == DEVICE), None)
    require(device is not None, "private demo project has no Chord Bus cutoff device")
    params = device.get("parameters", {})
    value = finite_number(params.get(PARAM)) if isinstance(params, dict) else None
    require(value is not None, "private demo project has no finite Chord Bus cutoff value")
    return value


def normalized_project(project: dict[str, Any]) -> dict[str, Any]:
    result = json.loads(json.dumps(project))
    device = next((item for item in result.get("devices", [])
                   if isinstance(item, dict) and item.get("id") == DEVICE), None)
    require(device is not None and isinstance(device.get("parameters"), dict),
            "project state cannot be normalized around the one intended cutoff edit")
    device["parameters"].pop(PARAM, None)
    # The two root identifiers describe the immutable revision wrapper, not the
    # musical project; the final head/history are verified independently.
    result.pop("revision_id", None)
    result.pop("parent_revision_id", None)

    return result
def changed_paths(before: Any, after: Any, path: str = "") -> list[str]:
    if isinstance(before, dict) and isinstance(after, dict):
        changes: list[str] = []
        for key in sorted(set(before) | set(after)):
            child = f"{path}.{key}" if path else str(key)
            if key not in before or key not in after:
                changes.append(child)
            else:
                changes.extend(changed_paths(before[key], after[key], child))
        return changes
    if isinstance(before, list) and isinstance(after, list):
        changes = []
        for index in range(max(len(before), len(after))):
            child = f"{path}[{index}]"
            if index >= len(before) or index >= len(after):
                changes.append(child)
            else:
                changes.extend(changed_paths(before[index], after[index], child))
        return changes
    return [] if before == after else [path or "<root>"]



def candidate_revision(client: DivisiClient, base_revision: str, branch: str,
                        cutoff_hz: float, idempotency_suffix: str) -> str:
    client.branch(branch, from_revision=base_revision, private=True,
                  idempotency_key=f"gui-concurrent-branch-{idempotency_suffix}")
    staged = client.edit(
        branch, base_revision,
        [{"op": "parameter.set", "target": f"{DEVICE}/{PARAM}",
          "value": cutoff_hz, "unit": "Hz"}],
        label="Private GUI concurrency render candidate",
        idempotency_key=f"gui-concurrent-edit-{idempotency_suffix}")
    transaction = staged.get("transaction_id")
    require(isinstance(transaction, str) and transaction,
            "private candidate edit returned no transaction id")
    committed = client.commit(
        branch, transaction, base_revision,
        idempotency_key=f"gui-concurrent-commit-{idempotency_suffix}")
    revision = committed.get("revision")
    require(isinstance(revision, str) and revision and revision != base_revision,
            "private candidate commit returned no immutable revision")
    project = project_data(client, branch, revision)
    require(math.isclose(device_cutoff(project), cutoff_hz, rel_tol=0, abs_tol=1e-9),
            "private candidate revision did not preserve its authorized cutoff")
    return revision


class XTestProbe:
    """Xlib/XTEST reader and genuine held-button mouse driver for the private Xvfb."""

    class _ImageFunctions(ctypes.Structure):
        _fields_ = [("create", ctypes.c_void_p), ("destroy", ctypes.c_void_p),
                    ("get_pixel", ctypes.c_void_p), ("put_pixel", ctypes.c_void_p),
                    ("sub_image", ctypes.c_void_p), ("add_pixel", ctypes.c_void_p)]

    class _Image(ctypes.Structure):
        pass

    def __init__(self, auth: dict[str, str], window: int, crop: dict[str, Any]) -> None:
        try:
            self.x = ctypes.CDLL("libX11.so.6")
            self.xt = ctypes.CDLL("libXtst.so.6")
            self._signatures()
        except (OSError, AttributeError) as error:
            raise TestFailure(f"private X11/XTEST image/input API unavailable ({type(error).__name__})") from None
        old = {key: os.environ.get(key) for key in ("DISPLAY", "XAUTHORITY")}
        try:
            os.environ.update(auth)
            self.display = self.x.XOpenDisplay(auth["DISPLAY"].encode())
        finally:
            for key, value in old.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value
        require(bool(self.display), "could not open the launched app's private Xvfb")
        self.down = False
        self.screen = self.x.XDefaultScreen(self.display)
        if (self.x.XDisplayWidth(self.display, self.screen),
                self.x.XDisplayHeight(self.display, self.screen)) != SCREEN[:2]:
            self.close()
            raise TestFailure("private Xvfb is not the required QHD software display")
        eb, er, major, minor = (ctypes.c_int() for _ in range(4))
        if not self.xt.XTestQueryExtension(self.display, *(ctypes.byref(v) for v in (eb, er, major, minor))):
            self.close()
            raise TestFailure("private Xvfb does not expose XTEST")
        self.window = window
        root, wx, wy, ww, wh, border, depth = (ctypes.c_ulong(), ctypes.c_int(), ctypes.c_int(),
                                                ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint())
        if not self.x.XGetGeometry(self.display, window, ctypes.byref(root), ctypes.byref(wx),
                                   ctypes.byref(wy), ctypes.byref(ww), ctypes.byref(wh),
                                   ctypes.byref(border), ctypes.byref(depth)):
            self.close()
            raise TestFailure("cannot inspect the launched app window")
        self.window_size = (ww.value, wh.value)
        rx, ry, child = ctypes.c_int(), ctypes.c_int(), ctypes.c_ulong()
        if not self.x.XTranslateCoordinates(self.display, window, self.x.XDefaultRootWindow(self.display),
                                            0, 0, ctypes.byref(rx), ctypes.byref(ry), ctypes.byref(child)):
            self.close()
            raise TestFailure("cannot map app window coordinates into private Xvfb")
        self.origin = (rx.value, ry.value)
        self.cx, self.cy = math.floor(float(crop["x"])), math.floor(float(crop["y"]))
        self.cw = math.ceil(float(crop["x"]) + float(crop["width"])) - self.cx
        self.ch = math.ceil(float(crop["y"]) + float(crop["height"])) - self.cy
        if (self.cw < 1 or self.ch < 1 or self.cw > 512 or self.ch > 96 or self.cx < 0 or
                self.cy < 0 or self.cx + self.cw > ww.value or self.cy + self.ch > wh.value):
            self.close()
            raise TestFailure("cutoff readout pixel crop is not a bounded app-window region")
        self.last_capture_ns: int | None = None
        self.max_capture_gap_ns = 0
        self.capture_count = 0
        self.pixel_format: dict[str, int] = {}

    def _signatures(self) -> None:
        global X11_THREADS_INITIALIZED
        with X11_THREADS_LOCK:
            if not X11_THREADS_INITIALIZED:
                self.x.XInitThreads.restype = ctypes.c_int
                if not self.x.XInitThreads():
                    raise TestFailure("Xlib thread initialization failed")
                X11_THREADS_INITIALIZED = True
        image_functions = XTestProbe._ImageFunctions
        image_type = XTestProbe._Image
        if not getattr(image_type, "_fields_", None):
            image_type._fields_ = [("width", ctypes.c_int), ("height", ctypes.c_int),
                                   ("xoffset", ctypes.c_int), ("format", ctypes.c_int),
                                   ("data", ctypes.c_void_p), ("byte_order", ctypes.c_int),
                                   ("bitmap_unit", ctypes.c_int), ("bitmap_bit_order", ctypes.c_int),
                                   ("bitmap_pad", ctypes.c_int), ("depth", ctypes.c_int),
                                   ("bytes_per_line", ctypes.c_int), ("bits_per_pixel", ctypes.c_int),
                                   ("red_mask", ctypes.c_ulong), ("green_mask", ctypes.c_ulong),
                                   ("blue_mask", ctypes.c_ulong), ("obdata", ctypes.c_void_p),
                                   ("functions", image_functions)]
        x = self.x
        x.XOpenDisplay.argtypes = [ctypes.c_char_p]; x.XOpenDisplay.restype = ctypes.c_void_p
        x.XDefaultScreen.argtypes = [ctypes.c_void_p]; x.XDefaultScreen.restype = ctypes.c_int
        x.XDefaultRootWindow.argtypes = [ctypes.c_void_p]; x.XDefaultRootWindow.restype = ctypes.c_ulong
        x.XDisplayWidth.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XDisplayWidth.restype = ctypes.c_int
        x.XDisplayHeight.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XDisplayHeight.restype = ctypes.c_int
        x.XGetGeometry.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
            ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
            ctypes.POINTER(ctypes.c_uint)]
        x.XGetGeometry.restype = ctypes.c_int
        x.XTranslateCoordinates.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong,
            ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_ulong)]
        x.XTranslateCoordinates.restype = ctypes.c_int
        x.XGetImage.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
            ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong, ctypes.c_int]
        x.XGetImage.restype = ctypes.POINTER(image_type)
        x.XFlush.argtypes = [ctypes.c_void_p]
        x.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        x.XCloseDisplay.argtypes = [ctypes.c_void_p]
        t = self.xt
        t.XTestQueryExtension.argtypes = [ctypes.c_void_p] + [ctypes.POINTER(ctypes.c_int)] * 4
        t.XTestQueryExtension.restype = ctypes.c_int
        t.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
                                            ctypes.c_int, ctypes.c_ulong]
        t.XTestFakeMotionEvent.restype = ctypes.c_int
        t.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int,
                                           ctypes.c_ulong]
        t.XTestFakeButtonEvent.restype = ctypes.c_int

    def point(self, x: float, y: float) -> tuple[int, int]:
        return self.origin[0] + round(x), self.origin[1] + round(y)

    def move(self, x: int, y: int) -> None:
        if not self.xt.XTestFakeMotionEvent(self.display, self.screen, x, y, 0):
            raise TestFailure("XTEST pointer motion failed")
        self.x.XFlush(self.display)

    def click(self, x: int, y: int) -> None:
        self.move(x, y)
        if not self.xt.XTestFakeButtonEvent(self.display, 1, 1, 0):
            raise TestFailure("XTEST mouse press failed")
        self.x.XFlush(self.display)
        self.x.XSync(self.display, 0)
        if not self.xt.XTestFakeButtonEvent(self.display, 1, 0, 0):
            raise TestFailure("XTEST mouse release failed")
        self.x.XFlush(self.display)
        self.x.XSync(self.display, 0)

    def press(self) -> None:
        if not self.xt.XTestFakeButtonEvent(self.display, 1, 1, 0):
            raise TestFailure("XTEST held-drag press failed")
        self.down = True
        self.x.XFlush(self.display)
        self.x.XSync(self.display, 0)

    def release(self) -> None:
        if self.display and self.down:
            self.xt.XTestFakeButtonEvent(self.display, 1, 0, 0)
            self.x.XFlush(self.display)
            self.x.XSync(self.display, 0)
            self.down = False

    def capture(self) -> str:
        image = self.x.XGetImage(self.display, self.window, self.cx, self.cy, self.cw,
                                 self.ch, ctypes.c_ulong(-1).value, 2)
        if not image:
            raise TestFailure("could not sample the app's actual cutoff readout pixels")
        try:
            view = image.contents
            if not view.functions.get_pixel or not view.functions.destroy or not view.data:
                raise TestFailure("XGetImage returned an unusable readout crop")
            if view.xoffset != 0:
                raise TestFailure("XGetImage readout crop uses an unsupported pixel layout")
            get_pixel = ctypes.CFUNCTYPE(ctypes.c_ulong, ctypes.POINTER(XTestProbe._Image),
                                         ctypes.c_int, ctypes.c_int)(view.functions.get_pixel)
            pixels = array.array("Q", (get_pixel(image, px, py)
                                       for py in range(self.ch) for px in range(self.cw)))
            if pixels.itemsize != 8:
                raise TestFailure("XGetImage pixel word size is unsupported")
            self.pixel_format = {"depth": int(view.depth), "bits_per_pixel": int(view.bits_per_pixel)}
            signature = hashlib.blake2s(pixels.tobytes(), digest_size=16).hexdigest()
        finally:
            destroy = image.contents.functions.destroy
            if destroy:
                ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(XTestProbe._Image))(destroy)(image)
        now = time.monotonic_ns()
        if self.last_capture_ns is not None:
            self.max_capture_gap_ns = max(self.max_capture_gap_ns, now - self.last_capture_ns)
        self.last_capture_ns = now
        self.capture_count += 1
        return signature

    def close(self) -> None:
        self.release()
        if getattr(self, "display", None):
            self.x.XCloseDisplay(self.display)
            self.display = None


def drive_xtest_stream(probe: XTestProbe, *, start_ns: int, end_ns: int,
                       interval_ns: int, x: int, y: int, counters: dict[str, Any],
                       stop: threading.Event, errors: list[str]) -> None:
    drift = (0, 1, -0.75, 0.9, -0.6, 1.15, -1.0, 0.8)
    next_event_ns = start_ns
    index = 0
    try:
        while not stop.is_set():
            now = time.monotonic_ns()
            if now >= end_ns:
                break
            if now < next_event_ns:
                stop.wait(min(0.01, (next_event_ns - now) / 1e9))
                continue
            lateness = max(0.0, (now - next_event_ns) / 1_000_000.0)
            counters["max_lateness_ms"] = max(counters["max_lateness_ms"], lateness)
            if lateness > interval_ns / 1_000_000.0:
                counters["late_events"] += 1
            fraction = drift[index % len(drift)]
            probe.move(x, y - round(16 * fraction))
            event_ns = time.monotonic_ns()
            if counters["input_last_ns"] is not None:
                counters["input_intervals_ms"].append(
                    (event_ns - counters["input_last_ns"]) / 1_000_000.0)
            else:
                counters["input_first_ns"] = event_ns
            counters["input_last_ns"] = event_ns
            counters["input_count"] += 1
            index += 1
            next_event_ns = event_ns + interval_ns
    except TestFailure as error:
        errors.append(str(error))
    except BaseException as error:
        errors.append(f"unexpected_{type(error).__name__}")
    finally:
        probe.close()


def private_window(auth: dict[str, str], pid: int) -> tuple[int, str]:
    env = workflow.minimal_env()
    env.update(auth)
    search = workflow.command(["xdotool", "search", "--onlyvisible", "--pid", str(pid)],
                              env=env, timeout=10)
    if search.returncode != 0:
        raise TestFailure("private Xvfb has no visible app window")
    for item in reversed(search.stdout.splitlines()):
        value = item.strip()
        if not value.isdigit():
            continue
        owner = workflow.command(["xdotool", "getwindowpid", value], env=env, timeout=10)
        if owner.returncode == 0 and owner.stdout.strip() == str(pid):
            title = workflow.command(["xdotool", "getwindowname", value], env=env, timeout=10)
            return int(value), title.stdout.strip()
    raise TestFailure("could not identify the private app window")


def bounds(bridge: DebugBridgeClient, object_name: str) -> dict[str, Any]:
    response = bridge.request("bounds", objectName=object_name)
    rectangle = response.get("bounds", {})
    require(response.get("visible") is True and isinstance(rectangle, dict) and
            finite_number(rectangle.get("x")) is not None and
            finite_number(rectangle.get("y")) is not None and
            finite_number(response.get("width")) is not None and
            finite_number(response.get("height")) is not None,
            f"target GUI object is not visibly bounded: {object_name}")
    return {**response, **rectangle}


def read_cutoff(bridge: DebugBridgeClient) -> dict[str, Any]:
    values = bridge.request("read", objectName=READOUT,
                            properties=["value", "display"]).get("values", {})
    raw_value = values.get("value") if isinstance(values, dict) else None
    try:
        value = float(raw_value)
    except (TypeError, ValueError, OverflowError):
        value = None
    if isinstance(raw_value, bool) or value is not None and not math.isfinite(value):
        value = None
    display = values.get("display") if isinstance(values, dict) else None
    require(value is not None and isinstance(display, str) and display,
            "read-only QML cutoff readout is not available")
    return {"value": value, "display": display}


def controller_stats(bridge: DebugBridgeClient) -> dict[str, Any]:
    response = bridge.request("stats")
    controller = response.get("controller", {})
    require(isinstance(controller, dict), "DebugBridge controller stats are unavailable")
    return controller


def engine_stats(bridge: DebugBridgeClient) -> dict[str, Any]:
    response = bridge.request("stats")
    engine = response.get("engine", {})
    require(isinstance(engine, dict), "DebugBridge engine stats are unavailable")
    return engine


def pipewire_snapshot(engine: dict[str, Any]) -> dict[str, Any]:
    value = engine.get("pipewire", {})
    require(isinstance(value, dict), "private PipeWire telemetry object is unavailable")
    return value


def observation_snapshot(engine: dict[str, Any]) -> dict[str, Any]:
    value = engine.get("observations", engine.get("observation_provider", {}))
    return value if isinstance(value, dict) else {}


def get_counter(mapping: dict[str, Any], *names: str) -> int | None:
    value = number_at(mapping, *names)
    if value is None or value < 0 or not value.is_integer():
        return None
    return int(value)

def first_counter(*values: int | None) -> int | None:
    return next((value for value in values if value is not None), None)



def get_active_queue(observations: dict[str, Any]) -> tuple[int | None, int | None, int | None]:
    active = get_counter(observations, "activeJobs", "active_jobs")
    running = get_counter(observations, "runningJobs", "running_jobs")
    queued = get_counter(observations, "queuedJobs", "queued_jobs")
    return active, running, queued


def create_candidate_pair(client: DivisiClient, base_revision: str,
                          run_suffix: str) -> list[dict[str, Any]]:
    created: list[dict[str, Any]] = []
    for slot, cutoff in (("A", 8_000.0), ("B", 9_600.0)):
        branch = f"gui-conc-{slot.lower()}-{run_suffix}"
        try:
            revision = candidate_revision(client, base_revision, branch, cutoff,
                                          f"{run_suffix}-{slot.lower()}")
        except DivisiError:
            raise TestFailure("SDK did not authorize creation of a private render candidate") from None
        created.append({"slot": slot, "branch": branch, "revision": revision,
                        "cutoff_hz": cutoff})
    require(created[0]["revision"] != created[1]["revision"],
            "two private candidate branches did not produce distinct immutable revisions")
    return created

def open_render_clients(socket_path: Path) -> list[DivisiClient]:
    clients: list[DivisiClient] = []
    for index in range(MAX_OUTSTANDING_JOBS):
        client = DivisiClient(str(socket_path), client_identity="gui-concurrent-test",
                              capabilities={"audio": True}, timeout=30)
        try:
            client.connect()
        except (OSError, DivisiError):
            client.close()
            for opened in clients:
                opened.close()
            raise TestFailure("independent Gateway SDK session did not connect") from None
        require(client.negotiated_capabilities.get("audio") is True and
                client.negotiated_capabilities.get("local_file_refs") is True,
                "independent SDK session lacks authorized offline media access")
        clients.append(client)
    return clients



def submit_render(client: DivisiClient, candidate: dict[str, Any]) -> dict[str, Any]:
    try:
        submission = client.listen(
            branch=candidate["branch"], revision=candidate["revision"],
            signal="bus", bus_id=BUS, start_seconds=0.0,
            duration_seconds=RENDER_SECONDS, sample_rate=RENDER_RATE,
            format=RENDER_FORMAT)
    except DivisiError as error:
        code = str(error.code) if error.code is not None else "unspecified"
        if not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", code):
            code = "unclassified"
        raise TestFailure(f"Gateway refused the authorized bounded offline audio job ({code})") from None
    observation_id = submission.get("observation_id") or submission.get("job_id")
    require(isinstance(observation_id, str) and observation_id,
            "offline audio submission returned no observation/job id")
    require(submission.get("render_mode") in (None, "offline"),
            "Gateway submitted a non-offline job")
    return {"id": observation_id, "candidate": candidate, "client": client}


def verify_render_result(client: DivisiClient, job: dict[str, Any], data_root: Path) -> dict[str, Any]:
    owner_client = job.get("client", client)
    try:
        response = owner_client.observation_get(job["id"])
    except DivisiError:
        raise TestFailure("completed offline job could not be consumed through the SDK") from None
    result = response.get("result")
    require(isinstance(result, dict), "completed offline job has no result object")
    candidate = job["candidate"]
    require(result.get("branch") == candidate["branch"] and
            result.get("revision") == candidate["revision"] and
            result.get("candidate_revision") == candidate["revision"] and
            result.get("signal_point") == BUS and result.get("render_mode") == "offline" and
            result.get("media_mode") == "audio/wav" and
            result.get("frame_count") == RENDER_FRAMES and
            result.get("sample_rate") == RENDER_RATE and result.get("channels") == 2 and
            result.get("format") == RENDER_FORMAT,
            "offline result provenance/window does not match its pinned candidate")
    observation_id = result.get("observation_id")
    require(isinstance(observation_id, str) and observation_id,
            "offline result omitted its observation provenance id")
    level = result.get("level", {})
    rms = finite_number(level.get("rms")) if isinstance(level, dict) else None
    require(rms is not None and rms > 0,
            "offline result reports no finite nonzero PCM level")
    media = result.get("media", {})
    require(isinstance(media, dict) and media.get("mime_type") == "audio/wav",
            "offline result omitted authorized WAV media metadata")
    source_path = media.get("path")
    require(isinstance(source_path, str) and source_path,
            "authorized observation provider returned no private local media reference")
    source = Path(source_path)
    try:
        resolved_root, resolved_source = data_root.resolve(), source.resolve(strict=True)
    except OSError:
        raise TestFailure("provider-authorized WAV artifact is missing") from None
    require(source.is_absolute() and resolved_source.is_relative_to(resolved_root) and
            resolved_source.is_file(),
            "provider WAV reference escaped the private XDG data root")
    metadata_bytes = media.get("bytes")
    require(isinstance(metadata_bytes, int) and not isinstance(metadata_bytes, bool) and
            44 <= metadata_bytes <= 16 * 1024 * 1024 and
            resolved_source.stat().st_size == metadata_bytes,
            "provider WAV artifact has invalid or unbounded size metadata")
    payload = resolved_source.read_bytes()
    digest = hashlib.sha256(payload).hexdigest()
    if media.get("sha256"):
        require(digest == str(media["sha256"]).lower(),
                "provider WAV artifact does not match its SHA-256 descriptor")
    require(payload.startswith(b"RIFF") and payload[8:12] == b"WAVE",
            "provider artifact is not a RIFF/WAVE stream")
    import io
    import wave
    try:
        with wave.open(io.BytesIO(payload), "rb") as reader:
            channels, width, sample_rate = reader.getnchannels(), reader.getsampwidth(), reader.getframerate()
            frame_count = reader.getnframes()
            pcm = reader.readframes(frame_count)
            compression = reader.getcomptype()
    except (wave.Error, EOFError):
        raise TestFailure("provider WAV artifact could not be decoded as PCM") from None
    require(compression == "NONE" and channels == 2 and width == 2 and
            sample_rate == RENDER_RATE and frame_count == RENDER_FRAMES and
            len(pcm) == frame_count * channels * width,
            "provider PCM format/frame count differs from the authorized render request")
    nonzero_pcm_bytes = len(pcm) - pcm.count(b"\x00")
    require(nonzero_pcm_bytes > 0, "verified WAV contains only zero-valued PCM")
    return {"slot": candidate["slot"], "revision": candidate["revision"],
            "frames": frame_count, "sample_rate": sample_rate, "channels": channels,
            "format": RENDER_FORMAT, "nonzero_pcm_bytes": nonzero_pcm_bytes, "rms_reported": rms,
            "bytes": len(payload), "sha256": digest, "nonzero_pcm_verified": True,
            "provenance_verified": True, "observation_id_present": True}

def record_verified_job(counters: dict[str, Any], meta: dict[str, Any]) -> None:
    counters["completed_verified"] += 1
    counters["slot_verified"][meta["slot"]] += 1
    counters["last_verified_by_slot"][meta["slot"]] = {
        key: meta[key] for key in ("revision", "frames", "sample_rate", "channels",
                                   "format", "nonzero_pcm_bytes", "rms_reported", "bytes",
                                   "sha256", "nonzero_pcm_verified", "provenance_verified")}
    counters["unique_pcm_hashes"].add(meta["sha256"])



def job_state(client: DivisiClient, job: dict[str, Any]) -> str:
    owner_client = job.get("client", client)
    try:
        response = owner_client.observation_status(job["id"])
    except DivisiError:
        raise TestFailure("SDK observation.status failed for a submitted job") from None
    state = response.get("state")
    require(isinstance(state, str), "observation.status returned no lifecycle state")
    return state

def background_render_window(client: DivisiClient, jobs: list[dict[str, Any]],
                             counters: dict[str, Any], data_root: Path,
                             stop: threading.Event, errors: list[str]) -> None:
    next_poll = time.monotonic()
    try:
        while not stop.is_set():
            remaining = next_poll - time.monotonic()
            if remaining > 0:
                stop.wait(min(0.05, remaining))
                continue
            for index, job in enumerate(tuple(jobs)):
                if stop.is_set():
                    break
                state = job_state(client, job)
                if state in {"failed", "cancelled"}:
                    counters["failed"] += 1
                    raise TestFailure("an offline Observation job failed or was cancelled")
                if state == "completed":
                    meta = verify_render_result(client, job, data_root)
                    record_verified_job(counters, meta)
                    require(counters["submitted"] < MAX_JOBS,
                            "bounded offline render job limit was exceeded")
                    jobs[index] = submit_render(job["client"], job["candidate"])
                    counters["submitted"] += 1
                elif state not in {"queued", "running"}:
                    raise TestFailure("an offline Observation job entered an unsupported lifecycle state")
            counters["max_outstanding"] = max(counters["max_outstanding"], len(jobs))
            require(len(jobs) == MAX_OUTSTANDING_JOBS,
                    "bounded offline render window exceeded its running-plus-standby limit")
            next_poll = time.monotonic() + QUEUE_POLL_S
    except TestFailure as error:
        errors.append(str(error))
    except BaseException as error:
        errors.append(f"unexpected_{type(error).__name__}")


def await_initial_occupancy(client: DivisiClient, bridge: DebugBridgeClient,
                            jobs: list[dict[str, Any]], data_root: Path,
                            counters: dict[str, Any], timeout: float = 8.0) -> dict[str, Any]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        for index, job in enumerate(list(jobs)):
            state = job_state(client, job)
            if state in {"failed", "cancelled"}:
                raise TestFailure("an initial offline job failed or was cancelled")
            if state == "completed":
                record_verified_job(counters, verify_render_result(client, job, data_root))
                require(counters["submitted"] < MAX_JOBS,
                        "bounded offline render job limit was exceeded during queue fill")
                jobs[index] = submit_render(job["client"], job["candidate"])
                counters["submitted"] += 1
            elif state not in {"queued", "running"}:
                raise TestFailure("an initial offline job has an unsupported lifecycle state")
        engine = engine_stats(bridge)
        observations = observation_snapshot(engine)
        active, running, queued = get_active_queue(observations)
        require(active is not None and running is not None and queued is not None,
                "supported stats do not expose active/running/queued Observation occupancy")
        pressure = observations.get("realtimePressure", observations.get("realtime_pressure"))
        if (active == ACTIVE_WORKERS and queued == STANDBY_JOBS and
                (running == ACTIVE_WORKERS or (running == ACTIVE_WORKERS - 1 and pressure is True))):
            return observations
        time.sleep(0.05)
    raise TestFailure("could not prove two running jobs with a bounded two-job standby queue")


def report_qml_errors(log_path: Path) -> int:
    if not log_path.is_file():
        return -1
    pattern = re.compile(rb"\bQML Error\b|QQmlApplicationEngine failed to load|\bTypeError:\s")
    count = 0
    with log_path.open("rb") as stream:
        for line in stream:
            if pattern.search(line):
                count += 1
    return count


def socket_cleanup(path: Path) -> dict[str, bool]:
    try:
        info = path.lstat()
    except FileNotFoundError:
        return {"absent_after_app_exit": True, "removed_by_harness": False}
    if not stat.S_ISSOCK(info.st_mode):
        return {"absent_after_app_exit": False, "removed_by_harness": False}
    try:
        path.unlink()
    except OSError:
        return {"absent_after_app_exit": False, "removed_by_harness": False}
    return {"absent_after_app_exit": False, "removed_by_harness": True}


def check_pipewire(private_env: dict[str, str]) -> None:
    try:
        nodes = workflow.call(["pw-cli", "ls", "Node"], timeout=10)
        require("divisi-test-sink" in nodes,
                "isolated PipeWire null sink is unavailable")
        workflow.call(["pw-metadata", "-n", "settings", "0", "clock.force-rate",
                       str(RATE), "Spa:Int"], timeout=10)
        workflow.call(["pw-metadata", "-n", "settings", "0", "clock.force-quantum",
                       str(QUANTUM), "Spa:Int"], timeout=10)
    except (OSError, subprocess.SubprocessError):
        raise TestFailure("private PipeWire could not be configured at 48 kHz / 128 frames") from None


def run_private(args: argparse.Namespace, out: Path, binary: Path) -> dict[str, Any]:
    runtime = private_runtime()
    private = out / "private"
    home, xdg = private / "home", private / "xdg"
    for path in (private, home, xdg, xdg / "config", xdg / "data", xdg / "cache", xdg / "state"):
        private_dir(path)
    runtime_socket_dir = runtime / "g"
    runtime_socket_dir.mkdir(mode=0o700)
    gateway_dir = runtime / "g" / "w"
    gateway_dir.mkdir(mode=0o700)
    debug_socket = runtime_socket_dir / "s"
    gateway_socket = gateway_dir / "gateway.sock"
    safe_socket_path(debug_socket)
    safe_socket_path(gateway_socket)
    log_path = out / "desktop.log"
    log = log_path.open("wb")
    os.chmod(log_path, 0o600)
    proc: subprocess.Popen[bytes] | None = None
    bridge: DebugBridgeClient | None = None
    client: DivisiClient | None = None
    submit_clients: list[DivisiClient] = []
    input_probe: XTestProbe | None = None
    input_stop: threading.Event | None = None
    input_thread: threading.Thread | None = None
    input_errors: list[str] = []
    app_pid: int | None = None
    window: int | None = None
    auth: dict[str, str] = {}
    held = False
    close_result: dict[str, Any] = {"event_sent": False}
    result: dict[str, Any] = {
        "status": "failed", "failure_stage": "startup", "failure_reason": "not_completed",
        "duration_requested_s": args.duration_seconds, "target_rate_hz": args.rate_hz,
        "input_method": "XTEST held left-button drag on actual QML Chord Bus cutoff control",
        "debug_bridge_use": "read-only bounds/read/stats; no setter or synthetic drag operation",
        "environment": {"display": "private QHD Xvfb", "audio": "private PipeWire null sink",
                         "physical_display_or_audio_device_used": False,
                         "inherited_host_display_pipewire_gitpat_cleared": True,
                         "sample_rate": RATE, "quantum": QUANTUM,
                         "binary_source_commit": (args.binary_source_commit.lower()
                                                  if args.binary_source_commit else None),
                         "binary_source_commit_status": ("declared_by_operator"
                                                          if args.binary_source_commit else "unknown_unverified"),
                         "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest()},
    }
    jobs: list[dict[str, Any]] = []
    queue_stop: threading.Event | None = None
    queue_thread: threading.Thread | None = None
    queue_errors: list[str] = []
    candidate_slots: list[dict[str, Any]] = []
    counters = {
        "submitted": 0, "completed_verified": 0, "failed": 0, "cancelled": 0,
        "occupancy_samples": 0, "occupancy_gaps": 0, "min_active": None,
        "max_active": 0, "min_running": None, "max_running": 0,
        "min_queued": None, "max_queued": 0, "max_outstanding": 0,
        "provider_stats_unavailable": False, "queue_pressure_observed": False,
        "pressure_samples": 0, "pressure_waiter_values": [], "pressure_wait_values": [],
        "pressure_limited_values": [], "effective_concurrency_samples": [],
        "last_verified_by_slot": {}, "slot_verified": {"A": 0, "B": 0},
        "unique_pcm_hashes": set(), "ui_values": set(), "ui_displays": set(),
        "pixel_signatures": set(), "ui_value_changes": 0, "ui_pixel_changes": 0,
        "input_intervals_ms": [], "input_first_ns": None, "input_last_ns": None,
        "input_count": 0, "late_events": 0, "max_lateness_ms": 0.0,
        "callback_values": [], "frame_values": [], "callback_overruns": [],
        "pipewire_xruns": [], "local_xruns": [], "transport_positions": [],
        "engine_samples": 0, "engine_stats_missing": set(), "main_revision_changes_during_drag": 0,
        "minute_checkpoints": [],
    }
    stage = "startup"
    candidate_baseline: dict[str, str] = {}
    base_project: dict[str, Any] | None = None
    base_revision = ""
    before_history: list[str] = []
    initial_cutoff = 0.0
    final_cutoff_ui: dict[str, Any] | None = None
    final_project: dict[str, Any] | None = None
    final_revision = ""
    summary_after: dict[str, Any] | None = None
    timer_started_ns: int | None = None
    timer_ended_ns: int | None = None
    final_button_state: bool | None = None
    try:
        stage = "private_pipewire_configuration"
        private_env = workflow.phase_env("gui-concurrent", out)
        for forbidden in ("GIT_PAT", "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "PIPEWIRE_REMOTE",
                          "PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR", "PIPEWIRE_CONFIG_PREFIX",
                          "PIPEWIRE_CONFIG_NAME", "WIREPLUMBER_CONFIG_DIR"):
            require(forbidden not in workflow.minimal_env(),
                    "host display, audio, or credential environment was inherited")
        check_pipewire(private_env)
        private_env.update(DIVISI_DEV_BRIDGE="1", PYTHONPATH=str(ROOT / "python"),
                           PIPEWIRE_LATENCY=f"{QUANTUM}/{RATE}")
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "QT_QUICK_BACKEND"):
            private_env.pop(key, None)
        command = ["xvfb-run", "-a", "-s",
                   f"-screen 0 {SCREEN[0]}x{SCREEN[1]}x{SCREEN[2]}",
                   str(binary), "--demo", "--socket", str(gateway_dir),
                   "--debug-socket", str(debug_socket)]
        proc = subprocess.Popen(command, cwd=ROOT, env=private_env, stdin=subprocess.DEVNULL,
                                stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        stage = "private_app_startup"
        bridge_deadline = time.monotonic() + 45
        while time.monotonic() < bridge_deadline:
            if proc.poll() is not None:
                raise TestFailure("frozen desktop exited during private startup")
            try:
                bridge = DebugBridgeClient(str(debug_socket), timeout=2)
                break
            except (OSError, TimeoutError):
                time.sleep(0.1)
        require(bridge is not None, "private desktop DebugBridge did not become ready")
        app_processes = workflow.app_process_for(binary.resolve(), debug_socket)
        require(len(app_processes) == 1, "could not identify exactly one frozen desktop process")
        app_pid = int(app_processes[0]["pid"])
        argv = app_processes[0]["argv"]
        require("--socket" in argv and "--debug-socket" in argv and
                not any(arg in {"--agent", "--mcp"} for arg in argv),
                "unexpected Gateway/Agent launch mode")
        auth = workflow.private_window_environment(app_pid)
        require(auth.get("DISPLAY", "").startswith(":"),
                "app did not inherit the isolated Xvfb display")
        runtime_data = private / "xdg" / "data"
        client = DivisiClient(str(gateway_socket), client_identity="gui-concurrent-test",
                             capabilities={"audio": True}, timeout=30)
        sdk_deadline = time.monotonic() + 45
        last_connect_error: BaseException | None = None
        while time.monotonic() < sdk_deadline:
            if proc.poll() is not None:
                raise TestFailure("desktop exited before private Gateway startup")
            try:
                client.connect()
                break
            except (OSError, DivisiError) as error:
                last_connect_error = error
                time.sleep(0.1)
        require(client.session_id is not None,
                "private Gateway did not complete an SDK handshake")
        require(client.negotiated_capabilities.get("audio") is True and
                client.negotiated_capabilities.get("local_file_refs") is True,
                "Gateway did not authorize offline audio and provider-backed private media")
        stage = "demo_readiness_and_pinned_candidates"
        deadline = time.monotonic() + 45
        project_summary: dict[str, Any] = {}
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                raise TestFailure("desktop exited while the demo project loaded")
            try:
                project_summary = summary_data(client, "main")
                controller = controller_stats(bridge)
                project_state = controller.get("project", {})
                if (project_summary.get("revision") and project_state.get("loading") is False and
                        project_state.get("projectName")):
                    break
            except (DivisiError, OSError, TestFailure):
                time.sleep(0.2)
                continue
            time.sleep(0.1)
        require(bool(project_summary.get("revision")), "private demo project did not become inspectable")
        base_revision = str(project_summary["revision"])
        base_project = project_data(client, "main", base_revision)
        initial_cutoff = device_cutoff(base_project)
        before_history = history_revisions(client)
        run_suffix = uuid.uuid4().hex[:10]
        submit_clients = open_render_clients(gateway_socket)
        candidate_slots = []
        candidate_baseline = {}
        for index, candidate_client in enumerate(submit_clients):
            slot = "A" if index % 2 == 0 else "B"
            cutoff = 8_000.0 if slot == "A" else 9_600.0
            branch = f"gui-conc-{slot.lower()}-{index}-{run_suffix}"
            try:
                revision = candidate_revision(
                    candidate_client, base_revision, branch, cutoff, f"{run_suffix}-{index}")
            except DivisiError:
                raise TestFailure("SDK did not authorize a private render candidate for its worker session") from None
            candidate = {"slot": slot, "branch": branch, "revision": revision,
                         "cutoff_hz": cutoff, "client": candidate_client}
            candidate_slots.append(candidate)
            candidate_baseline[branch] = revision
        require(len({item["revision"] for item in candidate_slots}) == MAX_OUTSTANDING_JOBS,
                "independent render sessions did not create distinct immutable candidate revisions")
        require(summary_data(client, "main").get("revision") == base_revision,
                "private candidate creation changed the main project head")

        stage = "private_audio_readiness_and_real_playback"
        engine = engine_stats(bridge)
        pw = pipewire_snapshot(engine)
        require(engine.get("pipewire_connected") is True and pw.get("state") == "streaming" and
                int(pw.get("sample_rate", 0)) == RATE and int(pw.get("quantum", 0)) == QUANTUM,
                "desktop did not connect to the isolated 48 kHz/128-frame output")
        track_box = bounds(bridge, f"track:{TRACK}")
        probe = None
        window, _ = private_window(auth, app_pid)
        # The readout crop is known only after selecting the real track with XTEST.
        temporary_dial = bounds(bridge, DIAL) if False else None
        # Construct a short-lived XTEST connection using a bounded whole-window crop, then
        # replace it with the exact QML readout crop once Chord Bus has been selected.
        probe = XTestProbe(auth, window,
                           {"x": 0, "y": 0, "width": 32, "height": 16})
        track_point = probe.point(float(track_box["x"]) + float(track_box["width"]) / 2,
                                  float(track_box["y"]) + float(track_box["height"]) / 2)
        probe.click(*track_point)
        track_values = bridge.request("read", objectName=f"track:{TRACK}",
                                      properties=["current"]).get("values", {})
        require(isinstance(track_values, dict) and track_values.get("current") is True,
                "XTEST click did not select the real Chord Bus track")
        dial = bounds(bridge, DIAL)
        readout_bounds = bounds(bridge, READOUT)
        require(dial.get("enabled") is True and float(dial["height"]) > 40 and
                float(readout_bounds["width"]) > 0 and float(readout_bounds["height"]) > 0,
                "Chord Bus cutoff is not a visible editable QML control")
        probe.close()
        probe = XTestProbe(auth, window, readout_bounds)
        mouse_x = round(float(dial["x"]) + float(dial["width"]) / 2)
        mouse_y = round(float(dial["y"]) + float(dial["height"]) * 0.55)
        px, py = probe.point(mouse_x, mouse_y)
        play_bounds = bounds(bridge, "transport.play")
        play_point = probe.point(float(play_bounds["x"]) + float(play_bounds["width"]) / 2,
                                 float(play_bounds["y"]) + float(play_bounds["height"]) / 2)
        controller = controller_stats(bridge)
        transport = controller.get("transport", {})
        require(isinstance(transport, dict), "musical transport stats are unavailable")
        if transport.get("playing") is not True:
            probe.click(*play_point)
        play_deadline = time.monotonic() + 5
        while time.monotonic() < play_deadline:
            controller = controller_stats(bridge)
            transport = controller.get("transport", {})
            if isinstance(transport, dict) and transport.get("playing") is True:
                break
            time.sleep(0.05)
        require(isinstance(transport, dict) and transport.get("playing") is True,
                "real XTEST Play-button click did not start musical playback")
        start_position = finite_number(transport.get("playheadQuarterNotes"))
        time.sleep(0.25)
        transport = controller_stats(bridge).get("transport", {})
        settle_position = finite_number(transport.get("playheadQuarterNotes")) if isinstance(transport, dict) else None
        require(start_position is not None and settle_position is not None and
                not math.isclose(start_position, settle_position, rel_tol=0, abs_tol=1e-9),
                "musical playhead did not advance after real Play input")

        stage = "authorized_observation_queue_fill"
        with ThreadPoolExecutor(max_workers=MAX_OUTSTANDING_JOBS) as pool:
            futures = [pool.submit(submit_render, submit_clients[index], candidate_slots[index])
                       for index in range(MAX_OUTSTANDING_JOBS)]
            jobs = [future.result() for future in futures]
        counters["submitted"] = len(jobs)
        counters["max_outstanding"] = len(jobs)
        occupancy_start = await_initial_occupancy(
            client, bridge, jobs, runtime_data, counters)
        configured = get_counter(occupancy_start, "configuredWorkers", "configured_workers")
        effective = get_counter(occupancy_start, "effectiveConcurrency", "effective_concurrency")
        require(configured is not None and effective is not None and configured >= ACTIVE_WORKERS and effective >= 1,
                "Observation provider did not expose at least two configured worker slots")
        queue_stop = threading.Event()
        queue_errors.clear()
        queue_thread = threading.Thread(
            target=background_render_window,
            args=(client, jobs, counters, runtime_data, queue_stop, queue_errors),
            name="gui-concurrent-observation-jobs", daemon=False)
        queue_thread.start()

        stage = "held_gesture_calibration"
        initial_ui = read_cutoff(bridge)
        initial_pixels = probe.capture()
        probe.move(px, py)
        probe.press()
        held = True
        endpoint_values: list[dict[str, Any]] = []
        endpoint_pixels: list[str] = []
        for delta in (-16, 16):
            old_value = read_cutoff(bridge)["value"]
            probe.move(px, py + delta)
            deadline = time.monotonic() + 1.5
            sample: dict[str, Any] | None = None
            signature: str | None = None
            while time.monotonic() < deadline:
                current = read_cutoff(bridge)
                pixel = probe.capture()
                if not math.isclose(current["value"], old_value, rel_tol=0, abs_tol=1e-9):
                    sample, signature = current, pixel
                    break
                time.sleep(0.025)
            require(sample is not None and signature is not None,
                    "held XTEST drag did not change the read-only QML cutoff value")
            endpoint_values.append(sample)
            endpoint_pixels.append(signature)
        require(not math.isclose(endpoint_values[0]["value"], endpoint_values[1]["value"],
                                 rel_tol=0, abs_tol=1e-9),
                "held-drag calibration values did not distinguish the endpoints")
        require(endpoint_values[0]["display"] != endpoint_values[1]["display"],
                "held-drag calibration displayed text did not distinguish the endpoints")
        # QML's displayed readout is the landed guard; pixel glyph changes are reported separately.

        input_probe = XTestProbe(auth, window, readout_bounds)
        input_x, input_y = input_probe.point(mouse_x, mouse_y)
        stage = "measured_gui_concurrent_gesture"
        verified_before_drag = counters["completed_verified"]
        verified_at_input_end = 0
        verified_after_worker_stop = 0
        timer_started_ns = time.monotonic_ns()
        end_ns = timer_started_ns + int(args.duration_seconds * 1_000_000_000)
        interval_ns = int(1_000_000_000 / args.rate_hz)
        input_stop = threading.Event()
        input_errors.clear()
        input_thread = threading.Thread(
            target=drive_xtest_stream,
            kwargs={"probe": input_probe, "start_ns": timer_started_ns,
                    "end_ns": end_ns, "interval_ns": interval_ns,
                    "x": input_x, "y": input_y, "counters": counters,
                    "stop": input_stop, "errors": input_errors},
            name="gui-concurrent-xtest-driver", daemon=False)
        input_thread.start()
        if input_errors:
            raise TestFailure(input_errors[0])
        next_queue_ns = timer_started_ns
        next_ui_ns = timer_started_ns
        next_engine_ns = timer_started_ns
        next_revision_ns = timer_started_ns + 1_000_000_000
        next_checkpoint_ns = timer_started_ns + 60_000_000_000
        last_ui_value: float | None = None
        last_pixel: str | None = None
        last_callback: int | None = None
        last_frames: int | None = None
        last_revision = base_revision
        last_active = 2
        if queue_errors:
            raise TestFailure(queue_errors[0])
        while time.monotonic_ns() < end_ns:
            now = time.monotonic_ns()
            if queue_errors:
                raise TestFailure(queue_errors[0])
            if input_errors:
                raise TestFailure(input_errors[0])

            if now >= next_queue_ns:
                engine = engine_stats(bridge)
                observations = observation_snapshot(engine)
                active, running, queued = get_active_queue(observations)
                if active is None or running is None or queued is None:
                    counters["provider_stats_unavailable"] = True
                    pressure_value = None
                else:
                    counters["occupancy_samples"] += 1
                    counters["min_active"] = active if counters["min_active"] is None else min(counters["min_active"], active)
                    counters["max_active"] = max(counters["max_active"], active)
                    counters["min_running"] = running if counters["min_running"] is None else min(counters["min_running"], running)
                    counters["max_running"] = max(counters["max_running"], running)
                    counters["min_queued"] = queued if counters["min_queued"] is None else min(counters["min_queued"], queued)
                    counters["max_queued"] = max(counters["max_queued"], queued)
                    pressure_value = observations.get("realtimePressure", observations.get("realtime_pressure"))
                    pressure_running_ok = (running == ACTIVE_WORKERS or
                                           (running == ACTIVE_WORKERS - 1 and pressure_value is True))
                    if active != ACTIVE_WORKERS or queued > STANDBY_JOBS or not pressure_running_ok:
                        counters["occupancy_gaps"] += 1
                    last_active = running
                if isinstance(pressure_value, bool):
                    counters["pressure_samples"] += 1
                    counters["queue_pressure_observed"] |= pressure_value
                waiter_count = get_counter(observations, "pressureWaiters", "pressure_waiters")
                pressure_wait_count = get_counter(observations, "pressureWaits", "pressure_waits")
                limited_count = get_counter(observations, "pressureLimitedJobs", "pressure_limited_jobs")
                effective_count = get_counter(observations, "effectiveConcurrency", "effective_concurrency")
                if waiter_count is not None:
                    counters["pressure_waiter_values"].append(waiter_count)
                if pressure_wait_count is not None:
                    counters["pressure_wait_values"].append(pressure_wait_count)
                if limited_count is not None:
                    counters["pressure_limited_values"].append(limited_count)
                if effective_count is not None:
                    counters["effective_concurrency_samples"].append(effective_count)
                next_queue_ns = now + int(QUEUE_POLL_S * 1_000_000_000)
                continue

            now = time.monotonic_ns()
            if now >= next_ui_ns:
                ui = read_cutoff(bridge)
                pixel = probe.capture()
                counters["ui_values"].add(round(ui["value"], 9))
                counters["ui_displays"].add(ui["display"])
                counters["pixel_signatures"].add(pixel)
                if last_ui_value is not None and not math.isclose(ui["value"], last_ui_value,
                                                                    rel_tol=0, abs_tol=1e-9):
                    counters["ui_value_changes"] += 1
                if last_pixel is not None and pixel != last_pixel:
                    counters["ui_pixel_changes"] += 1
                last_ui_value, last_pixel = ui["value"], pixel
                next_ui_ns = now + int(UI_POLL_S * 1_000_000_000)
                continue

            now = time.monotonic_ns()
            if now >= next_engine_ns:
                engine = engine_stats(bridge)
                pw = pipewire_snapshot(engine)
                engine_counters = engine.get("counters", {})
                if not isinstance(engine_counters, dict):
                    engine_counters = {}
                controller = controller_stats(bridge)
                transport = controller.get("transport", {})
                position = finite_number(transport.get("playheadQuarterNotes")) if isinstance(transport, dict) else None
                if position is not None:
                    counters["transport_positions"].append(position)
                callbacks = first_counter(get_counter(engine_counters, "pipewire_callbacks", "callbacks"),
                                          get_counter(pw, "callbacks"))
                frames = first_counter(get_counter(engine_counters, "pipewire_frames", "frames_processed"),
                                       get_counter(pw, "frames_processed"))
                callback_overruns = first_counter(get_counter(engine_counters, "callback_overruns"),
                                                  get_counter(pw, "callback_overruns"))
                pipe_xruns = first_counter(get_counter(engine_counters, "pipewire_xruns"),
                                           get_counter(pw, "pipewire_xruns"))
                local_xruns = first_counter(get_counter(engine_counters, "xruns", "local_xruns"),
                                            get_counter(pw, "local_xruns", "xruns"))
                for name, value in (("callbacks", callbacks), ("frames_processed", frames),
                                    ("callback_overruns", callback_overruns),
                                    ("pipewire_xruns", pipe_xruns), ("local_xruns", local_xruns)):
                    if value is None:
                        counters["engine_stats_missing"].add(name)
                    elif name == "callbacks":
                        counters["callback_values"].append(value)
                    elif name == "frames_processed":
                        counters["frame_values"].append(value)
                    elif name == "callback_overruns":
                        counters["callback_overruns"].append(value)
                    elif name == "pipewire_xruns":
                        counters["pipewire_xruns"].append(value)
                    elif name == "local_xruns":
                        counters["local_xruns"].append(value)
                counters["engine_samples"] += 1
                if callbacks is not None:
                    if last_callback is not None:
                        require(callbacks >= last_callback, "PipeWire callback counter moved backwards")
                    last_callback = callbacks
                if frames is not None:
                    if last_frames is not None:
                        require(frames >= last_frames, "PipeWire frame counter moved backwards")
                    last_frames = frames
                if isinstance(transport, dict) and transport.get("playing") is not True:
                    raise TestFailure("musical transport stopped during the measured GUI drag")
                if isinstance(transport, dict) and position is None:
                    counters["engine_stats_missing"].add("transport_playhead")
                next_engine_ns = now + int(ENGINE_POLL_S * 1_000_000_000)
                continue

            now = time.monotonic_ns()
            if now >= next_revision_ns:
                summary = summary_data(client, "main")
                revision = str(summary.get("revision", ""))
                require(revision == base_revision,
                        "main project revision changed before the held GUI gesture was released")
                if revision != last_revision:
                    counters["main_revision_changes_during_drag"] += 1
                last_revision = revision
                next_revision_ns = now + 1_000_000_000
                continue

            now = time.monotonic_ns()
            if now >= next_checkpoint_ns:
                counters["minute_checkpoints"].append({
                    "elapsed_s": round((now - timer_started_ns) / 1e9, 3),
                    "input_events": counters["input_count"],
                    "completed_jobs_verified": counters["completed_verified"],
                    "last_sampled_active_jobs": last_active,
                    "ui_value_changes": counters["ui_value_changes"],
                    "engine_samples": counters["engine_samples"],
                })
                next_checkpoint_ns += 60_000_000_000
                continue
            due = min(next_queue_ns, next_ui_ns, next_engine_ns,
                      next_revision_ns, next_checkpoint_ns, end_ns)
            sleep_ns = due - time.monotonic_ns()
            if sleep_ns > 0:
                time.sleep(min(sleep_ns / 1e9, 0.01))

        timer_ended_ns = time.monotonic_ns()
        require(input_stop is not None and input_thread is not None,
                "XTEST input driver was not started")
        input_stop.set()
        input_thread.join(timeout=10)
        require(not input_thread.is_alive(), "XTEST input driver did not stop cleanly")
        if input_errors:
            raise TestFailure(input_errors[0])
        verified_at_input_end = counters["completed_verified"]
        probe.release()
        held = False
        require(queue_stop is not None and queue_thread is not None,
                "offline job manager was not started")
        queue_stop.set()
        queue_thread.join(timeout=30)
        require(not queue_thread.is_alive(), "offline job manager did not stop cleanly")
        if queue_errors:
            raise TestFailure(queue_errors[0])
        verified_after_worker_stop = counters["completed_verified"]
        stage = "post_gesture_project_provenance"
        deadline = time.monotonic() + 5.0
        while True:
            final_cutoff_ui = read_cutoff(bridge)
            final_project = project_data(client, "main")
            final_revision = str(summary_data(client, "main").get("revision", ""))
            final_project_cutoff = device_cutoff(final_project)
            if math.isclose(final_cutoff_ui["value"], final_project_cutoff,
                            rel_tol=0, abs_tol=0.1):
                break
            if time.monotonic() >= deadline:
                raise TestFailure("final SDK Chord Bus cutoff did not settle to the actual QML readout")
            time.sleep(0.05)
        require(math.isclose(final_cutoff_ui["value"], final_project_cutoff,
                             rel_tol=0, abs_tol=0.1),
                "final SDK Chord Bus cutoff does not match the actual QML readout")
        require(math.isclose(final_cutoff_ui["value"], initial_cutoff, rel_tol=0, abs_tol=0.1) is False,
                "the XTEST gesture ended at the original cutoff; final edit did not land")
        unexpected_project_changes = changed_paths(
            normalized_project(base_project), normalized_project(final_project))
        require(not unexpected_project_changes,
                "project state changed outside the intended cutoff parameter: " +
                ", ".join(unexpected_project_changes[:12]))
        after_history = history_revisions(client)
        require(len(after_history) >= len(before_history) and
                len(after_history) - len(before_history) <= 1,
                "GUI drag generated more than one main history revision")
        added_revisions = [item for item in after_history if item not in set(before_history)]
        require(len(added_revisions) <= 1,
                "main project journal contains multiple revisions from one held drag")
        require(counters["input_count"] >= int(args.duration_seconds * args.rate_hz * 0.95),
                "fewer than 95% of the requested XTEST motions were delivered")
        elapsed = ((timer_ended_ns or time.monotonic_ns()) - timer_started_ns) / 1e9
        event_span = ((counters["input_last_ns"] - counters["input_first_ns"]) / 1e9
                      if counters["input_first_ns"] is not None and counters["input_last_ns"] is not None
                      else 0.0)
        achieved_rate = (counters["input_count"] - 1) / event_span if counters["input_count"] > 1 and event_span > 0 else 0.0
        require(achieved_rate > 10.0,
                "achieved XTEST held-drag cadence was not strictly above 10 Hz")
        require(counters["occupancy_samples"] > 0 and not counters["provider_stats_unavailable"] and
                counters["occupancy_gaps"] == 0 and counters["min_active"] == ACTIVE_WORKERS and
                counters["min_running"] >= ACTIVE_WORKERS - 1 and
                counters["max_queued"] <= STANDBY_JOBS,
                "two active Observation jobs and the bounded standby queue were not continuously proven")
        require(len(counters["ui_values"]) >= 2 and counters["ui_value_changes"] > 0 and
                len(counters["ui_displays"]) >= 2,
                "read-only QML cutoff value/display did not change during the held drag")
        require(len(counters["transport_positions"]) >= 2 and
                any(b > a for a, b in zip(counters["transport_positions"], counters["transport_positions"][1:])),
                "musical playhead did not progress during the measured interval")
        for candidate in candidate_slots:
            require(summary_data(candidate["client"], candidate["branch"]).get("revision") ==
                    candidate_baseline[candidate["branch"]],
                    "pinned candidate branch head changed during its offline renders")
        summary_after = summary_data(client, "main")
        require(summary_after.get("revision") == final_revision,
                "main project head changed after final project-state verification")

        stage = "drain_and_cleanup_active_jobs"
        drain_deadline = time.monotonic() + 35
        while jobs and time.monotonic() < drain_deadline:
            active_jobs: list[dict[str, Any]] = []
            for job in jobs:
                state = job_state(client, job)
                if state == "completed":
                    meta = verify_render_result(client, job, runtime_data)
                    record_verified_job(counters, meta)
                elif state in {"queued", "running"}:
                    active_jobs.append(job)
                elif state in {"failed", "cancelled"}:
                    counters["failed"] += 1
                    raise TestFailure("an offline job failed/cancelled during final drain")
                else:
                    raise TestFailure("offline job has an unsupported final lifecycle state")
            jobs = active_jobs
            if jobs:
                time.sleep(0.15)
        require(not jobs, "offline job workers did not drain before private shutdown")
        require(counters["failed"] == 0, "one or more offline jobs failed")
        require(counters["completed_verified"] > 0 and all(counters["slot_verified"].values()),
                "both candidate slots did not complete and verify nonzero provider PCM")
        require(all(value == 0 for value in counters["callback_overruns"]),
                "existing PipeWire callback-overrun telemetry recorded an overrun")
        require(all(value == 0 for value in counters["pipewire_xruns"]),
                "existing PipeWire telemetry recorded an xrun")
        require(all(value == 0 for value in counters["local_xruns"]),
                "existing live-engine telemetry recorded a local xrun")
        require(counters["callback_values"] and counters["frame_values"] and
                counters["callback_values"][-1] > counters["callback_values"][0] and
                counters["frame_values"][-1] > counters["frame_values"][0],
                "existing callback/frame counters did not progress or were unavailable")
        result.update({
            "status": "measured", "failure_stage": None, "failure_reason": None,
            "measurement": {
                "duration_s": elapsed, "gesture": {
                    "event_stream_duration_s": event_span,
                    "events": counters["input_count"], "late_events": counters["late_events"],
                    "max_schedule_lateness_ms": counters["max_lateness_ms"],
                    "interval_ms_min": min(counters["input_intervals_ms"], default=None),
                    "interval_ms_max": max(counters["input_intervals_ms"], default=None),
                    "manual_input_target": f"{DEVICE}/{PARAM}",
                    "held_drag_endpoint_values": [item["value"] for item in endpoint_values],
                    "final_ui_value": final_cutoff_ui["value"],
                    "final_ui_display": final_cutoff_ui["display"],
                    "final_project_cutoff": final_project_cutoff,
                    "final_revision_changed": final_revision != base_revision,
                    "main_history_revisions_added": len(added_revisions),
                    "project_state_only_intended_cutoff_changed": True,
                    "ui_value_change_samples": counters["ui_value_changes"],
                    "distinct_sampled_ui_values": len(counters["ui_values"]),
                    "distinct_sampled_ui_displays": len(counters["ui_displays"]),
                    "ui_pixel_change_samples": counters["ui_pixel_changes"],
                    "distinct_readout_pixel_signatures": len(counters["pixel_signatures"]),
                    "pixel_readout_change_status": ("measured" if len(counters["pixel_signatures"]) > 1
                                                     else "unmeasured"),
                    "pixel_crop_window": {"x": probe.cx, "y": probe.cy,
                                           "width": probe.cw, "height": probe.ch},
                    "pixel_format": probe.pixel_format,
                    "pixel_samples": probe.capture_count,
                    "max_pixel_sample_gap_ms": probe.max_capture_gap_ns / 1e6,
                },
                "playback": {
                    "playing_before_and_during": True,
                    "playhead_start_qn": start_position,
                    "playhead_after_start_qn": settle_position,
                    "playhead_samples": len(counters["transport_positions"]),
                    "playhead_progressed_during_measurement": True,
                },
                "observation_queue": {
                    "required_active_jobs": ACTIVE_WORKERS,
                    "initial_standby_queued_jobs": STANDBY_JOBS,
                    "standby_queue_bound_jobs": STANDBY_JOBS,
                    "outstanding_window_bound": MAX_OUTSTANDING_JOBS,
                    "occupancy_sample_interval_target_ms": QUEUE_POLL_S * 1000,
                    "occupancy_samples": counters["occupancy_samples"],
                    "min_active_jobs": counters["min_active"], "max_active_jobs": counters["max_active"],
                    "min_running_jobs": counters["min_running"], "max_running_jobs": counters["max_running"],
                    "min_queued_jobs": counters["min_queued"], "max_queued_jobs": counters["max_queued"],
                    "occupancy_gap_samples": counters["occupancy_gaps"],
                    "max_outstanding_jobs": counters["max_outstanding"],
                    "jobs_submitted": counters["submitted"],
                    "jobs_verified_before_drag": verified_before_drag,
                    "jobs_verified_by_input_end": verified_at_input_end,
                    "jobs_verified_by_worker_stop": verified_after_worker_stop,
                    "jobs_verified_during_final_drain": (
                        counters["completed_verified"] - verified_after_worker_stop),
                    "jobs_completed_pcm_and_provenance_verified": counters["completed_verified"],
                    "jobs_failed": counters["failed"], "jobs_cancelled": counters["cancelled"],
                    "candidate_a_verified_jobs": counters["slot_verified"]["A"],
                    "candidate_b_verified_jobs": counters["slot_verified"]["B"],
                    "candidate_revisions_pinned": True,
                    "candidate_revisions_distinct":
                        len({item["revision"] for item in candidate_slots}) == len(candidate_slots),
                    "unique_pcm_sha256_count": len(counters["unique_pcm_hashes"]),
                    "last_verified_artifact_by_slot": counters["last_verified_by_slot"],
                    "pressure_observed": (counters["queue_pressure_observed"]
                                           if counters["pressure_samples"] else None),
                    "pressure_metric_samples": counters["pressure_samples"],
                    "effective_concurrency_min": min(counters["effective_concurrency_samples"], default=None),
                    "effective_concurrency_max": max(counters["effective_concurrency_samples"], default=None),
                    "pressure_waiters_max": max(counters["pressure_waiter_values"], default=None),
                    "pressure_waits_first_last": (
                        [counters["pressure_wait_values"][0], counters["pressure_wait_values"][-1]]
                        if counters["pressure_wait_values"] else None),
                    "pressure_limited_jobs_max": max(counters["pressure_limited_values"], default=None),
                    "unmeasured_fields": [
                        name for name, values in (
                            ("realtime_pressure", counters["pressure_samples"]),
                            ("effective_concurrency", counters["effective_concurrency_samples"]),
                            ("pressure_waiters", counters["pressure_waiter_values"]),
                            ("pressure_waits", counters["pressure_wait_values"]),
                            ("pressure_limited_jobs", counters["pressure_limited_values"]),
                        ) if not values
                    ],
                },
                "engine_stats": {
                    "source": "DebugBridge stats only; no synthetic pressure or external metric injection",
                    "samples": counters["engine_samples"],
                    "callbacks_first_last_delta": ([counters["callback_values"][0],
                                                     counters["callback_values"][-1],
                                                     counters["callback_values"][-1] - counters["callback_values"][0]]
                                                    if counters["callback_values"] else None),
                    "frames_processed_first_last_delta": ([counters["frame_values"][0],
                                                           counters["frame_values"][-1],
                                                           counters["frame_values"][-1] - counters["frame_values"][0]]
                                                          if counters["frame_values"] else None),
                    "callback_overruns": (max(counters["callback_overruns"])
                                          if counters["callback_overruns"] else None),
                    "pipewire_xruns": (max(counters["pipewire_xruns"])
                                       if counters["pipewire_xruns"] else None),
                    "local_xruns": (max(counters["local_xruns"])
                                    if counters["local_xruns"] else None),
                    "unmeasured_fields": sorted(counters["engine_stats_missing"]),
                    "realtime_pressure_observed": (counters["queue_pressure_observed"]
                                                    if counters["pressure_samples"] else None),
                },
                "revision_guard": {
                    "main_head_unchanged_while_drag_held": True,
                    "history_revisions_added_total": len(added_revisions),
                    "history_flooded": False,
                    "project_state_unchanged_except_cutoff": True,
                    "final_revision": final_revision,
                    "base_revision": base_revision,
                },
                "minute_checkpoints": counters["minute_checkpoints"],
                "qml_errors": "pending_until_desktop_exit",
            },
        })
    except TestFailure as error:
        elapsed_failure = ((time.monotonic_ns() - timer_started_ns) / 1e9
                           if timer_started_ns is not None else None)
        result.update({"status": "failed", "failure_stage": stage,
                       "failure_reason": str(error),
                       "diagnostic_counts": {
                           "input_events": counters["input_count"],
                           "input_event_floor": int(args.duration_seconds * args.rate_hz * 0.95),
                           "elapsed_s": elapsed_failure,
                           "completed_jobs_verified": counters["completed_verified"],
                           "jobs_submitted": counters["submitted"],
                           "queue_samples": counters["occupancy_samples"],
                           "queue_min_running": counters["min_running"],
                           "queue_gaps": counters["occupancy_gaps"],
                           "ui_value_changes": counters["ui_value_changes"],
                           "ui_pixel_changes": counters["ui_pixel_changes"],
                           "engine_samples": counters["engine_samples"],
                           "callbacks_first_last": ([counters["callback_values"][0],
                                                     counters["callback_values"][-1]]
                                                    if counters["callback_values"] else None),
                           "frames_first_last": ([counters["frame_values"][0],
                                                  counters["frame_values"][-1]]
                                                 if counters["frame_values"] else None),
                           "unmeasured_stats": sorted(counters["engine_stats_missing"]),
                       }})
    except BaseException as error:
        result.update({"status": "failed", "failure_stage": stage,
                       "failure_reason": f"unexpected_{type(error).__name__}"})
    finally:
        if input_stop is not None:
            input_stop.set()
        if input_thread is not None:
            input_thread.join(timeout=15)
            if input_thread.is_alive():
                result["status"] = "failed"
                result.setdefault("failure_stage", "xtest_driver_cleanup")
                result.setdefault("failure_reason", "xtest_driver_did_not_stop")
        if input_probe is not None:
            try:
                input_probe.close()
            except BaseException:
                result["input_probe_close_error"] = True
        if probe is not None:
            try:
                probe.release()
                held = False
            except BaseException:
                result["gesture_release_error"] = True
            try:
                probe.close()
            except BaseException:
                result["pixel_probe_close_error"] = True
        if queue_stop is not None:
            queue_stop.set()
        if queue_thread is not None:
            queue_thread.join(timeout=30)
            if queue_thread.is_alive():
                result["status"] = "failed"
                result.setdefault("failure_stage", "offline_job_manager_cleanup")
                result.setdefault("failure_reason", "offline_job_manager_did_not_stop")
        if queue_errors:
            result["status"] = "failed"
            result.setdefault("failure_stage", "offline_job_manager")
            result.setdefault("failure_reason", queue_errors[0])
        for submit_client in submit_clients:
            try:
                submit_client.close()
            except BaseException:
                result["sdk_submit_client_close_error"] = True
        if client is not None:
            try:
                client.close()
            except BaseException:
                result["sdk_close_error"] = True
        if bridge is not None:
            try:
                bridge.close()
            except BaseException:
                result["debug_bridge_close_error"] = True
        if proc is not None and proc.poll() is None:
            try:
                if app_pid is not None:
                    close_result = workflow.request_native_window_close(app_pid)
                proc.wait(timeout=20)
            except BaseException:
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                    proc.wait(timeout=5)
                except (ProcessLookupError, subprocess.TimeoutExpired):
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        pass
        if proc is not None:
            result["desktop_process_exit_code"] = proc.returncode
            if proc.returncode != 0:
                result["status"] = "failed"
                result.setdefault("failure_stage", "desktop_shutdown")
                result.setdefault("failure_reason", "desktop_or_private_xvfb_exit_nonzero")
        log.close()
        qml_error_count = report_qml_errors(log_path)
        result["qml_errors"] = qml_error_count if qml_error_count >= 0 else None
        log_path.unlink(missing_ok=True)
        if qml_error_count > 0:
            result["status"] = "failed"
            result.setdefault("failure_stage", "qml_diagnostics")
            result.setdefault("failure_reason", "qml_error_logged")
        debug_cleanup = socket_cleanup(debug_socket)
        gateway_cleanup = socket_cleanup(gateway_socket)
        result["socket_cleanup"] = {"debug_socket_absent": debug_cleanup["absent_after_app_exit"] or debug_cleanup["removed_by_harness"],
                                    "gateway_socket_absent": gateway_cleanup["absent_after_app_exit"] or gateway_cleanup["removed_by_harness"],
                                    "socket_path_leaked_by_app": debug_cleanup["removed_by_harness"] or gateway_cleanup["removed_by_harness"]}
        if not result["socket_cleanup"]["debug_socket_absent"] or not result["socket_cleanup"]["gateway_socket_absent"]:
            result["status"] = "failed"
            result.setdefault("failure_stage", "socket_cleanup")
            result.setdefault("failure_reason", "private_socket_cleanup_failed")
        if debug_cleanup["removed_by_harness"] or gateway_cleanup["removed_by_harness"]:
            result["status"] = "failed"
            result.setdefault("failure_stage", "socket_cleanup")
            result.setdefault("failure_reason", "application_left_private_socket_after_exit")
        result["gesture_released"] = not held and (probe is None or not probe.down)
        if not result["gesture_released"]:
            result["status"] = "failed"
            result.setdefault("failure_stage", "gesture_cleanup")
            result.setdefault("failure_reason", "mouse_button_may_remain_held")
        result["orderly_window_close"] = bool(close_result.get("event_sent")) and \
            proc is not None and proc.returncode == 0
        if not result["orderly_window_close"]:
            result["status"] = "failed"
            result.setdefault("failure_stage", "desktop_shutdown")
            result.setdefault("failure_reason", "native_window_close_not_proven")
        if private.exists():
            shutil.rmtree(private, ignore_errors=True)
        try:
            gateway_dir.rmdir()
            runtime_socket_dir.rmdir()
        except OSError:
            pass
    if result.get("status") == "measured":
        measurement = result.get("measurement", {})
        measurement["qml_errors"] = qml_error_count
        measurement["socket_cleanup"] = result["socket_cleanup"]
        measurement["gesture_released"] = result["gesture_released"]
        measurement["orderly_window_close"] = result["orderly_window_close"]
    return result


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", action="store_true", help="explicitly launch private Xvfb/PipeWire")
    parser.add_argument("--binary", type=Path, default=DEFAULT_BINARY,
                        help="frozen desktop binary; default is build/desktop-dev/divisi")
    parser.add_argument("--binary-source-commit",
                        help="optional explicit 40-hex source revision declaration; never inferred")
    parser.add_argument("--duration-seconds", type=float, default=600.0,
                        help="held-drag measurement duration (5..3600; default 600)")
    parser.add_argument("--rate-hz", type=float, default=11.0,
                        help="actual XTEST pointer-motion target rate; must be >10 and <=30")
    parser.add_argument("--output", type=Path, help="new JSON report path; parent must already exist")
    parser.add_argument("--_inner", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--out", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if sys.prefix == sys.base_prefix:
        parser.error("use a virtualenv Python interpreter")
    if (args.binary_source_commit is not None and
            not re.fullmatch(r"[0-9a-fA-F]{40}", args.binary_source_commit)):
        parser.error("binary-source-commit must be exactly 40 hexadecimal characters")
    if not math.isfinite(args.duration_seconds) or not 5 <= args.duration_seconds <= 3600:
        parser.error("duration-seconds must be between 5 and 3600")
    if not math.isfinite(args.rate_hz) or not 10 < args.rate_hz <= 30:
        parser.error("rate-hz must be greater than 10 and at most 30")
    if args._inner and (not args.run or args.out is None):
        parser.error("private inner mode requires --run and --out")
    return args


def inner_main(args: argparse.Namespace) -> int:
    if sys.prefix == sys.base_prefix:
        print(json.dumps({"status": "failed", "failure_reason": "project_virtualenv_required"}))
        return 2
    out = Path(os.path.abspath(args.out))
    if out.is_symlink() or not out.is_dir() or not out.name.startswith("gui-concurrent-run-"):
        print(json.dumps({"status": "failed", "failure_reason": "unsafe_private_run_directory"}))
        return 2
    reject_symlink_components(out)
    binary = args.binary.resolve()
    if not binary.is_file() or not os.access(binary, os.X_OK):
        print(json.dumps({"status": "failed", "failure_reason": "frozen_binary_unavailable"}))
        return 2
    result = run_private(args, out, binary)
    print(json.dumps(result, ensure_ascii=False, allow_nan=False), flush=True)
    return 0 if result.get("status") == "measured" else 1


def outer_main(args: argparse.Namespace) -> int:
    if not args.run:
        print(json.dumps({"status": "not_run", "run_flag_required": True,
                          "binary_source_commit": (args.binary_source_commit.lower()
                                                   if args.binary_source_commit else None),
                          "binary_source_commit_status": ("declared_by_operator"
                                                           if args.binary_source_commit else "unknown_unverified"),
                          "default_duration_seconds": args.duration_seconds,
                          "minimum_rate_hz_exclusive": 10,
                          "display": "private QHD Xvfb", "audio": "private PipeWire null sink"},
                         ensure_ascii=False, indent=2))
        return 0
    binary = args.binary.resolve()
    if not binary.is_file() or not os.access(binary, os.X_OK):
        print("frozen desktop binary is unavailable", file=sys.stderr)
        return 2
    try:
        run_dir, output = prepare_output(args.output)
    except (OSError, TestFailure, ValueError):
        print("unsafe output path; choose a new file in an existing directory", file=sys.stderr)
        return 2
    env = workflow.minimal_env()
    env["TMPDIR"] = "/tmp"
    command = ["bash", str(PIPEWIRE_RUNNER), sys.executable, str(Path(__file__).resolve()),
               "--_inner", "--run", "--out", str(run_dir), "--binary", str(binary),
               "--duration-seconds", str(args.duration_seconds), "--rate-hz", str(args.rate_hz)]
    if args.binary_source_commit:
        command.extend(["--binary-source-commit", args.binary_source_commit])
    started = datetime.now(timezone.utc)
    timeout = max(240, args.duration_seconds + 180)
    try:
        completed = subprocess.run(command, cwd=ROOT, env=env, text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   timeout=timeout, check=False)
        measurement: dict[str, Any] | None = None
        for line in reversed(completed.stdout.splitlines()):
            try:
                candidate = json.loads(line)
                if isinstance(candidate, dict) and "status" in candidate:
                    measurement = candidate
                    break
            except json.JSONDecodeError:
                continue
        if measurement is None:
            measurement = {"status": "failed", "failure_stage": "private_runner",
                           "failure_reason": "no_sanitized_measurement_record"}
        report = {
            "schema": "divisi.gui_concurrent/v1",
            "started_at_utc": started.isoformat(),
            "finished_at_utc": datetime.now(timezone.utc).isoformat(),
            "status": measurement.get("status", "failed"),
            "mode": "private_xvfb_xtest_live_playback_and_gateway_offline_observations",
            "binary_source_commit": (args.binary_source_commit.lower()
                                     if args.binary_source_commit else None),
            "binary_source_commit_status": ("declared_by_operator"
                                            if args.binary_source_commit else "unknown_unverified"),
            "parameters": {"duration_seconds": args.duration_seconds, "rate_hz": args.rate_hz,
                           "offline_render_seconds": RENDER_SECONDS,
                           "max_outstanding_jobs": MAX_OUTSTANDING_JOBS},
            "wrapper_exit_code": completed.returncode,
            "measurement": measurement,
        }
        write_json(output, report)
        print(str(output))
        return 0 if report["status"] == "measured" and completed.returncode == 0 else 1
    except (OSError, subprocess.TimeoutExpired, ValueError):
        if output.exists() or output.is_symlink():
            print("private run failed and report path is no longer fresh", file=sys.stderr)
            return 2
        report = {"schema": "divisi.gui_concurrent/v1", "status": "failed",
                  "failure_stage": "private_runner", "failure_reason": "runner_timeout_or_os_error",
                  "binary_source_commit": (args.binary_source_commit.lower()
                                           if args.binary_source_commit else None),
                  "binary_source_commit_status": ("declared_by_operator"
                                                  if args.binary_source_commit else "unknown_unverified"),
                  "parameters": {"duration_seconds": args.duration_seconds,
                                 "rate_hz": args.rate_hz}}
        try:
            write_json(output, report)
        except OSError:
            print("private run failed; sanitized report could not be written", file=sys.stderr)
            return 1
        print(str(output))
        return 1


def main() -> int:
    args = parse_args()
    if args._inner:
        return inner_main(args)
    if not args.run:
        return outer_main(args)
    return outer_main(args)


if __name__ == "__main__":
    raise SystemExit(main())
