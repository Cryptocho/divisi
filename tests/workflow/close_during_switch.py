#!/usr/bin/env python3
"""Private-QHD regressions for closing Divisi during project/analysis transitions.

Uses the desktop-dev binary by default, or DIVISI_WORKFLOW_BINARY when explicitly
overridden. This harness uses only DebugBridge real QtTest input and an ICCCM
WM_DELETE_WINDOW request on the launched process's private Xvfb. It never enables
Gateway or an SDK client.
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
PIPEWIRE_RUNNER = ROOT / "tests/pipewire/run-private.sh"
SCREEN = "2560x1440x24"
CLOSE_TIMEOUT_S = 8.0
NORMAL_CLOSE_LIMIT_S = 5.0
ANALYSIS_TIMEOUT_S = 100.0
WRAPPER_TIMEOUT_S = 150.0

sys.path.insert(0, str(ROOT / "tests/workflow"))
import no_agent as shared  # noqa: E402
from workflowctl import DebugBridgeClient  # noqa: E402

OUT_ROOT = shared.OUT_ROOT
DESKTOP = shared.DESKTOP


class CheckFailure(AssertionError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise CheckFailure(message)


def write_json(path: Path, value: Any) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)


def current_group_members(pgid: int) -> list[dict[str, Any]]:
    members: list[dict[str, Any]] = []
    for path in Path("/proc").iterdir():
        if not path.name.isdigit():
            continue
        try:
            stat_text = (path / "stat").read_text(encoding="ascii", errors="replace")
            fields = stat_text.rsplit(")", 1)[1].strip().split()
            if len(fields) < 3 or int(fields[2]) != pgid:
                continue
            raw = (path / "cmdline").read_bytes()
            args = [part.decode("utf-8", errors="replace") for part in raw.split(b"\0") if part]
            members.append({"pid": int(path.name), "state": fields[0], "argv": args})
        except (OSError, PermissionError, ValueError, IndexError):
            continue
    return members


def terminate_app_group(pgid: int, debug_socket: Path, grace_s: float = 1.5) -> dict[str, Any]:
    """Bounded cleanup restricted to the xvfb-run session we created for this app."""
    members = current_group_members(pgid)
    if not members:
        return {"pgid": pgid, "signalled": False, "remaining": []}
    token = str(debug_socket)
    require(any(token in arg for item in members for arg in item["argv"]),
            f"refusing to signal process group {pgid}: no member carries our DebugBridge path")
    os.killpg(pgid, signal.SIGTERM)
    deadline = time.monotonic() + grace_s
    while time.monotonic() < deadline:
        members = current_group_members(pgid)
        if not members:
            return {"pgid": pgid, "signalled": True, "signal": "SIGTERM", "remaining": []}
        time.sleep(0.05)
    members = current_group_members(pgid)
    if members:
        # This is the same session/process-group ID created by our Popen. It was
        # verified against the socket before SIGTERM; the app may exit first,
        # leaving only Xvfb/xvfb-run members with no copy of that argv token.
        os.killpg(pgid, signal.SIGKILL)
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline and current_group_members(pgid):
            time.sleep(0.05)
    return {"pgid": pgid, "signalled": True, "signal": "SIGKILL",
            "remaining": current_group_members(pgid)}


def stop_own_wrapper_group(proc: subprocess.Popen[bytes], grace_s: float = 1.5) -> dict[str, Any]:
    """The caller created this Popen with start_new_session=True; signal only its group."""
    pgid = proc.pid
    members = current_group_members(pgid)
    if not members:
        return {"pgid": pgid, "signalled": False, "remaining": []}
    os.killpg(pgid, signal.SIGTERM)
    deadline = time.monotonic() + grace_s
    while time.monotonic() < deadline and current_group_members(pgid):
        time.sleep(0.05)
    members = current_group_members(pgid)
    if members:
        os.killpg(pgid, signal.SIGKILL)
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline and current_group_members(pgid):
            time.sleep(0.05)
    return {"pgid": pgid, "signalled": True, "remaining": current_group_members(pgid)}


def capture_screenshot(bridge: DebugBridgeClient, destination: Path) -> dict[str, Any]:
    response = bridge.request("screenshot", timeoutMs=7000)
    image = response.pop("image", "")
    require(response.get("encoding") == "png-base64" and image,
            f"DebugBridge screenshot missing PNG: {response!r}")
    destination.write_bytes(base64.b64decode(image, validate=True))
    return {**response, "path": str(destination), "bytes": destination.stat().st_size}


def visible_click(bridge: DebugBridgeClient, object_name: str) -> dict[str, Any]:
    bounds = bridge.request("bounds", objectName=object_name)
    require(bounds.get("visible") is True and bounds.get("enabled") is True,
            f"Qt control {object_name} is not visible and enabled: {bounds!r}")
    result = bridge.request("click", objectName=object_name)
    return {"objectName": object_name, "bounds": bounds.get("bounds"), "input": result}


def item_values(bridge: DebugBridgeClient, object_name: str, properties: list[str]) -> dict[str, Any]:
    return bridge.request("read", objectName=object_name, properties=properties).get("values", {})


def tree_object_names(bridge: DebugBridgeClient) -> tuple[set[str], bool]:
    response = bridge.request("tree", root="surface", maxDepth=24)
    names: set[str] = set()

    def collect(node: Any) -> None:
        if not isinstance(node, dict):
            return
        name = node.get("objectName")
        if isinstance(name, str) and name:
            names.add(name)
        for child in node.get("children", []):
            collect(child)

    collect(response.get("tree", {}))
    return names, bool(response.get("truncated"))


def controller(bridge: DebugBridgeClient) -> dict[str, Any]:
    return bridge.request("stats").get("controller", {})


def wait_for(predicate, timeout: float, label: str, proc: subprocess.Popen[bytes] | None = None) -> Any:
    deadline = time.monotonic() + timeout
    last: Any = None
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            raise RuntimeError(f"desktop launcher exited ({proc.returncode}) while waiting for {label}")
        try:
            last = predicate()
            if last:
                return last
        except (OSError, RuntimeError, KeyError, TypeError, ValueError):
            pass
        time.sleep(0.08)
    raise TimeoutError(f"timed out waiting for {label}; last={last!r}")


def launch_app(out: Path, name: str, socket_runtime: Path) -> dict[str, Any]:
    private = out / "private"
    shared.mkdir_private(private)
    for directory in (private / "home", private / "xdg", private / "xdg/config",
                      private / "xdg/data", private / "xdg/cache", private / "xdg/state"):
        shared.mkdir_private(directory)
    require(socket_runtime.is_dir() and not socket_runtime.is_symlink(),
            f"private DebugBridge runtime is not a real directory: {socket_runtime}")
    socket_path = socket_runtime / "debug.sock"
    gateway_socket = socket_runtime / "gateway.sock"
    require(len(os.fsencode(socket_path)) < 108,
            "private DebugBridge socket path exceeds Linux sockaddr_un limits")
    require(not socket_path.exists() and not socket_path.is_symlink()
            and not gateway_socket.exists() and not gateway_socket.is_symlink(),
            "stale private socket before launch")
    args = [str(DESKTOP), "--demo", "--debug-socket", str(socket_path)]
    require("--socket" not in args and "--agent" not in args and "--mcp" not in args,
            f"Gateway/Agent unexpectedly enabled: {args!r}")
    command = ["xvfb-run", "-a", "-s", f"-screen 0 {SCREEN}", *args]
    env = shared.phase_env(name, out)
    log_path = out / f"{name}.desktop.log"
    log_file = log_path.open("wb")
    try:
        proc = subprocess.Popen(command, cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
                                stdout=log_file, stderr=subprocess.STDOUT, start_new_session=True)
    except BaseException:
        log_file.close()
        raise
    group_path = out / f"{name}.group.json"
    try:
        write_json(group_path, {"pgid": proc.pid, "debug_socket": str(socket_path), "argv": command})
        def connect() -> DebugBridgeClient:
            if proc.poll() is not None:
                raise RuntimeError(f"xvfb-run exited early ({proc.returncode})")
            return DebugBridgeClient(str(socket_path), timeout=1.5)
        bridge = wait_for(connect, 35, "DebugBridge", proc)

        def workspace_ready():
            state = controller(bridge)
            project = state.get("project", {})
            transport = bridge.request("bounds", objectName="transport.play")
            if (project.get("loading") is False and project.get("projectName") and
                    transport.get("visible") and transport.get("enabled")):
                return state
            return False
        ready = wait_for(workspace_ready, 45, "loaded demo and enabled transport", proc)
        apps = wait_for(lambda: shared.app_process_for(DESKTOP, socket_path), 8,
                        "app process tied to this DebugBridge socket", proc)
        require(len(apps) == 1, f"expected one app process for {socket_path}, found {apps!r}")
        app = apps[0]
        app_argv = app["argv"]
        require(app_argv[0] == str(DESKTOP), f"wrong app binary in process argv: {app_argv!r}")
        require("--socket" not in app_argv and not any(x in {"--agent", "--mcp"} for x in app_argv),
                f"Gateway/Agent unexpectedly present in app argv: {app_argv!r}")
        require(not gateway_socket.exists(), f"unexpected Gateway socket: {gateway_socket}")
        return {"proc": proc, "pgid": proc.pid, "bridge": bridge, "log_file": log_file,
                "log_path": log_path, "socket_path": socket_path, "gateway_socket": gateway_socket,
                "app_pid": app["pid"], "argv": app_argv, "ready_project": ready.get("project", {}),
                "launch_command": command, "qhd_screen": SCREEN}
    except BaseException:
        try:
            terminate_app_group(proc.pid, socket_path)
        except BaseException:
            pass
        log_file.close()
        raise


def confirm_continue(bridge: DebugBridgeClient, out: Path, screenshot_name: str) -> dict[str, Any]:
    frame = bridge.request("waitFrame", timeoutMs=1500)
    shot = capture_screenshot(bridge, out / screenshot_name)
    surface = bridge.request("bounds", objectName="surface").get("bounds", {})
    require(float(surface.get("width", 0)) >= 2450 and float(surface.get("height", 0)) >= 1330,
            f"confirmation did not open on QHD surface: {surface!r}")
    # The visible modal is centered; its right-hand Pad is the actual '继续' action.
    x = float(surface["x"]) + float(surface["width"]) / 2 + 146
    y = float(surface["y"]) + float(surface["height"]) / 2 + 42
    click = bridge.request("click", windowX=x, windowY=y)
    return {"confirmation_frame": frame, "screenshot": shot,
            "continue_click": {"windowX": x, "windowY": y, "input": click}}


def dispatch_project_transition(bridge: DebugBridgeClient, out: Path, action: str,
                                screenshot_name: str, *, observe_loading: bool) -> dict[str, Any]:
    menu = visible_click(bridge, "project.menu")
    action_click = visible_click(bridge, f"project.{action}")
    confirmation = confirm_continue(bridge, out, screenshot_name)
    state: dict[str, Any] | None = None
    loading_seen: bool | None = None
    if observe_loading:
        deadline = time.monotonic() + 1.0
        loading_seen = False
        while time.monotonic() < deadline:
            state = controller(bridge).get("project", {})
            if state.get("loading") is True:
                loading_seen = True
                break
            time.sleep(0.01)
    return {"menu_click": menu, "transition_action": action_click,
            "confirmation": confirmation, "project_state_at_close": state,
            "loading_observed_in_flight": loading_seen,
            "native_close_follows_continue_without_extra_bridge_read": not observe_loading}


def image_switch_close(bridge: DebugBridgeClient, out: Path, proc: subprocess.Popen[bytes]) -> dict[str, Any]:
    workspace = visible_click(bridge, "workspace.analyze")
    dock = visible_click(bridge, "dock.analysis")
    def panel_visible():
        bounds = bridge.request("bounds", objectName="analysis.panel")
        return bounds if bounds.get("visible") else False
    panel = wait_for(panel_visible, 10, "analysis panel visible", proc)
    run = bridge.request("bounds", objectName="analysis.run")
    require(run.get("visible") and run.get("enabled"), f"Analysis run action unavailable: {run!r}")
    run_click = bridge.request("click", objectName="analysis.run")

    deadline = time.monotonic() + ANALYSIS_TIMEOUT_S
    last: dict[str, Any] = {}
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"desktop exited while offline analysis was running ({proc.returncode})")
        panel_values = item_values(bridge, "analysis.panel", ["complete", "busy", "problem", "jobId", "viewKey"])
        status_values = item_values(bridge, "analysis.status", ["text"])
        image_values = item_values(bridge, "analysis.viewer", ["loaded"])
        last = {"panel": panel_values, "status": status_values.get("text"), "viewer": image_values}
        problem = panel_values.get("problem")
        if problem and not panel_values.get("busy") and not panel_values.get("complete"):
            raise RuntimeError(f"analysis failed before waveform rendered: {problem}; {last!r}")
        if panel_values.get("complete") is True and panel_values.get("busy") is False and image_values.get("loaded") is True:
            break
        time.sleep(0.08)
    else:
        raise TimeoutError(f"analysis result and rendered waveform not ready within {ANALYSIS_TIMEOUT_S}s: {last!r}")
    waveform_screenshot = capture_screenshot(bridge, out / "analysis-waveform.png")
    require(waveform_screenshot.get("width", 0) >= 2450 and waveform_screenshot.get("height", 0) >= 1330,
            f"analysis waveform screenshot is not QHD: {waveform_screenshot!r}")

    burst: list[dict[str, Any]] = []
    # All view changes are genuine QtTest clicks. No QML state/property is assigned.
    sequence = ["spectrum", "piano_roll", "device_chain", "mixer", "waveform", "spectrum"]
    for view in sequence:
        control = bridge.request("bounds", objectName=f"analysis.view.{view}")
        require(control.get("visible") is True and control.get("enabled") is True,
                f"image view selector {view} unavailable: {control!r}")
        click = bridge.request("click", objectName=f"analysis.view.{view}")
        selected = item_values(bridge, "analysis.panel", ["viewKey", "complete"])
        image = item_values(bridge, "analysis.viewer", ["loaded"])
        require(selected.get("viewKey") == view and selected.get("complete") is True,
                f"Qt click did not select requested analysis image view {view}: {selected!r}")
        burst.append({"view": view, "click": click, "image_loaded_after_click": image.get("loaded")})

    pending = sum(entry.get("image_loaded_after_click") is False for entry in burst)
    require(pending >= 2 and burst[-1].get("image_loaded_after_click") is False,
            f"rapid switches did not leave repeated image responses pending for cancellation; "
            f"need at least two pending samples and a pending final image: {burst!r}")
    return {"navigation": {"workspace": workspace, "dock": dock},
            "analysis_panel_bounds": panel, "analysis_run_control": run,
            "analysis_run_click": run_click,
            "analysis_ready": last, "rendered_waveform_screenshot": waveform_screenshot,
            "rapid_view_switches": burst,
            "cancellation_window": {"pending_image_samples": pending,
                                    "final_image_pending_before_native_close": True}}


def qml_error_lines(log_text: str) -> list[str]:
    pattern = re.compile(
        r"(?i)(?:\bQML Error\b|\bQQml(?:Expression|Component|ApplicationEngine)[^\n]*(?:error|failed|not ready)|"
        r"(?:qrc|file):[^\n]*\b(?:TypeError|ReferenceError)\b)"
    )
    return [line for line in log_text.splitlines() if pattern.search(line)]


def wait_for_clean_shutdown(launch: dict[str, Any], close_request: dict[str, Any]) -> dict[str, Any]:
    proc: subprocess.Popen[bytes] = launch["proc"]
    bridge: DebugBridgeClient | None = launch.get("bridge")
    if bridge is not None:
        try:
            bridge.close()
        except OSError:
            pass
        launch["bridge"] = None
    started = time.monotonic()
    try:
        returncode = proc.wait(timeout=CLOSE_TIMEOUT_S)
    except subprocess.TimeoutExpired as error:
        launch["close_timeout"] = True
        cleanup = terminate_app_group(launch["pgid"], launch["socket_path"])
        try:
            returncode = proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            returncode = None
        raise TimeoutError(
            f"WM_DELETE_WINDOW did not close app within {CLOSE_TIMEOUT_S}s; bounded app-group cleanup={cleanup!r}; "
            f"launcher returncode={returncode}"
        ) from error
    elapsed_ms = round((time.monotonic() - started) * 1000)
    log_file = launch["log_file"]
    log_file.flush()
    log_text = launch["log_path"].read_text(encoding="utf-8", errors="replace")
    errors = qml_error_lines(log_text)
    deadline = time.monotonic() + 1.0
    members = current_group_members(launch["pgid"])
    while members and time.monotonic() < deadline:
        time.sleep(0.04)
        members = current_group_members(launch["pgid"])
    remaining_app = shared.app_process_for(DESKTOP, launch["socket_path"])
    sockets = sorted(str(path) for path in (launch["socket_path"], launch["gateway_socket"]) if path.exists())
    outcome = {**close_request, "launcher_returncode": returncode, "close_elapsed_ms": elapsed_ms,
               "close_deadline_seconds": CLOSE_TIMEOUT_S, "normal_close_limit_ms": int(NORMAL_CLOSE_LIMIT_S * 1000),
               "debug_socket_removed": not launch["socket_path"].exists(),
               "gateway_socket_absent": not launch["gateway_socket"].exists(),
               "remaining_app_processes": remaining_app, "remaining_private_group_members": members,
               "remaining_private_sockets": sockets, "qml_error_lines": errors}
    require(returncode == 0, f"desktop did not exit normally after close: {outcome!r}")
    require(elapsed_ms <= NORMAL_CLOSE_LIMIT_S * 1000,
            f"desktop shutdown exceeded normal-close budget: {outcome!r}")
    require(not remaining_app and not members and not sockets,
            f"app respawn/zombie/private socket remained after shutdown: {outcome!r}")
    require(not errors, f"QML error logged during shutdown race: {errors!r}")
    return outcome


def project_switch_scenario(out: Path, name: str, action: str,
                            socket_runtime: Path) -> dict[str, Any]:
    launch = launch_app(out, name, socket_runtime)
    result: dict[str, Any] = {"name": name, "launch": {"argv": launch["argv"],
                "project": launch["ready_project"], "qhd_screen": SCREEN,
                "gateway_socket": str(launch["gateway_socket"]),
                "gateway_socket_exists": launch["gateway_socket"].exists()}, "steps": []}
    write_json(out / f"{name}.partial.json", result)
    try:
        observe_loading = name != "new-immediate"
        transition = dispatch_project_transition(
            launch["bridge"], out, action, f"{name}-confirmation.png",
            observe_loading=observe_loading)
        transition_ok = transition.get("loading_observed_in_flight") is True
        result["transition_attempt"] = transition
        write_json(out / f"{name}.partial.json", result)
        close_request = shared.request_native_window_close(launch["app_pid"])
        result["native_close_request"] = close_request
        result["shutdown"] = wait_for_clean_shutdown(launch, close_request)
        result["steps"].append({"step": "confirm_project_transition_by_real_qt_click",
                                "expected": {"action": action,
                                             "close_timing": "immediate" if not observe_loading else "loading observed"},
                                "observed": transition, "status": "PASS" if (transition_ok or not observe_loading) else "FAIL"})
        result["steps"].append({"step": "native_close_during_project_transition",
                                "expected": "WM_DELETE_WINDOW -> exit 0 quickly; no app/group/socket/QML error remains",
                                "observed": result["shutdown"],
                                "status": "PASS" if (transition_ok or not observe_loading) else "FAIL"})
        write_json(out / f"{name}.partial.json", result)
        require(transition_ok or not observe_loading,
                f"project transition was not observed loading when closed: {transition!r}")
        result["status"] = "PASS"
    finally:
        bridge = launch.get("bridge")
        if bridge is not None:
            try:
                bridge.close()
            except OSError:
                pass
        if launch["proc"].poll() is None:
            try:
                result["bounded_cleanup"] = terminate_app_group(launch["pgid"], launch["socket_path"])
            except BaseException as cleanup_error:
                result["bounded_cleanup"] = {"error": f"{type(cleanup_error).__name__}: {cleanup_error}"}
            try:
                launch["proc"].wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                result.setdefault("bounded_cleanup", {})["launcher_still_running"] = True
        launch["log_file"].close()
        if result.get("status") != "PASS":
            result["status"] = "FAIL"
        write_json(out / f"{name}.result.json", result)
    return result


def analysis_scenario(out: Path, socket_runtime: Path) -> dict[str, Any]:
    name = "analysis-image-close"
    launch = launch_app(out, name, socket_runtime)
    result: dict[str, Any] = {"name": name, "launch": {"argv": launch["argv"],
                "project": launch["ready_project"], "qhd_screen": SCREEN,
                "gateway_socket": str(launch["gateway_socket"]),
                "gateway_socket_exists": launch["gateway_socket"].exists()}, "steps": []}
    write_json(out / f"{name}.partial.json", result)
    try:
        names, tree_truncated = tree_object_names(launch["bridge"])
        if "workspace.analyze" not in names:
            relevant_names = sorted(name for name in names
                                    if "analysis" in name.lower() or "analy" in name.lower())
            result["unsupported_scenario"] = {
                "required_control": "workspace.analyze",
                "tree_truncated": tree_truncated,
                "observed_analysis_controls": relevant_names,
                "reason": "desktop binary does not expose the analysis workspace required by this scenario",
            }
            result["steps"].append({
                "step": "analysis_workspace_preflight",
                "expected": "workspace.analyze and analysis.run available for the image-cancellation case",
                "observed": result["unsupported_scenario"],
                "status": "FAIL",
            })
            write_json(out / f"{name}.partial.json", result)
            raise CheckFailure(
                "analysis-image-close is unsupported by this desktop binary: "
                "workspace.analyze is missing; see unsupported_scenario for observed controls"
            )
        write_json(out / f"{name}.partial.json", result)
        loaded = image_switch_close(launch["bridge"], out, launch["proc"])
        result["analysis_switch_observation"] = loaded
        close_request = shared.request_native_window_close(launch["app_pid"])
        result["native_close_request"] = close_request
        result["shutdown"] = wait_for_clean_shutdown(launch, close_request)
        result["steps"].append({"step": "analysis_ready_waveform_rendered_and_real_qt_view_switches",
                                "expected": "analysis.run renders waveform; repeated real view clicks leave image responses pending",
                                "observed": loaded, "status": "PASS"})
        result["steps"].append({"step": "native_close_during_analysis_image_cancellation",
                                "expected": "WM_DELETE immediately after final UI switch; exit 0 and clean sockets/process group",
                                "observed": result["shutdown"], "status": "PASS"})
        result["status"] = "PASS"
    finally:
        bridge = launch.get("bridge")
        if bridge is not None:
            try:
                bridge.close()
            except OSError:
                pass
        if launch["proc"].poll() is None:
            try:
                result["bounded_cleanup"] = terminate_app_group(launch["pgid"], launch["socket_path"])
            except BaseException as cleanup_error:
                result["bounded_cleanup"] = {"error": f"{type(cleanup_error).__name__}: {cleanup_error}"}
            try:
                launch["proc"].wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                result.setdefault("bounded_cleanup", {})["launcher_still_running"] = True
        launch["log_file"].close()
        if result.get("status") not in {"PASS", "SKIP"}:
            result["status"] = "FAIL"
        write_json(out / f"{name}.result.json", result)
    return result


def private_child(out: Path, name: str, socket_runtime: Path) -> int:
    try:
        if name == "new-immediate":
            result = project_switch_scenario(out, name, "new", socket_runtime)
        elif name == "new-demo-confirm":
            result = project_switch_scenario(out, name, "demo", socket_runtime)
        elif name == "analysis-image-close":
            result = analysis_scenario(out, socket_runtime)
        else:
            raise CheckFailure(f"unknown private scenario {name!r}")
        write_json(out / f"{name}.result.json", result)
        return 0 if result.get("status") in {"PASS", "SKIP"} else 1
    except BaseException as error:
        result_path = out / f"{name}.partial.json"
        result: dict[str, Any] = {"name": name, "status": "FAIL"}
        if result_path.is_file():
            try:
                result.update(json.loads(result_path.read_text(encoding="utf-8")))
            except (OSError, json.JSONDecodeError):
                pass
        result.update({"status": "FAIL", "failure": {"type": type(error).__name__, "message": str(error)}})
        write_json(out / f"{name}.result.json", result)
        print(f"close_during_switch.py {name}: {type(error).__name__}: {error}", file=sys.stderr)
        return 1


def run_private_wrapper(out: Path, name: str, runner_env: dict[str, str]) -> dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix="divisi-close-", dir="/tmp") as runtime:
        return _run_private_wrapper(out, name, runner_env, Path(runtime))


def _run_private_wrapper(out: Path, name: str, runner_env: dict[str, str],
                        socket_runtime: Path) -> dict[str, Any]:
    child = [str(PIPEWIRE_RUNNER), sys.executable, "-B", str(Path(__file__).resolve()),
             "--private-scenario", name, "--out", str(out),
             "--socket-runtime", str(socket_runtime)]
    log_path = out / f"{name}.private-graph.log"
    proc = subprocess.Popen(child, cwd=ROOT, env=runner_env, stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        stdout, _ = proc.communicate(timeout=WRAPPER_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        app_group_cleanup = None
        group_path = out / f"{name}.group.json"
        if group_path.is_file():
            try:
                group_info = json.loads(group_path.read_text(encoding="utf-8"))
                app_group_cleanup = terminate_app_group(
                    int(group_info["pgid"]), Path(group_info["debug_socket"]))
            except (OSError, KeyError, TypeError, ValueError, json.JSONDecodeError) as cleanup_error:
                app_group_cleanup = {"error": str(cleanup_error)}
        wrapper_cleanup = stop_own_wrapper_group(proc)
        try:
            stdout, _ = proc.communicate(timeout=2.0)
        except subprocess.TimeoutExpired:
            stdout = b""
        result_path = out / f"{name}.result.json"
        failure = {"name": name, "status": "FAIL", "failure": {
            "type": "TimeoutError", "message": f"private PipeWire wrapper exceeded {WRAPPER_TIMEOUT_S}s"},
                   "app_group_cleanup": app_group_cleanup,
                   "wrapper_cleanup": wrapper_cleanup, "wrapper_returncode": proc.returncode}
        if result_path.is_file():
            try:
                failure["scenario"] = json.loads(result_path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                pass
        write_json(result_path, failure)
        log_path.write_bytes(stdout or b"")
        return failure
    log_path.write_bytes(stdout)
    result_path = out / f"{name}.result.json"
    if result_path.is_file():
        try:
            result = json.loads(result_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            result = {"name": name, "status": "FAIL", "failure": {"message": "invalid scenario JSON"}}
    else:
        result = {"name": name, "status": "FAIL", "failure": {
            "message": "private helper returned no scenario evidence"}}
    result["wrapper_returncode"] = proc.returncode
    result["wrapper_log"] = str(log_path)
    result["wrapper_command"] = child
    scenario_status = result.get("status")
    result["status"] = scenario_status if proc.returncode == 0 and scenario_status in {"PASS", "SKIP"} else "FAIL"
    write_json(result_path, result)
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--private-scenario", choices=("new-immediate", "new-demo-confirm", "analysis-image-close"),
                        help=argparse.SUPPRESS)
    parser.add_argument("--out", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--socket-runtime", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.private_scenario:
        if args.out is None or args.socket_runtime is None:
            parser.error("--out and --socket-runtime are required for a private scenario")
        return private_child(args.out, args.private_scenario, args.socket_runtime)

    require(DESKTOP.is_file() and os.access(DESKTOP, os.X_OK),
            f"desktop binary unavailable: {DESKTOP}; set DIVISI_BUILD_DIR or DIVISI_WORKFLOW_BINARY")
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + f"-{os.getpid()}"
    out = OUT_ROOT / f"cr-{stamp}"
    require(not out.exists() and not out.is_symlink(), f"refusing existing close-test run directory: {out}")
    shared.mkdir_private(out)
    version_env = shared.minimal_env()
    version_env["QT_QPA_PLATFORM"] = "offscreen"
    version = shared.call([str(DESKTOP), "--version"], timeout=15, env=version_env).strip()
    runner_env = shared.minimal_env()
    runner_env["DIVISI_WORKFLOW_BINARY"] = str(DESKTOP)
    evidence_path = out / "evidence.json"
    evidence: dict[str, Any] = {
        "test": "close-during-project-transition-and-analysis-image-switch",
        "harness": "tests/workflow/close_during_switch.py",
        "run_id": stamp,
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "status": "RUNNING",
        "binary": str(DESKTOP),
        "version": version,
        "screen": SCREEN,
        "isolation": {"display": "private xvfb-run", "pipewire": "tests/pipewire/run-private.sh private null sink",
                      "gateway": "disabled; no --socket argument", "sdk": "none", "network": "no Web requests"},
        "expected": {"native_close_exit_code": 0, "normal_close_limit_seconds": NORMAL_CLOSE_LIMIT_S,
                     "hard_close_timeout_seconds": CLOSE_TIMEOUT_S, "gateway_socket_absent": True,
                     "debug_socket_removed": True, "owned_process_group_empty": True,
                     "qml_errors": 0, "analysis_waveform_ready": True},
        "scenario_command_status": {},
        "scenarios": [],
    }
    write_json(evidence_path, evidence)
    failures = 0
    skips = 0
    for name in ("new-immediate", "new-demo-confirm", "analysis-image-close"):
        result = run_private_wrapper(out, name, runner_env)
        evidence["scenario_command_status"][name] = result.get("wrapper_returncode")
        evidence["scenarios"].append(result)
        if result.get("status") == "FAIL":
            failures += 1
        elif result.get("status") == "SKIP":
            skips += 1
        write_json(evidence_path, evidence)
    evidence["status"] = "FAIL" if failures else "PARTIAL" if skips else "PASS"
    evidence["completed_utc"] = datetime.now(timezone.utc).isoformat()
    write_json(evidence_path, evidence)
    print(json.dumps({"status": evidence["status"], "evidence": str(evidence_path),
                      "binary": str(DESKTOP), "scenarios": [
                          {"name": item["name"], "status": item.get("status"),
                           "wrapper_returncode": item.get("wrapper_returncode"),
                           "shutdown": item.get("shutdown"), "failure": item.get("failure")}
                          for item in evidence["scenarios"]]}, ensure_ascii=False, indent=2))
    return 0 if failures == 0 and skips == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
