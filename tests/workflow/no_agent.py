#!/usr/bin/env python3
"""A01 GUI -> save/reopen -> offline export test without Gateway or SDK."""
from __future__ import annotations

import argparse
import array
import base64
import ctypes
import hashlib
import json
import math
import os
import re
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "tests/workflow") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests/workflow"))

from paths import BINARY as DESKTOP, CLI, OUTPUT_DIR  # noqa: E402

OUT_ROOT = OUTPUT_DIR / "OfflineDesk"
PIPEWIRE_RUNNER = ROOT / "tests/pipewire/run-private.sh"
SCREEN = "2560x1440x24"
RATE = 48_000
QUANTUM = 128
FILTER_ID = "demo.chord_bus.filter"
PARAMETER = "cutoff"
ADDRESS = f"{FILTER_ID}/{PARAMETER}"

from workflowctl import DebugBridgeClient  # noqa: E402


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def mkdir_private(path: Path) -> None:
    path = Path(os.path.abspath(path))
    require(path.resolve() == path, f"refusing redirected private output path: {path}")
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = path.lstat()
    require(stat.S_ISDIR(info.st_mode) and info.st_uid == os.getuid(),
            f"private output directory must be an owned real directory: {path}")
    path.chmod(0o700)


def write_json(path: Path, value: Any) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)


def command(args: list[str], *, env: dict[str, str] | None = None, timeout: int = 30,
            cwd: Path = ROOT) -> subprocess.CompletedProcess[str]:
    return subprocess.run(args, cwd=cwd, env=env, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=timeout, check=False)


def call(args: list[str], *, timeout: int = 30, env: dict[str, str] | None = None) -> str:
    result = command(args, env=env, timeout=timeout)
    if result.returncode != 0:
        raise RuntimeError(f"command failed ({result.returncode}): {args!r}\n{result.stdout[-5000:]}")
    return result.stdout


def minimal_env(source: dict[str, str] | None = None) -> dict[str, str]:
    source = source or os.environ
    keep = {"PATH", "LANG", "LC_ALL", "LC_CTYPE", "LC_MESSAGES", "TMPDIR", "USER", "LOGNAME"}
    result = {key: value for key, value in source.items()
              if key in keep or key.startswith("LC_")}
    result.setdefault("PATH", "/usr/bin:/bin")
    return result


def phase_env(phase: str, out: Path) -> dict[str, str]:
    env = minimal_env()
    private = out / "private"
    xdg = private / "xdg"
    env.update({
        "HOME": str(private / "home"),
        "DIVISI_WORKFLOW_BINARY": str(DESKTOP),
        "XDG_CONFIG_HOME": str(xdg / "config"),
        "XDG_DATA_HOME": str(xdg / "data"),
        "XDG_CACHE_HOME": str(xdg / "cache"),
        "XDG_STATE_HOME": str(xdg / "state"),
        "QT_QPA_PLATFORM": "xcb",
        "QT_SCALE_FACTOR": "1",
        "QSG_RHI_BACKEND": "opengl",
        "LIBGL_ALWAYS_SOFTWARE": "1",
        "DIVISI_DEV_BRIDGE": "1",
        "PIPEWIRE_LATENCY": "128/48000",
    })
    # run-private.sh gives each phase its own private runtime and D-Bus session.
    if "DBUS_SESSION_BUS_ADDRESS" in os.environ:
        env["DBUS_SESSION_BUS_ADDRESS"] = os.environ["DBUS_SESSION_BUS_ADDRESS"]
    if "XDG_RUNTIME_DIR" in os.environ:
        env["XDG_RUNTIME_DIR"] = os.environ["XDG_RUNTIME_DIR"]
    if "PIPEWIRE_RUNTIME_DIR" in os.environ:
        env["PIPEWIRE_RUNTIME_DIR"] = os.environ["PIPEWIRE_RUNTIME_DIR"]
    if "PIPEWIRE_REMOTE" in os.environ:
        env["PIPEWIRE_REMOTE"] = os.environ["PIPEWIRE_REMOTE"]
    if "DIVISI_PRIVATE_PIPEWIRE" in os.environ:
        env["DIVISI_PRIVATE_PIPEWIRE"] = os.environ["DIVISI_PRIVATE_PIPEWIRE"]
    if "DIVISI_PRIVATE_ROOT" in os.environ:
        env["DIVISI_PRIVATE_ROOT"] = os.environ["DIVISI_PRIVATE_ROOT"]
    env.pop("QT_QUICK_BACKEND", None)
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    return env


def qn(value: Any) -> float:
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, dict):
        den = float(value.get("denominator", 1) or 1)
        return float(value.get("numerator", 0)) / den
    return 0.0


def read_item(bridge: DebugBridgeClient, name: str, properties: list[str]) -> dict[str, Any]:
    return bridge.request("read", objectName=name, properties=properties).get("values", {})


def controller_stats(bridge: DebugBridgeClient) -> dict[str, Any]:
    return bridge.request("stats").get("controller", {})


def engine_stats(bridge: DebugBridgeClient) -> dict[str, Any]:
    return bridge.request("stats").get("engine", {})


def wait_until(predicate, timeout: float, label: str, proc: subprocess.Popen[bytes] | None = None):
    deadline = time.monotonic() + timeout
    last: Any = None
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            raise RuntimeError(f"desktop exited early ({proc.returncode}) while waiting for {label}")
        try:
            last = predicate()
            if last:
                return last
        except (OSError, RuntimeError, KeyError, TypeError, ValueError):
            pass
        time.sleep(0.12)
    raise TimeoutError(f"timeout waiting for {label}; last={last!r}")


def app_process_for(binary: Path, debug_socket: Path) -> list[dict[str, Any]]:
    found = []
    for path in Path("/proc").iterdir():
        if not path.name.isdigit():
            continue
        try:
            raw = (path / "cmdline").read_bytes()
            args = [part.decode("utf-8", errors="replace") for part in raw.split(b"\0") if part]
        except (OSError, PermissionError):
            continue
        if args and args[0] == str(binary) and str(debug_socket) in args:
            found.append({"pid": int(path.name), "argv": args})
    return found


def private_window_environment(pid: int) -> dict[str, str]:
    values: dict[str, str] = {}
    for entry in Path(f"/proc/{pid}/environ").read_bytes().split(b"\0"):
        key, separator, value = entry.partition(b"=")
        if separator and key in {b"DISPLAY", b"XAUTHORITY"}:
            values[key.decode()] = value.decode(errors="replace")
    require(values.get("DISPLAY", "").startswith(":"), "private Xvfb DISPLAY was not found in app environment")
    require(values.get("XAUTHORITY"), "private Xvfb XAUTHORITY was not found in app environment")
    return values


