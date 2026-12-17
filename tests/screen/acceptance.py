#!/usr/bin/env python3
"""Black-box display-density/text-size acceptance for the integrated desktop.

Run with the project-selected Python interpreter; optional --binary and --output-dir
arguments override the shared build and evidence paths.

All UI actions use DebugBridge QtTest mouse/key events. App state is private to
this run; captures and a JSON evidence report are written below the configured test output directory.
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
import zlib
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "tests" / "workflow") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests" / "workflow"))

from paths import BINARY, OUTPUT_DIR  # noqa: E402
from workflowctl import DebugBridgeClient  # noqa: E402

OUTPUT_ROOT = OUTPUT_DIR / "screen"
CONTROLS = (
    "display.compact", "display.normal", "display.comfortable",
    "display.minus", "display.plus", "display.scale", "display.scale.input", "display.reset",
)
SCREEN_PROBE = (
    "import ctypes, os; "
    "x = ctypes.CDLL('libX11.so.6'); "
    "x.XOpenDisplay.argtypes = [ctypes.c_char_p]; x.XOpenDisplay.restype = ctypes.c_void_p; "
    "d = x.XOpenDisplay(os.environ['DISPLAY'].encode()); "
    "assert d, 'cannot connect to the Xvfb display'; "
    "x.XDefaultScreen.argtypes = [ctypes.c_void_p]; x.XDefaultScreen.restype = ctypes.c_int; "
    "x.XDisplayWidth.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XDisplayWidth.restype = ctypes.c_int; "
    "x.XDisplayHeight.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XDisplayHeight.restype = ctypes.c_int; "
    "s = x.XDefaultScreen(d); "
    "print(f'SCREEN {x.XDisplayWidth(d, s)}x{x.XDisplayHeight(d, s)}', flush=True); "
    "x.XCloseDisplay.argtypes = [ctypes.c_void_p]; x.XCloseDisplay(d)"
)
WM_DELETE_PROBE = r"""
import ctypes
import os

class ClientData(ctypes.Union):
    _fields_ = [("b", ctypes.c_char * 20), ("s", ctypes.c_short * 10),
                ("l", ctypes.c_long * 5)]

class ClientMessage(ctypes.Structure):
    _fields_ = [("type", ctypes.c_int), ("serial", ctypes.c_ulong),
                ("send_event", ctypes.c_int), ("display", ctypes.c_void_p),
                ("window", ctypes.c_ulong), ("message_type", ctypes.c_ulong),
                ("format", ctypes.c_int), ("data", ClientData)]

class XEvent(ctypes.Union):
    _fields_ = [("xclient", ClientMessage), ("pad", ctypes.c_long * 24)]

class XWindowAttributes(ctypes.Structure):
    _fields_ = [
        ("x", ctypes.c_int), ("y", ctypes.c_int),
        ("width", ctypes.c_int), ("height", ctypes.c_int),
        ("border_width", ctypes.c_int), ("depth", ctypes.c_int),
        ("visual", ctypes.c_void_p), ("root", ctypes.c_ulong),
        ("class", ctypes.c_int), ("bit_gravity", ctypes.c_int),
        ("win_gravity", ctypes.c_int), ("backing_store", ctypes.c_int),
        ("backing_planes", ctypes.c_ulong), ("backing_pixel", ctypes.c_ulong),
        ("save_under", ctypes.c_int), ("colormap", ctypes.c_ulong),
        ("map_installed", ctypes.c_int), ("map_state", ctypes.c_int),
        ("all_event_masks", ctypes.c_long), ("your_event_mask", ctypes.c_long),
        ("do_not_propagate_mask", ctypes.c_long), ("override_redirect", ctypes.c_int),
        ("screen", ctypes.c_void_p),
    ]

x = ctypes.CDLL("libX11.so.6")
x.XOpenDisplay.argtypes = [ctypes.c_char_p]
x.XOpenDisplay.restype = ctypes.c_void_p
x.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
x.XDefaultRootWindow.restype = ctypes.c_ulong
x.XQueryTree.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                         ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_ulong),
                         ctypes.POINTER(ctypes.POINTER(ctypes.c_ulong)),
                         ctypes.POINTER(ctypes.c_uint)]
x.XQueryTree.restype = ctypes.c_int
x.XGetWindowAttributes.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                                   ctypes.POINTER(XWindowAttributes)]
x.XGetWindowAttributes.restype = ctypes.c_int
x.XGetWMProtocols.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                              ctypes.POINTER(ctypes.POINTER(ctypes.c_ulong)),
                              ctypes.POINTER(ctypes.c_int)]
x.XGetWMProtocols.restype = ctypes.c_int
x.XFetchName.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                         ctypes.POINTER(ctypes.c_char_p)]
x.XFetchName.restype = ctypes.c_int
x.XGetWindowProperty.argtypes = [
    ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_long, ctypes.c_long,
    ctypes.c_int, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_int),
    ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_ulong),
    ctypes.POINTER(ctypes.POINTER(ctypes.c_ubyte)),
]
x.XGetWindowProperty.restype = ctypes.c_int
x.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
x.XInternAtom.restype = ctypes.c_ulong
x.XFree.argtypes = [ctypes.c_void_p]
x.XSendEvent.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int,
                         ctypes.c_long, ctypes.POINTER(XEvent)]
x.XSendEvent.restype = ctypes.c_int
x.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
x.XCloseDisplay.argtypes = [ctypes.c_void_p]
d = x.XOpenDisplay(None)
if not d:
    raise SystemExit("cannot connect to the Xvfb display")

def property_value(window, atom, length=32):
    actual_type = ctypes.c_ulong()
    actual_format = ctypes.c_int()
    item_count = ctypes.c_ulong()
    bytes_after = ctypes.c_ulong()
    data = ctypes.POINTER(ctypes.c_ubyte)()
    status = x.XGetWindowProperty(d, window, atom, 0, length, 0, 0,
                                  ctypes.byref(actual_type), ctypes.byref(actual_format),
                                  ctypes.byref(item_count), ctypes.byref(bytes_after),
                                  ctypes.byref(data))
    if status != 0 or not data:
        return actual_format.value, None
    try:
        if actual_format.value == 8:
            return 8, ctypes.string_at(data, item_count.value)
        if actual_format.value == 32:
            values = ctypes.cast(data, ctypes.POINTER(ctypes.c_ulong))
            return 32, [values[i] for i in range(item_count.value)]
        return actual_format.value, None
    finally:
        x.XFree(data)