def request_native_window_close(pid: int) -> dict[str, Any]:
    # Find only the visible top-level window owned by this app in its private Xvfb.
    env = minimal_env()
    env.update(private_window_environment(pid))
    search = command(["xdotool", "search", "--onlyvisible", "--pid", str(pid)], env=env, timeout=10)
    windows = [item for item in search.stdout.splitlines() if item.strip().isdigit()]
    require(search.returncode == 0 and windows,
            f"no visible window on the launched app PID {pid} in its private Xvfb: {search.stdout!r}")
    window_id = int(windows[-1])
    owner = command(["xdotool", "getwindowpid", str(window_id)], env=env, timeout=10)
    require(owner.returncode == 0 and owner.stdout.strip() == str(pid),
            f"selected X11 window is not owned by launched app PID {pid}: {owner.stdout!r}")
    protocol = command(["xprop", "-id", str(window_id), "WM_PROTOCOLS"], env=env, timeout=10)
    require(protocol.returncode == 0 and "WM_DELETE_WINDOW" in protocol.stdout,
            f"app window does not advertise WM_DELETE_WINDOW: {protocol.stdout!r}")

    class ClientMessageData(ctypes.Union):
        _fields_ = [("b", ctypes.c_char * 20), ("s", ctypes.c_short * 10),
                    ("l", ctypes.c_long * 5)]

    class ClientMessage(ctypes.Structure):
        _fields_ = [("type", ctypes.c_int), ("serial", ctypes.c_ulong),
                    ("send_event", ctypes.c_int), ("display", ctypes.c_void_p),
                    ("window", ctypes.c_ulong), ("message_type", ctypes.c_ulong),
                    ("format", ctypes.c_int), ("data", ClientMessageData)]

    class XEvent(ctypes.Union):
        _fields_ = [("xclient", ClientMessage), ("pad", ctypes.c_long * 24)]

    xlib = ctypes.CDLL("libX11.so.6")
    xlib.XOpenDisplay.argtypes = [ctypes.c_char_p]
    xlib.XOpenDisplay.restype = ctypes.c_void_p
    xlib.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
    xlib.XInternAtom.restype = ctypes.c_ulong
    xlib.XSendEvent.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int,
                                ctypes.c_long, ctypes.POINTER(XEvent)]
    xlib.XSendEvent.restype = ctypes.c_int
    xlib.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
    xlib.XCloseDisplay.argtypes = [ctypes.c_void_p]
    previous_env = {key: os.environ.get(key) for key in ("DISPLAY", "XAUTHORITY")}
    os.environ.update({key: env[key] for key in previous_env})
    display = None
    try:
        display = xlib.XOpenDisplay(env["DISPLAY"].encode())
        require(bool(display), f"cannot open the app's private Xvfb display {env['DISPLAY']!r}")
        wm_protocols = xlib.XInternAtom(display, b"WM_PROTOCOLS", 0)
        delete_window = xlib.XInternAtom(display, b"WM_DELETE_WINDOW", 0)
        event = XEvent()
        event.xclient.type = 33  # ClientMessage
        event.xclient.serial = 0
        event.xclient.send_event = 1
        event.xclient.display = display
        event.xclient.window = window_id
        event.xclient.message_type = wm_protocols
        event.xclient.format = 32
        event.xclient.data.l[0] = delete_window
        event.xclient.data.l[1] = 0  # CurrentTime
        sent = xlib.XSendEvent(display, window_id, 0, 0, ctypes.byref(event))
        require(sent != 0, "XSendEvent failed to send WM_DELETE_WINDOW to the app window")
        xlib.XSync(display, 0)
    finally:
        if display:
            xlib.XCloseDisplay(display)
        for key, value in previous_env.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value
    return {"method": "Xlib ICCCM WM_DELETE_WINDOW ClientMessage", "pid": pid,
            "window_id": str(window_id), "private_display": env["DISPLAY"],
            "advertised_protocols": protocol.stdout.strip(), "event_sent": True}