def window_title(window, net_wm_name):
    _, data = property_value(window, net_wm_name, 1024)
    if data:
        return data.decode("utf-8", "replace")
    name = ctypes.c_char_p()
    if x.XFetchName(d, window, ctypes.byref(name)) and name.value:
        title = name.value.decode("utf-8", "replace")
        x.XFree(name)
        return title
    return ""

root = x.XDefaultRootWindow(d)
root_return = ctypes.c_ulong()
parent_return = ctypes.c_ulong()
children = ctypes.POINTER(ctypes.c_ulong)()
count = ctypes.c_uint()
if not x.XQueryTree(d, root, ctypes.byref(root_return), ctypes.byref(parent_return),
                    ctypes.byref(children), ctypes.byref(count)):
    x.XCloseDisplay(d)
    raise SystemExit("XQueryTree failed")
delete_atom = x.XInternAtom(d, b"WM_DELETE_WINDOW", 0)
protocols_atom = x.XInternAtom(d, b"WM_PROTOCOLS", 0)
net_wm_name = x.XInternAtom(d, b"_NET_WM_NAME", 0)
net_wm_pid = x.XInternAtom(d, b"_NET_WM_PID", 0)
expected_pgid = int(os.environ["DIVISI_SCREEN_PGID"])
expected_width, expected_height = map(int, os.environ["DIVISI_SCREEN_EXPECTED_SIZE"].split("x"))
candidates = []
for i in range(count.value):
    window = children[i]
    attrs = XWindowAttributes()
    if not x.XGetWindowAttributes(d, window, ctypes.byref(attrs)):
        continue
    if attrs.map_state != 2 or attrs.width < 640 or attrs.height < 480:
        continue
    protocols = ctypes.POINTER(ctypes.c_ulong)()
    protocol_count = ctypes.c_int()
    if not x.XGetWMProtocols(d, window, ctypes.byref(protocols), ctypes.byref(protocol_count)):
        continue
    has_delete = any(protocols[j] == delete_atom for j in range(protocol_count.value))
    x.XFree(protocols)
    if not has_delete:
        continue
    title = window_title(window, net_wm_name)
    _, pids = property_value(window, net_wm_pid, 1)
    app_pid = pids[0] if pids else 0
    visible_title = "— divisi" in title.lower() or "divisi m1" in title.lower()
    try:
        pid_matches = app_pid > 0 and os.getpgid(app_pid) == expected_pgid
    except ProcessLookupError:
        pid_matches = False
    if not pid_matches and not visible_title:
        continue
    area = attrs.width * attrs.height
    candidates.append((area, window, title, app_pid, attrs.width, attrs.height, attrs.x, attrs.y))
x.XFree(children)
if not candidates:
    x.XCloseDisplay(d)
    raise SystemExit("no mapped app window with WM_DELETE_WINDOW and matching PID/title")
candidates.sort(reverse=True)
area, window, title, app_pid, width, height, wx, wy = candidates[0]
if abs(width - expected_width) > 2 or abs(height - expected_height) > 2:
    x.XCloseDisplay(d)
    raise SystemExit(f"selected app window geometry {width}x{height} != expected "
                     f"{expected_width}x{expected_height}: {title!r}, pid={app_pid}")
event = XEvent()
event.xclient.type = 33
event.xclient.serial = 0
event.xclient.send_event = 1
event.xclient.display = d
event.xclient.window = window
event.xclient.message_type = protocols_atom
event.xclient.format = 32
event.xclient.data.l[0] = delete_atom
event.xclient.data.l[1] = 0
sent = x.XSendEvent(d, window, 0, 0, ctypes.byref(event))
x.XSync(d, 0)
x.XCloseDisplay(d)
if not sent:
    raise SystemExit("XSendEvent(WM_DELETE_WINDOW) failed")
print(f"WM_DELETE_WINDOW target=0x{window:x} title={title!r} pid={app_pid} "
      f"geometry={width}x{height}+{wx}+{wy} area={area}")
"""
EPSILON = 0.02


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def nearly_equal(left: float, right: float, tolerance: float = EPSILON) -> bool:
    return abs(float(left) - float(right)) <= tolerance


def decode_png(png: bytes) -> tuple[int, int, int, list[bytes]]:
    """Decode common non-interlaced 8-bit PNG screenshots without extra packages."""
    require(png.startswith(b"\x89PNG\r\n\x1a\n"), "DebugBridge did not return a PNG")
    offset = 8
    width = height = bit_depth = color_type = 0
    compressed = bytearray()
    while offset + 12 <= len(png):
        length = int.from_bytes(png[offset:offset + 4], "big")
        kind = png[offset + 4:offset + 8]
        data = png[offset + 8:offset + 8 + length]
        if kind == b"IHDR":
            width, height, bit_depth, color_type = __import__("struct").unpack(">IIBBBBB", data)[:4]
        elif kind == b"IDAT":
            compressed.extend(data)
        elif kind == b"IEND":
            break
        offset += 12 + length
    require(width > 0 and height > 0, "PNG has no valid dimensions")
    require(bit_depth == 8 and color_type in (2, 6),
            f"unsupported screenshot PNG format: bit_depth={bit_depth}, color_type={color_type}")
    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    raw = zlib.decompress(compressed)
    require(len(raw) == height * (stride + 1), "unexpected PNG scanline data length")
    rows: list[bytes] = []
    previous = bytearray(stride)
    cursor = 0

    def paeth(a: int, b: int, c: int) -> int:
        p = a + b - c
        pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
        return a if pa <= pb and pa <= pc else b if pb <= pc else c

    for _ in range(height):
        mode = raw[cursor]
        scanline = bytearray(raw[cursor + 1:cursor + 1 + stride])
        cursor += stride + 1
        for index in range(stride):
            a = scanline[index - bpp] if index >= bpp else 0
            b = previous[index]
            c = previous[index - bpp] if index >= bpp else 0
            if mode == 1:
                scanline[index] = (scanline[index] + a) & 255
            elif mode == 2:
                scanline[index] = (scanline[index] + b) & 255
            elif mode == 3:
                scanline[index] = (scanline[index] + ((a + b) // 2)) & 255
            elif mode == 4:
                scanline[index] = (scanline[index] + paeth(a, b, c)) & 255
            elif mode != 0:
                raise AssertionError(f"unsupported PNG filter {mode}")
        rows.append(bytes(scanline))
        previous = scanline
    return width, height, bpp, rows


def changed_pixels(first_png: bytes, second_png: bytes) -> int:
    first = decode_png(first_png)
    second = decode_png(second_png)
    require(first[:3] == second[:3], f"screenshot dimensions/formats differ: {first[:3]} vs {second[:3]}")
    width, height, bpp, first_rows = first
    second_rows = second[3]
    changed = 0
    for y in range(height):
        a, b = first_rows[y], second_rows[y]
        changed += sum(a[x:x + bpp] != b[x:x + bpp] for x in range(0, width * bpp, bpp))
    return changed


def restricted_environment(source: dict[str, str] | None = None) -> dict[str, str]:
    source = os.environ if source is None else source
    keep = {"PATH", "LANG", "LC_ALL", "LC_CTYPE", "LC_MESSAGES", "TMPDIR", "USER", "LOGNAME"}
    env = {key: value for key, value in source.items()
           if key in keep or key.startswith("LC_")}
    env.setdefault("PATH", "/usr/bin:/bin")
    return env


def artifact_path(path: Path) -> str:
    resolved = path.resolve()
    try:
        return resolved.relative_to(ROOT).as_posix()
    except ValueError:
        return str(resolved)


def prepare_output_root(path: Path) -> Path:
    root = Path(os.path.abspath(path.expanduser()))
    require(root.resolve() == root, f"refusing redirected screen artifact path: {root}")
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = root.lstat()
    require(stat.S_ISDIR(info.st_mode) and info.st_uid == os.getuid(),
            f"screen output directory must be an owned real directory: {root}")
    return root


class Desktop:
    def __init__(self, out: Path, label: str, width: int, height: int, qt_scale: float,
                 private: Path | None = None, binary: Path | None = None):
        self.out = out
        self.label = label
        self.width = width
        self.height = height
        self.qt_scale = qt_scale
        self.binary = binary or BINARY
        self.private = private or (out / "private" / label)
        self.home = self.private / "home"
        self.xdg = self.private / "xdg"
        runtime_root = Path("/tmp")
        info = runtime_root.lstat()
        require(stat.S_ISDIR(info.st_mode) and not stat.S_ISLNK(info.st_mode)
                and bool(info.st_mode & stat.S_ISVTX),
                "short private DebugBridge path requires a real sticky /tmp directory")
        self.socket_runtime = Path(tempfile.mkdtemp(prefix="divisi-screen-", dir=runtime_root))
        self.debug_socket = self.socket_runtime / "debug.sock"
        self.display_path = self.private / "display"
        self.log_path = out / f"{label}.log"
        self.proc: subprocess.Popen[bytes] | None = None
        self.bridge: DebugBridgeClient | None = None
        self.log_file: Any = None

    def start(self) -> None:
        require(self.binary.is_file() and os.access(self.binary, os.X_OK),
                f"desktop binary is not ready: {self.binary}")
        for path in (self.private, self.home, self.xdg, self.xdg / "config",
                     self.xdg / "data", self.xdg / "cache", self.xdg / "state"):
            path.mkdir(mode=0o700, parents=True, exist_ok=True)
            path.chmod(0o700)
        env = restricted_environment()
        env.update({
            "HOME": str(self.home),
            "XDG_CONFIG_HOME": str(self.xdg / "config"),
            "XDG_DATA_HOME": str(self.xdg / "data"),
            "XDG_CACHE_HOME": str(self.xdg / "cache"),
            "XDG_STATE_HOME": str(self.xdg / "state"),
            "QT_QPA_PLATFORM": "xcb",
            "QSG_RHI_BACKEND": "opengl",
            "LIBGL_ALWAYS_SOFTWARE": "1",
            "QT_SCALE_FACTOR": str(self.qt_scale),
            "DIVISI_DEV_BRIDGE": "1",
        })
        env.pop("QT_QUICK_BACKEND", None)
        env.pop("WAYLAND_DISPLAY", None)
        launcher = 'printf "%s\\n%s\\n" "$DISPLAY" "$XAUTHORITY" > "$1"; "$2" -c "$3" || exit; shift 3; exec "$@"'
        command = [
            "xvfb-run", "-a", "-s", f"-screen 0 {self.width}x{self.height}x24",
            "sh", "-c", launcher, "divisi-screen", str(self.display_path),
            sys.executable, SCREEN_PROBE, str(self.binary), "--no-audio", "--demo",
            "--debug-socket", str(self.debug_socket),
        ]
        self.log_file = self.log_path.open("wb")
        self.proc = subprocess.Popen(command, cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
                                     stdout=self.log_file, stderr=subprocess.STDOUT,
                                     start_new_session=True)
        try:
            self.bridge = self._connect_bridge(timeout=45)
            self._wait_for_demo()
            actual_screen = self._screen_dimensions()
            require(actual_screen == (self.width, self.height),
                    f"Xvfb primary screen is {actual_screen}, expected {(self.width, self.height)}")
        except BaseException:
            self.stop()
            raise

    def _log(self) -> str:
        if self.log_file:
            self.log_file.flush()
        try:
            return self.log_path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            return ""

    def _connect_bridge(self, timeout: float) -> DebugBridgeClient:
        deadline = time.monotonic() + timeout
        last_error: BaseException | None = None
        while time.monotonic() < deadline:
            if self.proc and self.proc.poll() is not None:
                raise RuntimeError(f"desktop exited ({self.proc.returncode}); see {self.log_path}\n{self._log()[-4000:]}")
            try:
                return DebugBridgeClient(str(self.debug_socket), timeout=8)
            except (OSError, TimeoutError) as error:
                last_error = error
                time.sleep(0.1)
        raise TimeoutError(f"DebugBridge did not open: {last_error}; see {self.log_path}")

    def _wait_for_demo(self) -> None:
        deadline = time.monotonic() + 30
        last_error: BaseException | None = None
        while time.monotonic() < deadline:
            if self.proc and self.proc.poll() is not None:
                raise RuntimeError(f"desktop exited ({self.proc.returncode}); see {self.log_path}\n{self._log()[-4000:]}")
            try:
                stats = self.request("stats").get("controller", {})
                project = stats.get("project", {})
                track = self.bounds("track:demo.chord_bus")
                if project.get("loading") is False and track.get("visible") is True:
                    return
            except (RuntimeError, AssertionError, KeyError) as error:
                last_error = error
            time.sleep(0.1)
        raise TimeoutError(f"demo workspace did not become visible: {last_error}; see {self.log_path}\n{self._log()[-4000:]}")

    def _screen_dimensions(self) -> tuple[int, int] | None:
        match = re.search(r"^SCREEN (\d+)x(\d+)$", self._log(), re.MULTILINE)
        return (int(match.group(1)), int(match.group(2))) if match else None

    def settings_file_evidence(self) -> list[dict[str, Any]]:
        config_root = self.xdg / "config"
        result: list[dict[str, Any]] = []
        for path in sorted(config_root.rglob("*")):
            if not path.is_file():
                continue
            try:
                lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
            except OSError:
                continue
            relevant = [line.strip() for line in lines
                        if re.match(r"^\s*(?:textPercent|density)\s*=", line)]
            if relevant:
                result.append({"path": str(path.relative_to(config_root)), "keys": relevant})
        return result

    def stop(self, orderly: bool = False) -> bool:
        closed_cleanly = bool(self.proc and self.proc.poll() == 0)
        if self.bridge:
            try:
                self.bridge.close()
            except OSError:
                pass
            self.bridge = None
        if self.proc and self.proc.poll() is None and orderly:
            try:
                env = restricted_environment()
                display_info = self.display_path.read_text(encoding="utf-8").splitlines()
                env["DISPLAY"] = display_info[0]
                if len(display_info) > 1 and display_info[1]:
                    env["XAUTHORITY"] = display_info[1]
                env["DIVISI_SCREEN_PGID"] = str(self.proc.pid)
                env["DIVISI_SCREEN_EXPECTED_SIZE"] = f"{self.width}x{self.height}"
                result = subprocess.run([sys.executable, "-c", WM_DELETE_PROBE], cwd=ROOT,
                                        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True, timeout=5, check=False)
                if self.log_file and result.stdout:
                    self.log_file.write(result.stdout.encode("utf-8", "replace"))
                    self.log_file.flush()
                if result.returncode == 0:
                    self.proc.wait(timeout=8)
                    closed_cleanly = self.proc.returncode == 0
            except (OSError, subprocess.TimeoutExpired) as error:
                if self.log_file:
                    self.log_file.write(f"orderly close failed: {error}\\n".encode())
                    self.log_file.flush()
        if self.proc and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
                self.proc.wait(timeout=8)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                self.proc.wait(timeout=5)
        if self.debug_socket.exists():
            try:
                info = self.debug_socket.lstat()
                if info.st_uid == os.getuid() and self.debug_socket.is_socket():
                    self.debug_socket.unlink()
            except FileNotFoundError:
                pass
        if self.log_file:
            self.log_file.close()
            self.log_file = None
        if self.socket_runtime.exists() and not self.socket_runtime.is_symlink():
            info = self.socket_runtime.lstat()
            if info.st_uid == os.getuid() and stat.S_ISDIR(info.st_mode):
                shutil.rmtree(self.socket_runtime)
        return closed_cleanly
    def request(self, operation: str, **params: Any) -> dict[str, Any]:
        require(self.bridge is not None, "DebugBridge is not connected")
        return self.bridge.request(operation, **params)

    def wait_frame(self) -> None:
        self.request("waitFrame", timeoutMs=2500)

    def click(self, object_name: str) -> None:
        self.request("click", objectName=object_name)
        self.wait_frame()

    def open_display_menu(self) -> None:
        try:
            if self.bounds("display.compact").get("visible") is True:
                return
        except RuntimeError:
            pass
        self.click("display.settings")
        self.wait_visible("display.compact", True)

    def set_scale(self, percent: int) -> None:
        require(85 <= percent <= 140, f"display scale out of supported range: {percent}")
        self.open_display_menu()
        self.click("display.scale")
        focus = self.read("display.scale.input", ["activeFocus"]).get("activeFocus")
        require(focus is True, f"display.scale.input did not receive real mouse focus: {focus!r}")
        self.request("key", objectName="display.scale.input", key="A", modifiers=["ctrl"])
        self.request("key", objectName="display.scale.input", text=str(percent))
        self.request("key", objectName="display.scale.input", key="Enter")
        self.wait_frame()
        self.wait_for_value("textScale", percent / 100.0)

    def wait_for_value(self, prop: str, expected: float, timeout: float = 5) -> None:
        deadline = time.monotonic() + timeout
        last: float | None = None
        while time.monotonic() < deadline:
            try:
                last = self.display_state()[prop]
                if nearly_equal(last, expected):
                    return
            except (RuntimeError, KeyError, TypeError):
                pass
            time.sleep(0.05)
        raise AssertionError(f"{prop} settled to {last}, expected {expected}")

    def bounds(self, object_name: str) -> dict[str, Any]:
        return self.request("bounds", objectName=object_name)

    def read(self, object_name: str, properties: list[str]) -> dict[str, Any]:
        return self.request("read", objectName=object_name, properties=properties).get("values", {})

    def screenshot(self, path: Path) -> tuple[bytes, dict[str, Any]]:
        self.wait_frame()
        result = self.request("screenshot")
        require(result.get("encoding") == "png-base64", f"unexpected screenshot encoding: {result}")
        image = base64.b64decode(result["image"], validate=True)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(image)
        width, height, _, _ = decode_png(image)
        require(width == result.get("width") and height == result.get("height"),
                "DebugBridge screenshot dimensions do not match PNG data")
        return image, {"path": artifact_path(path), "width": width, "height": height,
                       "frame": result.get("frame")}


    def wait_visible(self, object_name: str, expected: bool, timeout: float = 4) -> None:
        deadline = time.monotonic() + timeout
        last: dict[str, Any] = {}
        while time.monotonic() < deadline:
            try:
                last = self.bounds(object_name)
                if last.get("visible") is expected:
                    return
            except RuntimeError:
                if not expected:
                    return
            time.sleep(0.05)
        raise AssertionError(f"{object_name} visible={last.get('visible')}, expected {expected}")

    def display_state(self) -> dict[str, float]:
        # Surface and Timeline expose both values on the live timeline wrapper.
        state = self.read("timeline.arrange", ["textScale", "densityScale"])
        return {key: float(state[key]) for key in ("textScale", "densityScale")}

    def arrange_state(self) -> dict[str, float]:
        values = self.read("timeline.arrange", [
            "rowHeight", "headerHeight", "visibleStartQuarterNotes", "pixelsPerQuarter",
        ])
        return {key: float(values[key]) for key in values}

    def piano_state(self) -> dict[str, float]:
        wrapper = self.read("timeline.piano", [
            "keyboardWidth", "visibleStartQuarterNotes", "pixelsPerQuarter", "scrollY",
            "textScale", "densityScale",
        ])
        canvas = self.read("pianoRollCanvas", ["keyboardWidth", "rulerHeight", "noteHeight"])
        return {**{key: float(value) for key, value in wrapper.items()},
                **{key: float(value) for key, value in canvas.items()}}

    def transport_state(self) -> dict[str, Any]:
        return self.request("stats").get("controller", {}).get("transport", {})

    def ensure_control_geometry(self) -> list[dict[str, Any]]:
        root = self.request("tree", maxDepth=1).get("tree", {}).get("bounds", {})
        x0, y0 = float(root.get("x", 0)), float(root.get("y", 0))
        x1, y1 = x0 + float(root.get("width", 0)), y0 + float(root.get("height", 0))
        require(x1 > x0 and y1 > y0, f"window has invalid content bounds: {root}")
        controls: list[dict[str, Any]] = []
        for name in CONTROLS:
            item = self.bounds(name)
            rect = item.get("bounds", {})
            require(item.get("visible") is True,
                    f"display control is not visible: {name}: {item}")
            if name not in ("display.minus", "display.plus"):
                require(item.get("enabled") is True,
                        f"display control is unexpectedly disabled: {name}: {item}")
            left, top = float(rect.get("x", 0)), float(rect.get("y", 0))
            right, bottom = left + float(rect.get("width", 0)), top + float(rect.get("height", 0))
            require(rect.get("width", 0) > 0 and rect.get("height", 0) > 0,
                    f"display control has empty geometry: {name}: {rect}")
            require(left >= x0 - 1 and top >= y0 - 1 and right <= x1 + 1 and bottom <= y1 + 1,
                    f"display control clips outside window: {name}: {rect} vs {root}")
            controls.append({"objectName": name, "bounds": rect})
        return controls


def check_chinese_controls(desktop: Desktop) -> dict[str, str]:
    labels: dict[str, str] = {}
    for name in ("display.compact", "display.normal", "display.comfortable"):
        value = desktop.read(name, ["label"]).get("label", "")
        require(isinstance(value, str) and any(ord(char) > 127 for char in value),
                f"{name} has no rendered Chinese label: {value!r}")
        labels[name] = value
    return labels


def require_stable_viewport(before: dict[str, Any], after: dict[str, Any], label: str) -> None:
    for key in ("visibleStartQuarterNotes", "pixelsPerQuarter"):
        require(nearly_equal(before[key], after[key]),
                f"{label} changed {key}: {before[key]} -> {after[key]}")


def capture_named(desktop: Desktop, out: Path, name: str,
                  captures: dict[str, Any]) -> bytes:
    image, metadata = desktop.screenshot(out / f"{name}.png")
    captures[name] = metadata
    return image


def run_primary_acceptance(out: Path, evidence: dict[str, Any], binary: Path) -> None:
    desktop = Desktop(out, "qhd-interaction", 2560, 1440, 1.0, binary=binary)
    restarted: Desktop | None = None
    screenshots: dict[str, Any] = {}
    try:
        desktop.start()
        desktop.open_display_menu()
        menu_controls = desktop.ensure_control_geometry()
        chinese = check_chinese_controls(desktop)
        initial_display = desktop.display_state()
        require(nearly_equal(initial_display["textScale"], 1.0),
                f"default text scale is not 100%: {initial_display}")
        require(nearly_equal(initial_display["densityScale"], 1.0),
                f"default density is not normal: {initial_display}")
        capture_named(desktop, out / "captures", "qhd-100-menu-zh", screenshots)

        # Use the actual workspace button to dismiss the popup and inspect the
        # rendered arrangement geometry rather than values from a model fixture.
        desktop.click("workspace.arrange")
        desktop.wait_visible("timeline.arrange", True)
        baseline_arrange = desktop.arrange_state()
        baseline_display = desktop.display_state()
        baseline_track = desktop.bounds("track:demo.chord_bus")
        require(baseline_track.get("visible") is True and baseline_track.get("height", 0) > 0,
                f"demo track row is not rendered: {baseline_track}")
        require(nearly_equal(baseline_track["height"], baseline_arrange["rowHeight"], 0.75),
                f"rendered track row does not match arrange rowHeight: {baseline_track}, {baseline_arrange}")
        baseline_transport = desktop.transport_state()
        baseline_position = desktop.read("transport.position", ["value", "display"])
        baseline_arrange_image = capture_named(desktop, out / "captures", "qhd-default-arrange", screenshots)

        # Exercise piano-roll ruler / keyboard as rendered UI as well.
        desktop.click("workspace.piano")
        desktop.wait_visible("timeline.piano", True)
        baseline_piano_workspace_arrange = desktop.arrange_state()
        baseline_piano_workspace_track = desktop.bounds("track:demo.chord_bus")
        baseline_piano = desktop.piano_state()
        require(baseline_piano["keyboardWidth"] > 0 and baseline_piano["rulerHeight"] > 0
                and baseline_piano["noteHeight"] > 0,
                f"piano keyboard/ruler has invalid default geometry: {baseline_piano}")
        baseline_piano_image = capture_named(desktop, out / "captures", "qhd-default-piano-zh", screenshots)

        # Density preset changes must affect real track/piano geometry without
        # affecting the text scale or horizontal time viewport.
        desktop.open_display_menu()
        desktop.click("display.compact")
        compact_display = desktop.display_state()
        compact_arrange = desktop.arrange_state()
        compact_track = desktop.bounds("track:demo.chord_bus")
        compact_piano = desktop.piano_state()
        require(compact_display["densityScale"] < baseline_display["densityScale"] - 0.05,
                f"compact preset did not reduce density: {compact_display}")
        require(nearly_equal(compact_display["textScale"], baseline_display["textScale"]),
                f"density preset changed text size: {baseline_display} -> {compact_display}")
        require(compact_arrange["rowHeight"] < baseline_piano_workspace_arrange["rowHeight"] - 1,
                f"compact preset did not measurably reduce track row spacing: {baseline_piano_workspace_arrange} -> {compact_arrange}")
        require(compact_track.get("height", 0) < baseline_piano_workspace_track["height"] - 1,
                f"rendered track row did not become compact: {baseline_piano_workspace_track} -> {compact_track}")
        require(compact_piano["noteHeight"] < baseline_piano["noteHeight"] - 0.25
                and compact_piano["rulerHeight"] < baseline_piano["rulerHeight"] - 0.25,
                f"compact density did not reduce piano note/ruler geometry: {baseline_piano} -> {compact_piano}")
        require_stable_viewport(baseline_arrange, compact_arrange, "compact density")
        require_stable_viewport(baseline_piano, compact_piano, "compact piano density")
        require(nearly_equal(baseline_transport.get("playheadQuarterNotes", 0),
                             desktop.transport_state().get("playheadQuarterNotes", 0)),
                "density change drifted the transport playhead")
        capture_named(desktop, out / "captures", "qhd-compact-piano", screenshots)

        desktop.open_display_menu()
        desktop.click("display.normal")
        normal_arrange = desktop.arrange_state()
        normal_piano = desktop.piano_state()
        normal_track = desktop.bounds("track:demo.chord_bus")
        require(nearly_equal(normal_arrange["rowHeight"], baseline_piano_workspace_arrange["rowHeight"], 0.75),
                f"normal preset did not restore default row spacing: {normal_arrange}")
        require(nearly_equal(normal_track["height"], baseline_piano_workspace_track["height"], 0.75),
                f"normal preset did not restore rendered track row: {normal_track}")
        require(nearly_equal(normal_piano["noteHeight"], baseline_piano["noteHeight"], 0.25)
                and nearly_equal(normal_piano["rulerHeight"], baseline_piano["rulerHeight"], 0.25),
                f"normal preset did not restore piano geometry: {normal_piano}")

        desktop.open_display_menu()
        desktop.click("display.comfortable")
        comfortable_display = desktop.display_state()
        comfortable_arrange = desktop.arrange_state()
        comfortable_track = desktop.bounds("track:demo.chord_bus")
        comfortable_piano = desktop.piano_state()
        require(comfortable_display["densityScale"] > baseline_display["densityScale"] + 0.05,
                f"comfortable preset did not increase density: {comfortable_display}")
        require(nearly_equal(comfortable_display["textScale"], baseline_display["textScale"]),
                f"comfortable preset changed text size: {baseline_display} -> {comfortable_display}")
        require(comfortable_arrange["rowHeight"] > baseline_piano_workspace_arrange["rowHeight"] + 1
                and comfortable_track.get("height", 0) > baseline_piano_workspace_track["height"] + 1,
                f"comfortable preset did not increase rendered row spacing: {baseline_piano_workspace_arrange} -> {comfortable_arrange}")
        require(comfortable_piano["noteHeight"] > baseline_piano["noteHeight"] + 0.25
                and comfortable_piano["rulerHeight"] > baseline_piano["rulerHeight"] + 0.25,
                f"comfortable preset did not increase piano note/ruler geometry: {baseline_piano} -> {comfortable_piano}")
        require_stable_viewport(baseline_arrange, comfortable_arrange, "comfortable density")
        require_stable_viewport(baseline_piano, comfortable_piano, "comfortable piano density")
        capture_named(desktop, out / "captures", "qhd-comfortable-piano", screenshots)

        # Return to the baseline density, then alter text only via both real
        # 5%-step buttons and the editable numeric control.
        desktop.open_display_menu()
        desktop.click("display.normal")
        desktop.open_display_menu()
        desktop.click("display.plus")
        plus_state = desktop.display_state()
        require(nearly_equal(plus_state["textScale"], baseline_display["textScale"] + 0.05),
                f"display.plus did not change text scale by 5%: {plus_state}")
        require(nearly_equal(plus_state["densityScale"], baseline_display["densityScale"]),
                f"display.plus changed density: {plus_state}")
        desktop.open_display_menu()
        desktop.click("display.minus")
        require(nearly_equal(desktop.display_state()["textScale"], baseline_display["textScale"]),
                "display.minus did not reverse the 5% text increment")

        desktop.open_display_menu()
        desktop.set_scale(140)
        large_display = desktop.display_state()
        large_arrange = desktop.arrange_state()
        large_track = desktop.bounds("track:demo.chord_bus")
        large_piano = desktop.piano_state()
        large_control_bounds = desktop.ensure_control_geometry()
        require(nearly_equal(large_display["textScale"], 1.4), f"scale field rejected 140%: {large_display}")
        require(nearly_equal(large_display["densityScale"], baseline_display["densityScale"]),
                f"text-only scale changed density: {baseline_display} -> {large_display}")
        require(large_arrange["rowHeight"] > baseline_piano_workspace_arrange["rowHeight"] + 1,
                f"large type did not expand rendered timeline label rows: {baseline_piano_workspace_arrange} -> {large_arrange}")
        require(large_track.get("visible") is True and large_track.get("height", 0) > 0,
                f"large-type track header is clipped or empty: {large_track}")
        require_stable_viewport(baseline_arrange, large_arrange, "large text")
        require_stable_viewport(baseline_piano, large_piano, "large text piano")
        require(large_piano["keyboardWidth"] > baseline_piano["keyboardWidth"] + 1,
                f"text-only scale did not expand the rendered piano keyboard: {baseline_piano} -> {large_piano}")
        desktop.click("workspace.arrange")
        large_arrange_image = capture_named(desktop, out / "captures", "qhd-large-type-arrange", screenshots)
        text_diff = changed_pixels(baseline_arrange_image, large_arrange_image)
        require(text_diff >= 80,
                f"large text produced no measurable rendered change ({text_diff} pixels differ)")

        # The large-type + compact combination is a key QHD legibility case.
        desktop.open_display_menu()
        desktop.click("display.compact")
        combo_display = desktop.display_state()
        combo_arrange = desktop.arrange_state()
        combo_track = desktop.bounds("track:demo.chord_bus")
        require(nearly_equal(combo_display["textScale"], 1.4)
                and combo_display["densityScale"] < baseline_display["densityScale"] - 0.05,
                f"large type + compact settings are not independent: {combo_display}")
        require(combo_track.get("height", 0) < baseline_track["height"] - 1
                and combo_arrange["rowHeight"] < baseline_arrange["rowHeight"] - 1,
                f"compact rows failed while large type was enabled: {combo_track}, {combo_arrange}")
        require_stable_viewport(baseline_arrange, combo_arrange, "large-type compact")
        combo_control_bounds = desktop.ensure_control_geometry()
        capture_named(desktop, out / "captures", "qhd-large-type-compact", screenshots)

        # Restore both settings via the real reset control and check rendered
        # values, geometry, and transport / timeline position.
        desktop.open_display_menu()
        desktop.click("display.reset")
        reset_display = desktop.display_state()
        reset_arrange = desktop.arrange_state()
        reset_track = desktop.bounds("track:demo.chord_bus")
        reset_piano = desktop.piano_state()
        require(nearly_equal(reset_display["textScale"], 1.0)
                and nearly_equal(reset_display["densityScale"], 1.0),
                f"display.reset did not restore 100% / normal: {reset_display}")
        require(nearly_equal(reset_arrange["rowHeight"], baseline_arrange["rowHeight"], 0.75)
                and nearly_equal(reset_track["height"], baseline_track["height"], 0.75),
                f"display.reset failed to restore arrangement geometry: {reset_arrange}, {reset_track}")
        require_stable_viewport(baseline_arrange, reset_arrange, "reset")
        require_stable_viewport(baseline_piano, reset_piano, "reset piano")
        require(nearly_equal(baseline_transport.get("playheadQuarterNotes", 0),
                             desktop.transport_state().get("playheadQuarterNotes", 0)),
                "display.reset drifted the transport playhead")
        reset_position = desktop.read("transport.position", ["value", "display"])
        require(reset_position == baseline_position,
                f"display controls changed transport.position: {baseline_position} -> {reset_position}")
        capture_named(desktop, out / "captures", "qhd-reset", screenshots)

        # Persist a non-default combination, restart the same real app against
        # the same private XDG config, and verify actual controls reload it.
        desktop.open_display_menu()
        desktop.set_scale(125)
        desktop.open_display_menu()
        desktop.click("display.compact")
        persisted = desktop.display_state()
        require(nearly_equal(persisted["textScale"], 1.25)
                and persisted["densityScale"] < 0.95,
                f"pre-restart persisted combination was not applied: {persisted}")
        desktop.click("workspace.arrange")
        desktop.wait_visible("display.compact", False)
        persisted_arrange = desktop.arrange_state()
        persisted_track = desktop.bounds("track:demo.chord_bus")
        settings_file_keys = desktop.settings_file_evidence()
        evidence["persistence_probe"] = {
            "xdg_config_home": str(desktop.xdg / "config"),
            "settings_file_keys_after_popup_sync": settings_file_keys,
        }
        orderly_close = desktop.stop(orderly=True)
        evidence["persistence_probe"]["wm_delete_clean_exit"] = orderly_close
        restarted = Desktop(out, "qhd-restart", 2560, 1440, 1.0,
                            private=desktop.private, binary=binary)
        restarted.start()
        restarted.open_display_menu()
        restored = restarted.display_state()
        restored_row = restarted.arrange_state()
        restored_track = restarted.bounds("track:demo.chord_bus")
        require(nearly_equal(restored["textScale"], 1.25)
                and nearly_equal(restored["densityScale"], persisted["densityScale"]),
                f"display settings did not persist across restart: {persisted} -> {restored}")
        require(nearly_equal(restored_row["rowHeight"], persisted_arrange["rowHeight"], 0.75),
                f"persisted density/text scale did not restore arrangement row geometry: {persisted_arrange} -> {restored_row}")
        require(nearly_equal(restored_track["height"], persisted_track["height"], 0.75),
                f"persisted density did not restore rendered track row: {persisted_track} -> {restored_track}")
        restart_controls = restarted.ensure_control_geometry()
        capture_named(restarted, out / "captures", "qhd-persisted-after-restart", screenshots)
        restarted.click("display.reset")
        require(nearly_equal(restarted.display_state()["textScale"], 1.0)
                and nearly_equal(restarted.display_state()["densityScale"], 1.0),
                "display.reset after restart did not restore defaults")
        evidence["primary_qhd"] = {
            "primary_screen": {"width": 2560, "height": 1440, "qt_scale_factor": 1.0},
            "default_display": baseline_display,
            "default_arrange_geometry": baseline_arrange,
            "default_track_row": baseline_track,
            "default_piano_geometry": baseline_piano,
            "default_piano_workspace_arrange_geometry": baseline_piano_workspace_arrange,
            "default_piano_workspace_track_row": baseline_piano_workspace_track,
            "compact": {"display": compact_display, "arrange": compact_arrange, "track": compact_track, "piano": compact_piano},
            "comfortable": {"display": comfortable_display, "arrange": comfortable_arrange, "track": comfortable_track, "piano": comfortable_piano},
            "large_type": {"display": large_display, "arrange": large_arrange, "track": large_track, "piano": large_piano, "changed_pixels_vs_default": text_diff},
            "large_type_control_bounds": large_control_bounds,
            "large_type_compact_control_bounds": combo_control_bounds,
            "large_type_compact": {"display": combo_display, "arrange": combo_arrange, "track": combo_track},
            "reset": {"display": reset_display, "arrange": reset_arrange, "track": reset_track, "piano": reset_piano},
            "persistence": {
                "before_restart": persisted, "after_restart": restored, "restart_row": restored_row,
                "settings_file_keys_after_popup_sync": settings_file_keys,
                "wm_delete_clean_exit": orderly_close,
            },
            "arrange_before_restart": persisted_arrange,
            "track_before_restart": persisted_track,
            "chinese_labels": chinese,
            "visible_control_bounds": menu_controls,
            "restart_control_bounds": restart_controls,
            "captures": screenshots,
        }
    finally:
        desktop.stop()
        if restarted:
            restarted.stop()


def run_capture_profile(out: Path, width: int, height: int, qt_scale: float,
                        ui_scale: int, evidence: dict[str, Any], binary: Path) -> None:
    label = f"screen-{width}x{height}-qt{int(qt_scale * 100)}"
    private = out / "private" / f"{width}-{int(qt_scale * 100)}"
    desktop = Desktop(out, label, width, height, qt_scale, private=private, binary=binary)
    try:
        desktop.start()
        desktop.open_display_menu()
        desktop.ensure_control_geometry()
        check_chinese_controls(desktop)
        desktop.set_scale(ui_scale)
        display = desktop.display_state()
        require(nearly_equal(display["textScale"], ui_scale / 100.0),
                f"{label} did not apply requested text scale: {display}")
        require(nearly_equal(display["densityScale"], 1.0),
                f"{label} capture unexpectedly changed density: {display}")
        menu_controls = desktop.ensure_control_geometry()
        shots: dict[str, Any] = {}
        capture_named(desktop, out / "captures", f"{label}-menu-zh", shots)
        desktop.click("workspace.piano")
        desktop.wait_visible("timeline.piano", True)
        piano = desktop.piano_state()
        require(piano["keyboardWidth"] > 0 and piano["rulerHeight"] > 0 and piano["noteHeight"] > 0,
                f"{label} piano keyboard/ruler clipped or empty: {piano}")
        capture_named(desktop, out / "captures", f"{label}-piano-zh", shots)
        evidence["captures"][label] = {
            "primary_screen": {"width": width, "height": height, "qt_scale_factor": qt_scale},
            "application_display": display,
            "piano_geometry": piano,
            "menu_control_bounds": menu_controls,
            "screenshots": shots,
        }
    finally:
        desktop.stop()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Test display density and text-size behavior on private Xvfb screens.")
    parser.add_argument("--binary", type=Path, default=BINARY, help="integrated desktop executable")
    parser.add_argument("--output-dir", type=Path, default=OUTPUT_ROOT, help="base directory for generated evidence")
    args = parser.parse_args(argv)
    try:
        binary = args.binary.expanduser().resolve(strict=True)
    except OSError as error:
        parser.error(f"desktop binary is unavailable: {args.binary}: {error}")
    require(binary.is_file() and os.access(binary, os.X_OK),
            f"desktop binary is not executable: {binary}")
    output_root = prepare_output_root(args.output_dir)
    require(shutil.which("xvfb-run") is not None, "required executable not found: xvfb-run")
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + f"-{os.getpid()}"
    out = output_root / stamp
    out.mkdir(mode=0o700, exist_ok=False)
    evidence: dict[str, Any] = {
        "test": "tests/screen/acceptance.py",
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "binary": str(binary),
        "isolation": {
            "display": "xvfb-run screen 0 queried via Xlib XDefaultScreen/XDisplayWidth/XDisplayHeight",
            "renderer": "QT_QPA_PLATFORM=xcb, QSG_RHI_BACKEND=opengl, LIBGL_ALWAYS_SOFTWARE=1",
            "qt_quick_backend": "unset",
            "audio": "--no-audio",
            "settings": "private HOME/XDG config, reused only for persistence restart",
        },
        "captures": {},
        "status": "running",
    }
    evidence_path = out / "evidence.json"
    try:
        run_primary_acceptance(out, evidence, binary)
        run_capture_profile(out, 1920, 1080, 1.0, 100, evidence, binary)
        run_capture_profile(out, 2560, 1440, 1.25, 125, evidence, binary)
        # Qt's 150% high-DPI profile is captured separately from the app's
        # supported 140% maximum text-size setting.
        run_capture_profile(out, 2560, 1440, 1.5, 140, evidence, binary)
        evidence["status"] = "passed"
    except BaseException as error:
        evidence["status"] = "failed"
        evidence["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        shutil.rmtree(out / "private", ignore_errors=True)
        evidence["finished_utc"] = datetime.now(timezone.utc).isoformat()
        evidence_path.write_text(json.dumps(evidence, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Screen acceptance {evidence['status']}: {evidence_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