def launch_phase(out: Path, phase: str, socket_runtime: Path) -> dict[str, Any]:
    private = out / "private"
    mkdir_private(private)
    for directory in [private / "home", private / "xdg", private / "xdg/config",
                      private / "xdg/data", private / "xdg/cache", private / "xdg/state"]:
        mkdir_private(directory)
    require(socket_runtime.is_dir() and not socket_runtime.is_symlink(),
            f"private DebugBridge runtime is not a real directory: {socket_runtime}")
    debug_socket = socket_runtime / "debug.sock"
    require(not debug_socket.exists() and not debug_socket.is_symlink(),
            f"stale DebugBridge socket at {debug_socket}")
    require(len(os.fsencode(debug_socket)) < 108,
            "private DebugBridge socket path exceeds Linux sockaddr_un limits")
    project_dir = out / "Divisi A01 desk project.divisi"
    if phase == "demo":
        app_args = [str(DESKTOP), "--demo", "--debug-socket", str(debug_socket)]
    else:
        require(project_dir.is_dir(), f"saved project directory is missing: {project_dir}")
        app_args = [str(DESKTOP), "--project", str(project_dir), "--debug-socket", str(debug_socket)]
    require("--socket" not in app_args, "Gateway --socket must not be enabled")
    require(not any(arg in {"--agent", "--mcp"} for arg in app_args), "Agent/SDK options must not be enabled")
    cmd = ["xvfb-run", "-a", "-s", f"-screen 0 {SCREEN}", *app_args]
    log_path = out / f"{phase}.desktop.log"
    env = phase_env(phase, out)
    log = log_path.open("wb")
    proc: subprocess.Popen[bytes] | None = None
    bridge: DebugBridgeClient | None = None
    phase_result: dict[str, Any] = {
        "phase": phase,
        "launch_argv": app_args,
        "qhd_screen": SCREEN,
        "debug_bridge_only": True,
        "gateway_socket_absent": True,
        "sdk_clients_started": 0,
        "steps": [],
    }
    try:
        # The only services here are the isolated null-sink graph and the UI process.
        graph_info = call(["pw-cli", "info", "0"], timeout=10)
        node_list = call(["pw-cli", "ls", "Node"], timeout=10)
        require("divisi-test-sink" in node_list, "private PipeWire null output is missing")
        rate_set = call(["pw-metadata", "-n", "settings", "0", "clock.force-rate", str(RATE), "Spa:Int"], timeout=10)
        quantum_set = call(["pw-metadata", "-n", "settings", "0", "clock.force-quantum", str(QUANTUM), "Spa:Int"], timeout=10)
        phase_result["pipewire_graph_before_launch"] = {
            "core_info": graph_info[-2000:],
            "nodes": node_list[-5000:],
            "force_rate_command": rate_set.strip(),
            "force_quantum_command": quantum_set.strip(),
            "private_null_sink_present": True,
        }
        proc = subprocess.Popen(cmd, cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
                                stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        def connect() -> DebugBridgeClient:
            if proc and proc.poll() is not None:
                raise RuntimeError(f"xvfb-run exited early ({proc.returncode})")
            return DebugBridgeClient(str(debug_socket), timeout=2)
        bridge = wait_until(connect, 45, "DebugBridge", proc)

        def ready_state():
            stats = controller_stats(bridge)
            state = stats.get("project", {})
            track = bridge.request("bounds", objectName="track:demo.chord_bus")
            play = bridge.request("bounds", objectName="transport.play")
            if (state.get("loading") is False and state.get("projectName") and
                    track.get("visible") and play.get("visible") and play.get("enabled")):
                return stats
            return False
        ready = wait_until(ready_state, 45, "loaded demo/project and active controls", proc)
        actual_app = wait_until(lambda: app_process_for(DESKTOP, debug_socket), 8,
                                "actual desktop process", proc)
        app_argv = actual_app[0]["argv"]
        require("--socket" not in app_argv, f"app process unexpectedly has --socket: {app_argv!r}")
        require(not any(arg in {"--agent", "--mcp"} for arg in app_argv),
                f"app process unexpectedly enabled Agent/SDK: {app_argv!r}")
        gateway_path = socket_runtime / "gateway.sock"
        require(not gateway_path.exists(), f"unexpected gateway socket: {gateway_path}")
        phase_result["launch_observed"] = {
            "app_pid": actual_app[0]["pid"],
            "argv": app_argv,
            "gateway_socket_path": str(gateway_path),
            "gateway_socket_exists": gateway_path.exists(),
            "bridge_socket_exists": debug_socket.exists(),
            "project": ready.get("project", {}),
            "display": {"backend": env["QT_QPA_PLATFORM"], "screen": SCREEN,
                        "scale_factor": env["QT_SCALE_FACTOR"], "software_gl": True},
        }
        phase_result["steps"].append({"step": "launch_qhd_qt_without_gateway_or_sdk",
                                     "expected": "QHD Qt project, DebugBridge only; no --socket/gateway/Agent/SDK",
                                     "observed": phase_result["launch_observed"], "status": "PASS"})

        def audio_ready():
            audio = engine_stats(bridge)
            pw = audio.get("pipewire", {})
            ready = (audio.get("audio_available") is True and audio.get("pipewire_connected") is True and
                     audio.get("graph_compiling") is False and pw.get("state") == "streaming" and
                     int(pw.get("sample_rate", 0)) == RATE and int(pw.get("quantum", 0)) == QUANTUM and
                     bool(audio.get("active_revision")))
            return audio if ready else False
        graph_health = wait_until(audio_ready, 40, "48k/128 streaming graph", proc)
        require(graph_health.get("graph_error", "") == "", f"audio graph error: {graph_health.get('graph_error')!r}")
        counter = graph_health.get("counters", {})
        require(int(counter.get("rendered_callbacks", 0)) > 0 and
                int(counter.get("rendered_frames", 0)) > 0 and
                int(counter.get("render_failures", 0)) == 0,
                f"PipeWire callback/render health failed: {counter!r}")
        phase_result["pipewire_before_play"] = graph_health
        phase_result["steps"].append({"step": "private_pipewire_48k128_healthy",
                                     "expected": {"state": "streaming", "sample_rate": RATE,
                                                  "quantum": QUANTUM, "render_failures": 0},
                                     "observed": {"pipewire": graph_health.get("pipewire"),
                                                  "connected": graph_health.get("pipewire_connected"),
                                                  "counters": counter,
                                                  "graph_error": graph_health.get("graph_error")},
                                     "status": "PASS"})

        before_transport = controller_stats(bridge).get("transport", {})
        if before_transport.get("playing"):
            bridge.request("click", objectName="transport.play")
            wait_until(lambda: controller_stats(bridge).get("transport", {}).get("playing") is False,
                       5, "initial transport pause", proc)
        bridge.request("click", objectName="transport.play")
        wait_until(lambda: controller_stats(bridge).get("transport", {}).get("playing") is True,
                   8, "real GUI Play click", proc)
        before_qn = float(controller_stats(bridge).get("transport", {}).get("playheadQuarterNotes", 0))
        peaks: list[float] = []
        samples: list[dict[str, Any]] = []
        deadline = time.monotonic() + 3.0
        after_qn = before_qn
        playing_engine: dict[str, Any] = {}
        while time.monotonic() < deadline:
            state = controller_stats(bridge)
            transport = state.get("transport", {})
            after_qn = float(transport.get("playheadQuarterNotes", 0))
            meters = state.get("meters", {})
            peak_left = float(meters.get("masterPeakLeft", 0) or 0)
            peak_right = float(meters.get("masterPeakRight", 0) or 0)
            peaks.extend([abs(peak_left), abs(peak_right)])
            if len(samples) < 12:
                samples.append({"playhead_quarter_notes": after_qn,
                                "master_peak_left": peak_left, "master_peak_right": peak_right})
            playing_engine = engine_stats(bridge)
            time.sleep(0.1)
        max_meter = max(peaks, default=0.0)
        require(after_qn > before_qn + 1e-6,
                f"Playhead did not advance after actual GUI Play click: {before_qn} -> {after_qn}")
        require(max_meter > 1e-8,
                f"no non-silent master output meter during GUI playback: peak={max_meter}")
        play_counters = playing_engine.get("counters", {})
        require(int(play_counters.get("rendered_frames", 0)) >= int(counter.get("rendered_frames", 0)),
                "PipeWire rendered frame counter regressed during Play")
        phase_result["playback"] = {
            "before_playhead_quarter_notes": before_qn,
            "after_playhead_quarter_notes": after_qn,
            "advanced": True,
            "master_peak_max": max_meter,
            "meter_samples": samples,
            "pipewire": playing_engine.get("pipewire"),
            "counters": play_counters,
        }
        phase_result["steps"].append({"step": "real_play_advancement_and_non_silence",
                                     "expected": "GUI click advances playhead and produces nonzero master output",
                                     "observed": phase_result["playback"], "status": "PASS"})

        screenshot = bridge.request("screenshot", timeoutMs=7000)
        image_data = screenshot.pop("image", "")
        require(screenshot.get("encoding") == "png-base64" and image_data,
                f"DebugBridge returned no screenshot: {screenshot!r}")
        screenshot_path = out / f"{phase}.png"
        screenshot_path.write_bytes(base64.b64decode(image_data, validate=True))
        phase_result["screenshot"] = {"path": str(screenshot_path), "width": screenshot.get("width"),
                                       "height": screenshot.get("height"), "bytes": screenshot_path.stat().st_size}
        require(int(screenshot.get("width", 0)) >= 2450 and int(screenshot.get("height", 0)) >= 1330,
                f"screenshot is not QHD-sized: {phase_result['screenshot']!r}")

        if phase == "demo":
            # Save As creates the isolated project directory through the actual GUI.
            bridge.request("click", objectName="transport.play")
            wait_until(lambda: controller_stats(bridge).get("transport", {}).get("playing") is False,
                       5, "pause before editing", proc)
            bridge.request("click", objectName="project.menu")
            bridge.request("click", objectName="project.saveAs")
            path_field = bridge.request("bounds", objectName="source.path")
            require(path_field.get("visible") and path_field.get("enabled"),
                    f"Save As path field unavailable: {path_field!r}")
            bridge.request("key", objectName="source.path", key="A", modifiers="control")
            bridge.request("key", objectName="source.path", key="Backspace")
            bridge.request("key", objectName="source.path", text=str(project_dir))
            typed_path = read_item(bridge, "source.path", ["text"]).get("text")
            require(typed_path == str(project_dir), f"GUI Save As path was not entered: {typed_path!r}")
            bridge.request("click", objectName="source.submit")
            def project_saved_as():
                project_state = controller_stats(bridge).get("project", {})
                return (project_dir.is_dir() and (project_dir / "project.json").is_file() and
                        project_state.get("loading") is False)
            wait_until(project_saved_as, 45, "GUI Save As project persisted", proc)
            phase_result["save_as"] = {
                "action": "real Qt click project.menu -> project.saveAs; typed path in source.path; clicked source.submit",
                "project_directory": str(project_dir),
                "project_json_exists": (project_dir / "project.json").is_file(),
                "revision_after_save_as": controller_stats(bridge).get("project", {}).get("revisionId"),
            }
            phase_result["steps"].append({"step": "gui_save_as_isolated_project",
                                         "expected": "project folder created only through GUI Save As",
                                         "observed": phase_result["save_as"], "status": "PASS"})

            # Parameter value is changed solely by an actual Qt mouse drag on the knob.
            bridge.request("click", objectName="track:demo.chord_bus")
            dial_name = f"dial:{ADDRESS}"
            dial = bridge.request("bounds", objectName=dial_name)
            require(dial.get("visible") and dial.get("enabled") and float(dial.get("height", 0)) > 60,
                    f"cutoff dial is not visibly editable: {dial!r}")
            value_name = f"dialValue:{ADDRESS}"
            value_before_fields = read_item(bridge, value_name, ["value", "display"])
            before_value = float(value_before_fields.get("value"))
            before_revision = str(controller_stats(bridge).get("project", {}).get("revisionId", ""))
            dial_height = float(dial["height"])
            y_from = dial_height * 0.55
            y_to = y_from - 24.0
            drag_result = bridge.request("drag", **{
                "from": {"objectName": dial_name, "x": float(dial.get("width", 0)) / 2, "y": y_from},
                "to": {"objectName": dial_name, "x": float(dial.get("width", 0)) / 2, "y": y_to},
                "steps": 16,
            })
            def edited_value():
                fields = read_item(bridge, value_name, ["value", "display"])
                numeric = float(fields.get("value"))
                return fields if not math.isclose(numeric, before_value, rel_tol=0, abs_tol=1e-9) else False
            after_fields = wait_until(edited_value, 12, "GUI cutoff value changed after mouse drag", proc)
            after_value = float(after_fields["value"])
            require(math.isfinite(after_value) and after_value != before_value,
                    f"GUI cutoff drag did not change numerical readout: {before_value} -> {after_value}")
            require(after_value > before_value, f"upward cutoff drag should increase value: {before_value} -> {after_value}")
            def edit_committed():
                state = controller_stats(bridge)
                project_state = state.get("project", {})
                active = engine_stats(bridge)
                revision = str(project_state.get("revisionId", ""))
                if (revision and revision != before_revision and
                        active.get("active_revision") == revision and
                        active.get("graph_compiling") is False):
                    return {"project": project_state, "engine": active}
                return False
            committed_state = wait_until(edit_committed, 30, "cutoff edit committed and live graph adopted", proc)
            committed_revision = str(committed_state["project"].get("revisionId", ""))
            require(committed_revision != before_revision,
                    f"GUI parameter edit did not advance the saved revision: {before_revision!r}")
            phase_result["parameter_edit"] = {
                "target": ADDRESS,
                "input": "DebugBridge QtTest mouse drag; from/to coordinates on visible QML knob",
                "drag": drag_result,
                "before": {"value": before_value, "display": value_before_fields.get("display")},
                "after": {"value": after_value, "display": after_fields.get("display")},
                "readout_changed": True,
                "revision_before_edit": before_revision,
                "revision_after_edit": committed_revision,
                "active_graph_revision": committed_state["engine"].get("active_revision"),
                "graph_compiling": committed_state["engine"].get("graph_compiling"),
            }
            phase_result["steps"].append({"step": "real_qt_mouse_parameter_edit",
                                         "expected": "upward cutoff drag changes the readout and commits a new active revision",
                                         "observed": phase_result["parameter_edit"], "status": "PASS"})

            bridge.request("click", objectName="project.menu")
            save_control = bridge.request("bounds", objectName="project.save")
            require(save_control.get("visible") and save_control.get("enabled"),
                    f"GUI Save menu action unavailable: {save_control!r}")
            bridge.request("click", objectName="project.save")
            stable_save_samples = 0
            def save_complete():
                nonlocal stable_save_samples
                state = controller_stats(bridge).get("project", {})
                if (state.get("loading") is False and state.get("dirty") is False and
                        state.get("revisionId") == committed_revision):
                    stable_save_samples += 1
                    return state if stable_save_samples >= 5 else False
                stable_save_samples = 0
                return False
            wait_until(save_complete, 45, "GUI Save completed after edit commit", proc)
            saved_project = controller_stats(bridge).get("project", {})
            saved_revision = str(saved_project.get("revisionId", ""))
            require(saved_revision == committed_revision,
                    f"GUI Save returned a different revision: {saved_revision!r} != {committed_revision!r}")
            require(saved_project.get("dirty") is False, f"GUI Save left the project dirty: {saved_project!r}")
            require((project_dir / "project.json").is_file() and (project_dir / "history.sqlite").is_file(),
                    "GUI Save did not leave a complete .divisi project")
            phase_result["saved"] = {
                "action": "real Qt click project.menu -> project.save",
                "project_directory": str(project_dir),
                "revision": saved_revision,
                "project_name": saved_project.get("projectName"),
                "dirty_after_save": saved_project.get("dirty"),
                "edited_cutoff": after_value,
            }
            phase_result["steps"].append({"step": "gui_save_edited_revision",
                                         "expected": "GUI Save persists the edited revision and clears dirty state",
                                         "observed": phase_result["saved"], "status": "PASS"})
            edited_shot = bridge.request("screenshot", timeoutMs=7000)
            edited_image = edited_shot.pop("image", "")
            require(edited_image, "saved edit screenshot was empty")
            edited_png = out / "demo-edited.png"
            edited_png.write_bytes(base64.b64decode(edited_image, validate=True))
            phase_result["screenshot_after_edit"] = {
                "path": str(edited_png), "width": edited_shot.get("width"),
                "height": edited_shot.get("height"), "bytes": edited_png.stat().st_size,
            }
        else:
            opened_project = controller_stats(bridge).get("project", {})
            require(str(opened_project.get("revisionId", "")) == str(phase_result.get("expected_revision", ""))
                    if phase_result.get("expected_revision") else True,
                    "reopen revision check must be performed by outer coordinator")
            knob = bridge.request("bounds", objectName=f"dial:{ADDRESS}")
            if not knob.get("visible"):
                bridge.request("click", objectName="track:demo.chord_bus")
            value = read_item(bridge, f"dialValue:{ADDRESS}", ["value", "display"])
            phase_result["reopened_parameter"] = {"value": value.get("value"), "display": value.get("display")}
            phase_result["reopened_project"] = opened_project
            phase_result["steps"].append({"step": "reopen_saved_project_without_agent",
                                         "expected": "--project opens the saved project, same revision and edited cutoff",
                                         "observed": {"project": opened_project,
                                                      "edited_cutoff_readout": phase_result["reopened_parameter"]},
                                         "status": "PASS"})

        # On the second launch, verify playback as well; it is the persisted project that plays.
        if phase == "reopen":
            live_state = controller_stats(bridge)
            if live_state.get("transport", {}).get("playing"):
                bridge.request("click", objectName="transport.play")
                wait_until(lambda: controller_stats(bridge).get("transport", {}).get("playing") is False,
                           5, "pause reopened transport", proc)
            bridge.request("click", objectName="transport.play")
            wait_until(lambda: controller_stats(bridge).get("transport", {}).get("playing") is True,
                       8, "real GUI Play on reopened project", proc)
            start = float(controller_stats(bridge).get("transport", {}).get("playheadQuarterNotes", 0))
            max_peak = 0.0
            end = start
            live_engine: dict[str, Any] = {}
            until = time.monotonic() + 2.5
            while time.monotonic() < until:
                stats = controller_stats(bridge)
                end = float(stats.get("transport", {}).get("playheadQuarterNotes", 0))
                meters = stats.get("meters", {})
                max_peak = max(max_peak, abs(float(meters.get("masterPeakLeft", 0) or 0)),
                               abs(float(meters.get("masterPeakRight", 0) or 0)))
                live_engine = engine_stats(bridge)
                time.sleep(0.1)
            require(end > start + 1e-6 and max_peak > 1e-8,
                    f"reopened project did not play non-silently: qn {start}->{end}, peak={max_peak}")
            phase_result["reopened_playback"] = {"playhead_before": start, "playhead_after": end,
                                                   "advanced": True, "master_peak_max": max_peak,
                                                   "pipewire": live_engine.get("pipewire"),
                                                   "counters": live_engine.get("counters")}
            phase_result["steps"].append({"step": "reopened_project_plays",
                                         "expected": "saved project advances and produces nonzero output after full reopen",
                                         "observed": phase_result["reopened_playback"], "status": "PASS"})
            shot = bridge.request("screenshot", timeoutMs=7000)
            data = shot.pop("image", "")
            require(data, "reopened project screenshot was empty")
            reopened_shot = out / "reopened.png"
            reopened_shot.write_bytes(base64.b64decode(data, validate=True))
            phase_result["screenshot"] = {"path": str(reopened_shot), "width": shot.get("width"),
                                           "height": shot.get("height"), "bytes": reopened_shot.stat().st_size}
            require(int(shot.get("width", 0)) >= 2450 and int(shot.get("height", 0)) >= 1330,
                    f"reopen screenshot is not QHD-sized: {phase_result['screenshot']!r}")

        # Pause, then request the native window close on the app's private Xvfb display.
        state = controller_stats(bridge)
        if state.get("transport", {}).get("playing"):
            bridge.request("click", objectName="transport.play")
            wait_until(lambda: controller_stats(bridge).get("transport", {}).get("playing") is False,
                       5, "pause before shutdown", proc)
        close_request = request_native_window_close(int(actual_app[0]["pid"]))
        phase_result["shutdown_request"] = close_request
        try:
            exit_code = proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            phase_result["graceful_close_timeout"] = True
            raise TimeoutError("native window close did not shut down the desktop cleanly within 15s")
        require(exit_code == 0, f"desktop exited with nonzero status {exit_code}")
        phase_result["shutdown"] = {**close_request, "process_exit_code": exit_code,
                                     "debug_socket_removed": not debug_socket.exists()}
        phase_result["steps"].append({"step": "graceful_gui_shutdown",
                                     "expected": "native window close invokes clean Qt shutdown and releases DebugBridge",
                                     "observed": phase_result["shutdown"], "status": "PASS"})
        return phase_result
    finally:
        if bridge is not None:
            try:
                bridge.close()
            except OSError:
                pass
        if proc is not None and proc.poll() is None:
            try:
                proc.send_signal(signal.SIGTERM)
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
        if sys.exc_info()[0] is not None:
            try:
                write_json(out / f"{phase}.partial.json", phase_result)
            except OSError:
                pass
        log.close()


def extract_project_revision(snapshot: dict[str, Any]) -> str | None:
    for key in ("revision_id", "revisionId", "revision"):
        value = snapshot.get(key)
        if isinstance(value, str) and value:
            return value
    return None


def lookup_cutoff(snapshot: dict[str, Any]) -> float:
    devices = snapshot.get("devices", [])
    for device in devices:
        if device.get("id") == FILTER_ID:
            params = device.get("parameters", {})
            if PARAMETER in params:
                return float(params[PARAMETER])
    raise AssertionError(f"CLI project snapshot has no {ADDRESS} parameter")


def find_rate(project: dict[str, Any]) -> int:
    rate = project.get("sample_rate", project.get("sampleRate", RATE))
    return int(rate)


def tempo_segments(project: dict[str, Any]) -> list[tuple[float, float]]:
    raw = project.get("tempo_map", project.get("tempoMap", []))
    segments = []
    for point in raw:
        at = qn(point.get("at", 0))
        bpm = float(point.get("bpm", 120))
        if bpm > 0 and math.isfinite(bpm):
            segments.append((at, bpm))
    if not segments:
        segments = [(0.0, 120.0)]
    segments.sort(key=lambda item: item[0])
    if segments[0][0] > 0:
        segments.insert(0, (0.0, segments[0][1]))
    return segments


def qn_to_frames(qn_value: float, sample_rate: int, segments: list[tuple[float, float]]) -> float:
    if qn_value <= 0:
        return 0.0
    frames = 0.0
    cursor = 0.0
    bpm = segments[0][1]
    for at, next_bpm in segments:
        if at <= cursor:
            bpm = next_bpm
            continue
        if at >= qn_value:
            break
        frames += (at - cursor) * 60.0 * sample_rate / bpm
        cursor = at
        bpm = next_bpm
    frames += (qn_value - cursor) * 60.0 * sample_rate / bpm
    return frames


def selected_bar_range(project: dict[str, Any]) -> tuple[int, int, dict[str, Any]]:
    # This seeded demo is 4/4; 17–24 inclusive is the half-open QN interval [64, 96).
    meters = project.get("time_signature_map", project.get("timeSignatureMap", []))
    require(not meters or all((int(m.get("numerator", 4)), int(m.get("denominator", 4))) == (4, 4)
                              for m in meters),
            f"A01 bar selection expects the seeded demo's 4/4 meter, got {meters!r}")
    start_qn, end_qn = 16 * 4, 24 * 4
    rate = find_rate(project)
    segments = tempo_segments(project)
    start_float = qn_to_frames(start_qn, rate, segments)
    end_float = qn_to_frames(end_qn, rate, segments)
    start_frame = math.ceil(start_float - 1e-9)
    end_frame = math.ceil(end_float - 1e-9)
    require(end_frame > start_frame, "bar 17–24 resolves to an empty frame range")
    return start_frame, end_frame, {"bars_inclusive": [17, 24], "quarter_note_interval": [start_qn, end_qn],
                                    "sample_rate": rate, "start_unrounded_frames": start_float,
                                    "end_unrounded_frames": end_float,
                                    "start_frame": start_frame, "end_frame_exclusive": end_frame,
                                    "frame_count": end_frame - start_frame}


def parse_wav(path: Path) -> dict[str, Any]:
    data = path.read_bytes()
    require(len(data) >= 44 and data[:4] == b"RIFF" and data[8:12] == b"WAVE",
            f"export artifact is not a RIFF/WAVE file: {path}")
    fmt: bytes | None = None
    pcm: bytes | None = None
    offset = 12
    while offset + 8 <= len(data):
        chunk_id = data[offset:offset + 4]
        length = struct.unpack_from("<I", data, offset + 4)[0]
        begin = offset + 8
        end = begin + length
        require(end <= len(data), f"invalid WAV chunk length in {path}")
        if chunk_id == b"fmt ":
            fmt = data[begin:end]
        elif chunk_id == b"data":
            pcm = data[begin:end]
        offset = end + (length & 1)
    require(fmt is not None and pcm is not None and len(fmt) >= 16,
            f"WAV format/data chunk missing: {path}")
    format_tag, channels, sample_rate, byte_rate, block_align, bits = struct.unpack_from("<HHIIHH", fmt)
    if format_tag == 0xFFFE and len(fmt) >= 40:
        subformat = struct.unpack_from("<I", fmt, 24)[0]
        format_tag = subformat
    bytes_per_sample = bits // 8
    frames = len(pcm) // block_align if block_align else 0
    require(channels == 2 and bits == 32 and format_tag == 3 and block_align == 8,
            f"expected stereo float32 WAV, got tag={format_tag}, channels={channels}, bits={bits}")
    peak = 0.0
    squares = 0.0
    nonzero = 0
    finite = True
    count = 0
    for (sample,) in struct.iter_unpack("<f", pcm):
        count += 1
        finite &= math.isfinite(sample)
        absolute = abs(sample)
        peak = max(peak, absolute)
        squares += sample * sample
        nonzero += sample != 0.0
    require(finite, "export PCM contains non-finite float samples")
    rms = math.sqrt(squares / count) if count else 0.0
    return {"format_tag": format_tag, "encoding": "IEEE_FLOAT", "channels": channels,
            "sample_rate": sample_rate, "bits_per_sample": bits, "frame_count": frames,
            "pcm_bytes": len(pcm), "peak": peak, "rms": rms,
            "nonzero_samples": nonzero, "sha256": hashlib.sha256(data).hexdigest()}


def offline_cli_environment(out: Path) -> tuple[dict[str, str], dict[str, bool]]:
    private = out / "private"
    cli_env = minimal_env()
    xdg = private / "xdg"
    cli_env.update({"HOME": str(private / "home"),
                    "XDG_CONFIG_HOME": str(xdg / "config"),
                    "XDG_DATA_HOME": str(xdg / "data"),
                    "XDG_CACHE_HOME": str(xdg / "cache"),
                    "XDG_STATE_HOME": str(xdg / "state")})
    for key in list(cli_env):
        if (key in {"DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "PIPEWIRE_REMOTE",
                    "PIPEWIRE_RUNTIME_DIR", "PIPEWIRE_LATENCY", "DIVISI_PRIVATE_PIPEWIRE",
                    "DIVISI_PRIVATE_ROOT", "DIVISI_PRIVATE_BUS", "DBUS_SESSION_BUS_ADDRESS"} or
                key.startswith("PIPEWIRE") or key.startswith("WIREPLUMBER")):
            cli_env.pop(key, None)
    labels = {"DISPLAY": "DISPLAY" not in cli_env,
              "WAYLAND_DISPLAY": "WAYLAND_DISPLAY" not in cli_env,
              "XDG_RUNTIME_DIR": "XDG_RUNTIME_DIR" not in cli_env,
              "PIPEWIRE_runtime": not any(k.startswith("PIPEWIRE") or k.startswith("WIREPLUMBER")
                                           for k in cli_env),
              "private_home_xdg": True}
    require(all(labels[key] for key in ("DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "PIPEWIRE_runtime")),
            f"offline CLI inherited a display or PipeWire runtime: {labels!r}")
    return cli_env, labels


def offline_project_snapshot(out: Path, *, filename: str) -> tuple[dict[str, Any], dict[str, Any]]:
    cli_env, labels = offline_cli_environment(out)
    project_dir = out / "Divisi A01 desk project.divisi"
    result = command([str(CLI), "snapshot", "--project", str(project_dir)], env=cli_env, timeout=60)
    require(result.returncode == 0,
            f"headless CLI snapshot failed ({result.returncode}): {result.stdout[-5000:]}")
    snapshot = json.loads(result.stdout)
    path = out / filename
    write_json(path, snapshot)
    return snapshot, {"path": str(path), "revision": extract_project_revision(snapshot),
                      "cutoff": lookup_cutoff(snapshot), "offline_env": labels}


def offline_cli(out: Path, expected_revision: str, expected_cutoff: float) -> dict[str, Any]:
    cli_env, isolated_env = offline_cli_environment(out)
    snapshot, snapshot_meta = offline_project_snapshot(out, filename="cli-snapshot.json")
    snap_path = Path(snapshot_meta["path"])
    cli_revision = snapshot_meta["revision"]
    cutoff = float(snapshot_meta["cutoff"])
    project_dir = out / "Divisi A01 desk project.divisi"
    cutoff = lookup_cutoff(snapshot)
    require(math.isclose(cutoff, expected_cutoff, rel_tol=0, abs_tol=1e-6),
            f"CLI saved project cutoff differs from GUI edit: {cutoff} != {expected_cutoff}")
    if cli_revision is not None:
        require(cli_revision == expected_revision,
                f"CLI snapshot revision differs from UI revision: {cli_revision} != {expected_revision}")
    start, end, bar_range = selected_bar_range(snapshot)
    export_dir = out / "export-bars-17-24"
    require(not export_dir.exists(), f"export destination already exists: {export_dir}")
    export_result = command([str(CLI), "export", "--project", str(project_dir), "--out", str(export_dir),
                             "--start-frame", str(start), "--frames", str(end - start)],
                            env=cli_env, timeout=180)
    require(export_result.returncode == 0,
            f"headless offline export failed ({export_result.returncode}): {export_result.stdout[-5000:]}")
    manifest_path = export_dir / "manifest.json"
    require(manifest_path.is_file(), f"CLI export manifest missing: {manifest_path}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    require(str(manifest.get("revision_id", "")) == expected_revision,
            f"export revision does not match saved/reopened UI revision: {manifest.get('revision_id')!r} != {expected_revision!r}")
    require(int(manifest.get("start_frame", -1)) == start and int(manifest.get("end_frame", -1)) == end,
            f"export manifest frame range does not match bars 17–24: {manifest!r}")
    require(int(manifest.get("sample_rate", 0)) == find_rate(snapshot),
            f"export sample rate differs from saved project: {manifest.get('sample_rate')}")
    artifacts = manifest.get("artifacts", [])
    mix = next((item for item in artifacts if item.get("kind") == "stereo_mix"), None)
    require(mix is not None, f"default CLI export omitted stereo_mix artifact: {artifacts!r}")
    wav_path = export_dir / str(mix.get("file_name", ""))
    wav = parse_wav(wav_path)
    expected_frames = end - start
    require(wav["frame_count"] == expected_frames,
            f"export PCM frame count mismatch: {wav['frame_count']} != {expected_frames}")
    require(wav["sample_rate"] == find_rate(snapshot) and wav["channels"] == 2,
            f"export PCM format does not match project: {wav!r}")
    require(wav["nonzero_samples"] > 0 and wav["peak"] > 1e-8 and wav["rms"] > 1e-9,
            f"bars 17–24 export is silent: {wav!r}")
    return {"steps": [
                {"step": "headless_cli_snapshot_after_desktop_exit",
                 "expected": "saved edit remains inspectable without GUI/audio services",
                 "observed": {"snapshot_path": str(snap_path), "revision": cli_revision,
                              "cutoff": cutoff, "offline_env": isolated_env}, "status": "PASS"},
                {"step": "headless_cli_export_actual_edited_bars_17_24",
                 "expected": {"revision": expected_revision, "bars_inclusive": [17, 24],
                              "frames": expected_frames, "sample_rate": find_rate(snapshot),
                              "non_silent": True},
                 "observed": {"cli_output": export_result.stdout.strip(), "manifest": str(manifest_path),
                              "revision": manifest.get("revision_id"), "bar_range": bar_range,
                              "frame_count": wav["frame_count"], "wav": wav}, "status": "PASS"},
            ],
            "offline_environment": isolated_env,
            "snapshot": {"path": str(snap_path), "revision": cli_revision, "cutoff": cutoff},
            "export": {"manifest_path": str(manifest_path), "manifest_revision": manifest.get("revision_id"),
                       "frame_range": bar_range, "wav_path": str(wav_path), "pcm": wav}}


def run_private_phase(out: Path, phase: str, socket_runtime: Path,
                      expected_revision: str | None = None,
                      expected_cutoff: float | None = None) -> dict[str, Any]:
    if phase == "reopen":
        expected_path = out / "saved-expected.json"
        if expected_revision is not None and expected_cutoff is not None:
            write_json(expected_path, {"revision": expected_revision, "cutoff": expected_cutoff})
        require(expected_path.is_file(), "saved revision/cutoff handoff is missing")
    phase_result = launch_phase(out, phase, socket_runtime)
    if phase == "reopen":
        expected = json.loads((out / "saved-expected.json").read_text(encoding="utf-8"))
        observed_revision = str(phase_result.get("reopened_project", {}).get("revisionId", ""))
        require(observed_revision == expected["revision"],
                f"reopened revision changed: {observed_revision!r} != {expected['revision']!r}")
        observed_cutoff = float(phase_result.get("reopened_parameter", {}).get("value"))
        require(math.isclose(observed_cutoff, float(expected["cutoff"]), rel_tol=0, abs_tol=1e-6),
                f"reopened cutoff changed: {observed_cutoff} != {expected['cutoff']}")
        phase_result["revision_persisted"] = True
        phase_result["expected_revision"] = expected["revision"]
        phase_result["expected_cutoff"] = expected["cutoff"]
        phase_result["steps"].append({"step": "revision_and_cutoff_persist_across_full_reopen",
                                     "expected": {"revision": expected["revision"], "cutoff": expected["cutoff"]},
                                     "observed": {"revision": observed_revision, "cutoff": observed_cutoff},
                                     "status": "PASS"})
    result_path = out / f"{phase}.result.json"
    write_json(result_path, phase_result)
    return phase_result


def pipewire_child(out: Path, phase: str, socket_runtime: Path) -> int:
    try:
        result = run_private_phase(out, phase, socket_runtime=socket_runtime)
        write_json(out / f"{phase}.result.json", result)
        return 0
    except BaseException as error:
        failure = {"phase": phase, "status": "FAIL"}
        partial_path = out / f"{phase}.partial.json"
        if partial_path.is_file():
            try:
                failure.update(json.loads(partial_path.read_text(encoding="utf-8")))
            except (OSError, json.JSONDecodeError):
                pass
        failure.update({"status": "FAIL", "error": f"{type(error).__name__}: {error}"})
        try:
            write_json(out / f"{phase}.result.json", failure)
        except OSError:
            pass
        print(f"no_agent.py {phase}: {failure['error']}", file=sys.stderr)
        return 1


def run_pipewire_phase_child(out: Path, phase: str, env: dict[str, str],
                             timeout: int) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory(prefix="divisi-noagent-", dir="/tmp") as socket_runtime:
        helper = [str(PIPEWIRE_RUNNER), sys.executable, "-B", str(Path(__file__).resolve()),
                  "--pipewire-phase", phase, "--out", str(out),
                  "--socket-runtime", socket_runtime]
        return command(helper, env=env, timeout=timeout)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pipewire-phase", choices=("demo", "reopen"), help=argparse.SUPPRESS)
    parser.add_argument("--out", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--socket-runtime", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.pipewire_phase:
        if args.out is None or args.socket_runtime is None:
            parser.error("--out and --socket-runtime are required for private phase")
        return pipewire_child(args.out, args.pipewire_phase, args.socket_runtime)

    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + f"-{os.getpid()}"
    out = OUT_ROOT / stamp
    mkdir_private(OUT_ROOT)
    require(not out.exists() and not out.is_symlink(), f"refusing existing no-Agent run directory: {out}")
    mkdir_private(out)
    private = out / "private"
    mkdir_private(private)
    for directory in [private / "home", private / "xdg", private / "xdg/config",
                      private / "xdg/data", private / "xdg/cache", private / "xdg/state"]:
        mkdir_private(directory)
    evidence_path = out / "evidence.json"
    version_env = minimal_env()
    version_env["QT_QPA_PLATFORM"] = "offscreen"
    try:
        desktop_binary = DESKTOP.resolve(strict=True)
        cli_binary = CLI.resolve(strict=True)
    except OSError as error:
        raise RuntimeError(f"configured desktop/CLI binary is unavailable: {error}") from error
    require(desktop_binary.is_file() and os.access(desktop_binary, os.X_OK),
            f"desktop binary is not executable: {desktop_binary}")
    require(cli_binary.is_file() and os.access(cli_binary, os.X_OK),
            f"standalone divisi-cli is not executable: {cli_binary}")
    DESKTOP_PATH = desktop_binary
    CLI_PATH = cli_binary
    desktop_version = call([str(DESKTOP_PATH), "--version"], timeout=15, env=version_env).strip()
    cli_help = call([str(CLI_PATH), "--help"], timeout=15, env=version_env)
    evidence: dict[str, Any] = {
        "test": "A01 no-Agent QHD Qt desk -> GUI save/reopen -> headless export",
        "harness": "tests/workflow/no_agent.py",
        "run_id": stamp,
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "status": "RUNNING",
        "application": {"binary": str(DESKTOP), "version": desktop_version,
                        "headless_cli": str(CLI), "cli_export_available": "export" in cli_help},
        "preset": {"launch_mode": "--demo", "name": "Divisi M1 · Melodic Dubstep Drop",
                   "project_id": "divisi.m1.demo", "edited_parameter": ADDRESS},
        "expected": {"desktop_screen": SCREEN, "qt_platform": "xcb", "sample_rate": RATE,
                     "quantum": QUANTUM, "gateway_enabled": False, "sdk_or_agent_enabled": False,
                     "edit_input": "real QtTest mouse drag", "save_action": "GUI project.save",
                     "reopen_argument": "--project", "export_bars_inclusive": [17, 24],
                     "export_non_silent": True, "wayland_claim": False},
        "environment_labels": {"display": "private Xvfb; not a user display",
                                "qt": "xcb; QHD 2560x1440; software OpenGL; scale 1",
                                "pipewire": "tests/pipewire/run-private.sh; private 48kHz/128-frame null sink",
                                "debug_bridge": "enabled only for real Qt read/screenshot/input",
                                "gateway": "not enabled; no --socket argument",
                                "sdk": "none; no Agent, SDK or MCP process",
                                "offline_export": "after GUI processes stop; DISPLAY/WAYLAND/PW runtime unset",
                                "physical_output": "not used; private silent null sink",
                                "wayland": "not tested"},
        "child_command_status": {},
        "steps": [],
    }
    write_json(evidence_path, evidence)
    try:
        require(DESKTOP_PATH.is_file() and os.access(DESKTOP_PATH, os.X_OK),
                f"desktop binary unavailable: {DESKTOP_PATH}")
        require(CLI_PATH.is_file() and os.access(CLI_PATH, os.X_OK),
                f"standalone divisi-cli unavailable: {CLI_PATH}")
        require("export" in cli_help, "headless CLI does not expose export")
        phase_env_outer = minimal_env()
        phase_env_outer["DIVISI_WORKFLOW_BINARY"] = str(DESKTOP)
        # The helper is given only non-secret OS settings; run-private supplies its private graph env.
        first_log = out / "demo.private-graph.log"
        first = run_pipewire_phase_child(out, "demo", phase_env_outer, timeout=240)
        first_log.write_text(first.stdout, encoding="utf-8")
        evidence["child_command_status"]["demo"] = {"returncode": first.returncode, "log": str(first_log)}
        write_json(evidence_path, evidence)
        require(first.returncode == 0,
                f"demo GUI phase failed ({first.returncode}); see {first_log}: {first.stdout[-5000:]}")
        first_result = json.loads((out / "demo.result.json").read_text(encoding="utf-8"))
        require(first_result.get("saved", {}).get("revision"), "GUI phase did not save an edited project")
        ui_revision_at_save = str(first_result["saved"]["revision"])
        expected_cutoff = float(first_result["saved"]["edited_cutoff"])
        visible_project = first_result.get("launch_observed", {}).get("project", {})
        require(visible_project.get("projectName") == "Divisi M1 · Melodic Dubstep Drop",
                f"initial --demo project was not the expected M1 preset: {visible_project!r}")
        saved_snapshot, saved_snapshot_meta = offline_project_snapshot(
            out, filename="saved-after-first-close.json")
        expected_revision = str(saved_snapshot_meta.get("revision") or "")
        require(expected_revision, "headless CLI could not identify the persisted revision after GUI shutdown")
        require(saved_snapshot.get("id") == "divisi.m1.demo",
                f"headless snapshot is not the M1 demo project: {saved_snapshot.get('id')!r}")
        require(math.isclose(float(saved_snapshot_meta["cutoff"]), expected_cutoff,
                             rel_tol=0, abs_tol=1e-6),
                f"GUI cutoff edit was not durable after closing the app: {saved_snapshot_meta!r}")
        first_result["durable_revision_after_close"] = expected_revision
        first_result["ui_revision_at_save"] = ui_revision_at_save
        evidence["steps"].append({
            "step": "headless_cli_snapshot_after_first_gui_shutdown",
            "expected": {"project_id": "divisi.m1.demo", "cutoff": expected_cutoff,
                         "display_and_pipewire_runtime": "unset"},
            "observed": saved_snapshot_meta,
            "status": "PASS",
        })
        evidence["steps"].extend(first_result.get("steps", []))
        evidence["demo_phase"] = first_result
        evidence["status"] = "RUNNING"
        write_json(evidence_path, evidence)

        write_json(out / "saved-expected.json", {"revision": expected_revision, "cutoff": expected_cutoff})
        reopen_log = out / "reopen.private-graph.log"
        reopened = run_pipewire_phase_child(out, "reopen", phase_env_outer, timeout=240)
        reopen_log.write_text(reopened.stdout, encoding="utf-8")
        evidence["child_command_status"]["reopen"] = {"returncode": reopened.returncode, "log": str(reopen_log)}
        write_json(evidence_path, evidence)
        require(reopened.returncode == 0,
                f"reopen GUI phase failed ({reopened.returncode}); see {reopen_log}: {reopened.stdout[-5000:]}")
        reopen_result = json.loads((out / "reopen.result.json").read_text(encoding="utf-8"))
        # The expected values are supplied independently of the reopened application.
        observed_revision = str(reopen_result.get("reopened_project", {}).get("revisionId", ""))
        observed_cutoff = float(reopen_result.get("reopened_parameter", {}).get("value"))
        require(observed_revision == expected_revision,
                f"reopened revision mismatch: {observed_revision!r} != {expected_revision!r}")
        require(math.isclose(observed_cutoff, expected_cutoff, rel_tol=0, abs_tol=1e-6),
                f"reopened cutoff mismatch: {observed_cutoff} != {expected_cutoff}")
        evidence["steps"].extend(reopen_result.get("steps", []))
        evidence["reopen_phase"] = reopen_result
        evidence["saved_revision"] = expected_revision
        evidence["edited_cutoff"] = expected_cutoff
        write_json(evidence_path, evidence)

        # This runs outside the PipeWire wrapper after both Qt apps and private graph daemons exited.
        cli_result = offline_cli(out, expected_revision, expected_cutoff)
        evidence["steps"].extend(cli_result["steps"])
        evidence["offline_cli"] = cli_result
        evidence["status"] = "PASS"
        evidence["completed_utc"] = datetime.now(timezone.utc).isoformat()
        write_json(evidence_path, evidence)
        print(json.dumps({"status": evidence["status"], "evidence": str(evidence_path),
                          "screenshot": str(out / "reopened.png"), "project": str(out / "Divisi A01 desk project.divisi"),
                          "export": cli_result["export"]}, ensure_ascii=False, indent=2))
        return 0
    except BaseException as error:
        evidence["status"] = "FAIL"
        evidence["failure"] = {"type": type(error).__name__, "message": str(error)}
        evidence["completed_utc"] = datetime.now(timezone.utc).isoformat()
        write_json(evidence_path, evidence)
        print(f"A01 no-Agent test failed: {type(error).__name__}: {error}", file=sys.stderr)
        print(f"Evidence: {evidence_path}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
