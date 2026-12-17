#!/usr/bin/env python3
"""SDK-free missing external-device recovery workflow using isolated Xvfb + real QtTest input."""
from __future__ import annotations

import argparse
import base64
import json
import os
import re
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "tests/workflow") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests/workflow"))

from paths import OUTPUT_DIR  # noqa: E402
from workflowctl import DebugBridgeClient  # noqa: E402


_QML_LOG_ERROR = re.compile(
    r"(?i)(?:\bQML\s+(?:Warning|Error)\b|"
    r"\bqml:\s*(?:warning|error)\b|"
    r"\bUnable to assign\b|"
    r"\b(?:TypeError|ReferenceError|SyntaxError)\b|"
    r"(?:qrc|file):[^\n]*(?:\b(?:warning|error):|\bQML\s+\w+\s*:)|"
    r"\bQQml(?:Expression|Component|ApplicationEngine)[^\n]*(?:error|failed|not ready)|"
    r"\bBinding loop detected\b)"
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def qml_error_lines(log_text: str) -> list[str]:
    """Return QML/JS diagnostics which make this UI proof non-clean."""
    return [line for line in log_text.splitlines() if _QML_LOG_ERROR.search(line)]


def test_qml_log_scanner() -> None:
    """Keep the strict scan itself covered without starting a desktop."""
    clean_log = "Divisi ready\nQML fixture metadata loaded\n"
    require(not qml_error_lines(clean_log), "clean desktop log was misclassified as a QML error")
    diagnostics = (
        "qrc:/app/Widget.qml:12: TypeError: Cannot read property 'x' of undefined",
        "file:///tmp/Widget.qml:14: ReferenceError: missingValue is not defined",
        "QML Warning: binding loop detected",
        "qml: Warning: context property is missing",
        "qrc:/app/Widget.qml:17: QML Label: Cannot assign [undefined] to QString",
        "file:///tmp/Widget.qml:19: warning: failed to load component",
        "qrc:/app/Widget.qml:12:5: Unable to assign [undefined] to double",
        "Unable to assign [undefined] to double",
        "QQmlApplicationEngine failed to load component",
        "QQmlExpression: Expression evaluation failed",
        "Binding loop detected for property \"visible\"",
    )
    for diagnostic in diagnostics:
        require(qml_error_lines(diagnostic) == [diagnostic],
                f"strict QML log scan failed to detect {diagnostic!r}")


def create_artifact_directory() -> Path:
    root = OUTPUT_DIR
    require(root.resolve() == root, f"refusing redirected workflow artifact path: {root}")
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = root.lstat()
    require(stat.S_ISDIR(info.st_mode) and info.st_uid == os.getuid(),
            f"workflow artifact directory must be an owned real directory: {root}")
    return Path(tempfile.mkdtemp(prefix="p5-missing-", dir=root))


def restricted_environment(source: dict[str, str] | None = None) -> dict[str, str]:
    source = os.environ if source is None else source
    keep = {"PATH", "LANG", "LC_ALL", "LC_CTYPE", "LC_MESSAGES", "TMPDIR", "USER", "LOGNAME"}
    env = {key: value for key, value in source.items()
           if key in keep or key.startswith("LC_")}
    env.setdefault("PATH", "/usr/bin:/bin")
    return env


def write_workflow_evidence(directory: Path, evidence: dict[str, Any]) -> Path:
    path = directory / "evidence.json"
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0), 0o600)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as output:
            descriptor = -1
            json.dump(evidence, output, ensure_ascii=False, indent=2)
            output.write("\n")
            output.flush()
            os.fsync(output.fileno())
    finally:
        if descriptor >= 0:
            os.close(descriptor)
    return path


def read_item(bridge: DebugBridgeClient, name: str, properties: list[str]) -> dict[str, Any]:
    return bridge.request("read", objectName=name, properties=properties).get("values", {})


def bounds(bridge: DebugBridgeClient, name: str) -> dict[str, Any]:
    return bridge.request("bounds", objectName=name)


def save_review_screenshot(bridge: DebugBridgeClient, label: str) -> dict[str, Any]:
    screenshot = bridge.request("screenshot")
    width, height = int(screenshot.get("width", 0)), int(screenshot.get("height", 0))
    require(width >= 2450 and height >= 1330,
            f"workflow did not run at QHD 125%: {screenshot!r}")
    image = base64.b64decode(screenshot.get("image", ""), validate=True)
    require(bool(image), "isolated QHD screen capture was empty")

    directory = _artifact_directory
    require(not directory.is_symlink(), f"refusing symlink in screenshot destination: {directory}")
    info = directory.lstat()
    require(stat.S_ISDIR(info.st_mode) and info.st_uid == os.getuid(),
            f"screenshot destination must be an owned real directory: {directory}")
    path = directory / f"{label}.png"
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    descriptor = os.open(path, flags, 0o600)
    try:
        os.fchmod(descriptor, 0o600)
        with os.fdopen(descriptor, "wb") as image_file:
            descriptor = -1
            image_file.write(image)
    finally:
        if descriptor >= 0:
            os.close(descriptor)
    print(f"QHD screenshot: {path}")
    _screenshot_paths.append(str(path.resolve()))
    return screenshot


def click(bridge: DebugBridgeClient, name: str, *, require_enabled: bool = True) -> None:
    item = bounds(bridge, name)
    require(item.get("visible") is True, f"{name} is not visible: {item!r}")
    if require_enabled:
        require(item.get("enabled") is True, f"{name} is not enabled: {item!r}")
    bridge.request("click", objectName=name)
    bridge.request("waitFrame", timeoutMs=3000)


def wait_until(predicate: Callable[[], Any], label: str, proc: subprocess.Popen[bytes],
               log_path: Path, timeout: float = 40.0) -> Any:
    deadline = time.monotonic() + timeout
    last: Any = None
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
            raise RuntimeError(f"desktop exited {proc.returncode} while waiting for {label}\n{log[-12000:]}")
        try:
            last = predicate()
            if last:
                return last
        except (OSError, RuntimeError, ValueError, KeyError) as error:
            last = str(error)
        time.sleep(0.12)
    log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    raise TimeoutError(f"timed out waiting for {label}; last={last!r}\n{log[-12000:]}")


def project_stats(bridge: DebugBridgeClient) -> dict[str, Any]:
    return bridge.request("stats").get("controller", {}).get("project", {})


def project_named(bridge: DebugBridgeClient, name: str) -> dict[str, Any] | None:
    state = project_stats(bridge)
    return state if state.get("projectName") == name and state.get("loading") is False else None


def visible_bounds(bridge: DebugBridgeClient, name: str) -> dict[str, Any] | None:
    item = bounds(bridge, name)
    return item if item.get("visible") is True else None


def text_containing(bridge: DebugBridgeClient, name: str, needle: str) -> str | None:
    text = read_item(bridge, name, ["text"]).get("text", "")
    return text if needle in text else None


def text_containing_all(bridge: DebugBridgeClient, name: str, *needles: str) -> str | None:
    text = read_item(bridge, name, ["text"]).get("text", "")
    return text if all(needle in text for needle in needles) else None


def wait_for_validated_readiness(bridge: DebugBridgeClient, label: str,
                                proc: subprocess.Popen[bytes], log_path: Path,
                                timeout: float = 20.0) -> str:
    initial = "默认拒绝导出。先校验当前工程修订的冻结音频；校验不等于授权。"

    def updated_message() -> str | None:
        text = read_item(bridge, "delivery.externalReadinessStatus", ["text"]).get("text", "")
        return text if text and text != initial else None

    try:
        status = wait_until(updated_message, label, proc, log_path, timeout)
    except TimeoutError as error:
        observed = read_item(bridge, "delivery.externalReadinessStatus", ["text"])
        panel = read_item(bridge, "delivery.panel", [
            "hasUnresolvedExternalDevices", "externalReadinessContextKey", "externalConsentContextKey",
            "validRange", "sampleRate", "endFrameText", "visible",
        ])
        raise TimeoutError(
            f"{error}\nreadiness item={observed!r}\npanel state={panel!r}") from error
    require("已通过内容校验与离线图编译" in status,
            f"frozen-source preflight failed: {status!r}")
    return status


def set_entry(bridge: DebugBridgeClient, object_name: str, value: str) -> None:
    item = bounds(bridge, object_name)
    require(item.get("visible") is True and item.get("enabled") is True,
            f"entry {object_name} is unavailable: {item!r}")
    bridge.request("doubleClick", objectName=object_name)
    bridge.request("key", objectName=object_name + ".input", key="A", modifiers=["ctrl"])
    bridge.request("key", objectName=object_name + ".input", key="Backspace")
    bridge.request("key", objectName=object_name + ".input", text=value)
    values = read_item(bridge, object_name + ".input", ["text"])
    require(values.get("text") == value, f"text input was not delivered to {object_name}: {values!r}")
    bridge.request("key", objectName=object_name + ".input", key="Enter")
    committed = read_item(bridge, object_name, ["value"])
    require(committed.get("value") == value, f"entry did not commit {object_name}: {committed!r}")


def open_project_via_ui(bridge: DebugBridgeClient, path: Path) -> None:
    click(bridge, "project.menu")
    click(bridge, "project.open")
    wait_until(lambda: bounds(bridge, "source.path").get("visible") is True,
               "Open Project path field", _process, _log_path)
    bridge.request("key", objectName="source.path", key="A", modifiers=["ctrl"])
    bridge.request("key", objectName="source.path", key="Backspace")
    bridge.request("key", objectName="source.path", text=str(path))
    require(read_item(bridge, "source.path", ["text"]).get("text") == str(path),
            "Open Project path was not entered through the visible field")
    click(bridge, "source.submit")


_process: subprocess.Popen[bytes]
_log_path: Path
_artifact_directory: Path
_screenshot_paths: list[str] = []


def run(binary: Path, fixture_cli: Path) -> None:
    runtime_value = os.environ.get("DIVISI_WORKFLOW_RUNTIME_DIR")
    require(bool(runtime_value), "DIVISI_WORKFLOW_RUNTIME_DIR must point to the CTest-private base directory")
    runtime_base = Path(os.path.abspath(runtime_value))
    current = Path(runtime_base.anchor)
    for component in runtime_base.parts[1:]:
        current = current / component
        require(not current.is_symlink(), f"refusing symlink in CTest runtime base: {current}")
    predicted_runtime = runtime_base / ("p5-missing-" + "x" * 8) / "runtime"
    predicted_socket = predicted_runtime / "gateway-runtime" / "gateway.sock"
    if len(os.fsencode(predicted_socket)) >= 108:
        runtime_base = Path("/tmp")
        tmp_stat = runtime_base.lstat()
        require(stat.S_ISDIR(tmp_stat.st_mode) and not stat.S_ISLNK(tmp_stat.st_mode) and
                bool(tmp_stat.st_mode & stat.S_ISVTX),
                "short Unix socket fallback requires a real sticky /tmp directory")
    else:
        runtime_base.mkdir(parents=True, exist_ok=True, mode=0o700)
        base_stat = runtime_base.lstat()
        require(stat.S_ISDIR(base_stat.st_mode) and not stat.S_ISLNK(base_stat.st_mode) and
                base_stat.st_uid == os.getuid(),
                "CTest runtime base must be an owned real directory")

    with tempfile.TemporaryDirectory(prefix="p5-missing-", dir=runtime_base) as temporary:
        temp_root = Path(temporary)
        runtime = temp_root / "runtime"
        runtime.mkdir(mode=0o700)
        debug_socket = runtime / "debug.sock"
        gateway_socket = runtime / "gateway-runtime" / "gateway.sock"
        require(len(os.fsencode(debug_socket)) < 108 and len(os.fsencode(gateway_socket)) < 108,
                "private Unix socket paths exceed Linux sockaddr_un limits")
        fixtures = temp_root / "fixtures"
        fixture_env = restricted_environment()
        fixture_result = subprocess.run([str(fixture_cli), "--output-dir", str(fixtures)],
                                        check=False, env=fixture_env,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        require(fixture_result.returncode == 0,
                f"synthetic fixture generator failed ({fixture_result.returncode}): {fixture_result.stdout[-4000:]}")
        valid_project = fixtures / "valid-freeze.divisi"
        unavailable_project = fixtures / "unavailable-freeze.divisi"
        clean_project = fixtures / "clean.divisi"
        require(valid_project.is_dir() and unavailable_project.is_dir() and clean_project.is_dir(),
                "synthetic fixture generator did not create all expected project roots")

        env = restricted_environment()
        env.update({
            "DIVISI_WORKFLOW_BINARY": str(binary),
            "DIVISI_WORKFLOW_RUNTIME_DIR": str(runtime),
            "DIVISI_WORKFLOW_XVFB_SCREEN": "2560x1440x24",
            "DIVISI_WORKFLOW_QT_SCALE_FACTOR": "1.25",
        })
        desktop = ROOT / "tests/workflow/desktop.sh"
        artifact_directory = create_artifact_directory()
        global _process, _log_path, _artifact_directory
        _artifact_directory = artifact_directory
        _log_path = artifact_directory / "desktop.log"
        _screenshot_paths.clear()
        workflow_error: BaseException | None = None
        log_descriptor = os.open(
            _log_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0), 0o600)
        with os.fdopen(log_descriptor, "wb") as log:
            _process = subprocess.Popen(
                [str(desktop), "--project", str(valid_project), "--no-audio"],
                cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT,
                start_new_session=True,
            )
            bridge: DebugBridgeClient | None = None
            try:
                deadline = time.monotonic() + 60.0
                while time.monotonic() < deadline:
                    if _process.poll() is not None:
                        break
                    try:
                        bridge = DebugBridgeClient(debug_socket, timeout=2.0)
                        break
                    except (OSError, RuntimeError, socket.timeout):
                        time.sleep(0.1)
                require(bridge is not None, "Debug Bridge did not start in the isolated Xvfb session")
                assert bridge is not None

                wait_until(lambda: project_named(bridge, "冻结可用的缺失设备工程"),
                           "valid frozen fixture project", _process, _log_path, 60.0)
                # Select the affected track through a real mouse event; keep the
                # plug-in instance selected and inspect it without a restart/load.
                if not bounds(bridge, "device.missingInspector").get("visible"):
                    click(bridge, "track:track.external")
                    click(bridge, "chain.device:device.external")
                inspector = wait_until(
                    lambda: visible_bounds(bridge, "device.missingInspector"),
                    "inert missing-device inspector", _process, _log_path)
                require(inspector.get("enabled") is True, "missing-device inspector must remain inspectable")
                identity = read_item(bridge, "device.missingIdentity", ["text"]).get("text", "")
                require("org.divisi.synthetic.missing-fixture" in identity and "1.0-fixture" in identity,
                        f"missing plug-in identity/version was not displayed: {identity!r}")
                state_label = wait_until(
                    lambda: text_containing(bridge, "device.missingState", "已保留并通过 SHA-256 校验"),
                    "retained opaque state verification", _process, _log_path)
                require("原生状态" in state_label, f"saved state status is unclear: {state_label!r}")
                saved_parameter = read_item(
                    bridge, "device.missingParameterValue:gain", ["text"]).get("text", "")
                require("37.5" in saved_parameter and "%" in saved_parameter,
                        f"inert parameter value was not shown: {saved_parameter!r}")
                saved_position = read_item(
                    bridge, "chain.device:device.external", ["index"]).get("index")
                require(saved_position == 0, f"fixture missing-device slot is not the expected first chain position: {saved_position!r}")
                missing_chain = bounds(bridge, "chain.remove")
                require(missing_chain.get("enabled") is False,
                        "unresolved external device must preserve its chain position and be non-removable")
                track_name = bounds(bridge, "track.name:track.external")
                require(track_name.get("enabled") is False,
                        "project edits must fail closed while unresolved external devices are present")

                save_review_screenshot(bridge, "inspector")

                # Collaboration remains usable for read-only branch/history
                # inspection in recovery mode, while write-only controls stay
                # disabled rather than trapping the inspection drawer.
                click(bridge, "sidebar.collaboration")
                wait_until(lambda: visible_bounds(bridge, "branch.refresh"),
                           "read-only collaboration drawer", _process, _log_path)

                def branch_count() -> int | None:
                    text = read_item(bridge, "collaboration.branchCount", ["text"]).get("text", "")
                    parts = text.split()
                    return int(parts[-1]) if parts and parts[-1].isdigit() else None

                available_branches = wait_until(lambda: branch_count() or None,
                                                "read-only branch list response",
                                                _process, _log_path)
                require(available_branches > 0,
                        "recovery-mode branches request did not return branch data")
                for action in ("edit.undo", "edit.redo"):
                    control = bounds(bridge, action)
                    require(control.get("visible") is True and control.get("enabled") is False,
                            f"{action} must remain visible but disabled in read-only recovery: {control!r}")
                create_branch = bounds(bridge, "branch.create")
                require(create_branch.get("visible") is True and create_branch.get("enabled") is False,
                        f"branch creation must be disabled in read-only recovery: {create_branch!r}")
                click(bridge, "branch.refresh")

                def settled_collaboration_status() -> str | None:
                    text = read_item(bridge, "collaboration.requestStatus", ["text"]).get("text", "")
                    return None if text == "正在读取工程…" else text or "<settled>"

                settled = wait_until(settled_collaboration_status,
                                     "read-only collaboration refresh",
                                     _process, _log_path)
                require("只读恢复状态" not in settled,
                        f"read-only branch refresh returned a recovery error: {settled!r}")
                require(branch_count() == available_branches,
                        "read-only refresh changed the available branch list")
                revision = str(project_stats(bridge).get("revisionId") or "")
                require(bool(revision), "recovery fixture did not expose a current revision")
                inspect_item = bounds(bridge, f"history.inspect:{revision}")
                require(inspect_item.get("visible") is True and inspect_item.get("enabled") is True,
                        f"current history revision must remain inspectable in recovery mode: {inspect_item!r}")
                click(bridge, f"history.inspect:{revision}")

                def settled_history_inspection() -> dict[str, str] | None:
                    status = read_item(
                        bridge, "collaboration.requestStatus", ["text"]).get("text", "")
                    impact = read_item(bridge, "history.impact", ["text"]).get("text", "")
                    snapshots = read_item(
                        bridge, "collaboration.drawer", ["historySnapshotStatus"]
                    ).get("historySnapshotStatus", "")
                    if status == "正在读取工程…" or not impact or not snapshots.startswith("ready:"):
                        return None
                    return {"status": status, "impact": impact, "snapshots": snapshots}

                history_view = wait_until(settled_history_inspection,
                                         "read-only history diff plus both inspect snapshots",
                                         _process, _log_path)
                require("只读恢复状态" not in history_view["status"],
                        f"read-only history inspection was blocked: {history_view!r}")
                require(history_view["snapshots"] == "ready:2:2",
                        f"both history snapshots must return the expected selector rows: {history_view!r}")
                selector_key = json.dumps(
                    {"entity": "track", "field": "name", "id": "track.external"},
                    separators=(",", ":"), sort_keys=True)
                detail = read_item(
                    bridge, "history.change.detail:" + selector_key, ["text"]).get("text", "")
                require("合成器轨（离线）" in detail and "合成器轨（离线）·快照核对" in detail
                        and "→" in detail,
                        f"history diff did not render the fixture's actual before/after names: {detail!r}")

                # Save As is a real project replacement and must retain all inert
                # device identity/state references without making them executable.
                saved_copy = temp_root / "SavedCopy.divisi"
                click(bridge, "project.menu")
                click(bridge, "project.saveAs")
                wait_until(lambda: bounds(bridge, "source.path").get("visible") is True,
                           "Save As path field", _process, _log_path)
                bridge.request("key", objectName="source.path", key="A", modifiers=["ctrl"])
                bridge.request("key", objectName="source.path", key="Backspace")
                bridge.request("key", objectName="source.path", text=str(saved_copy))
                require(read_item(bridge, "source.path", ["text"]).get("text") == str(saved_copy),
                        "Save As path was not entered through the visible field")
                click(bridge, "source.submit")
                wait_until(lambda: saved_copy.is_dir() and
                           project_stats(bridge).get("projectName") == "冻结可用的缺失设备工程" and
                           project_stats(bridge).get("loading") is False,
                           "Save As clone and project replacement", _process, _log_path, 60.0)
                if not read_item(bridge, "chain.device:device.external", ["checked"]).get("checked"):
                    click(bridge, "chain.device:device.external")
                wait_until(
                    lambda: text_containing(bridge, "device.missingState", "已保留并通过 SHA-256 校验"),
                    "retained state in Save As clone", _process, _log_path)
                require((saved_copy / "assets").is_dir(), "Save As did not preserve managed frozen PCM assets")
                copied_parameter = read_item(
                    bridge, "device.missingParameterValue:gain", ["text"]).get("text", "")
                copied_position = read_item(
                    bridge, "chain.device:device.external", ["index"]).get("index")
                require(copied_parameter == saved_parameter and copied_position == saved_position,
                        "Save As changed the missing instance's saved value or chain position")

                # Navigate to delivery using a real click and require the async
                # preflight to be pinned to the copied project's current head.
                click(bridge, "dock.delivery")
                ready_status = wait_for_validated_readiness(
                    bridge, "validated frozen-only export readiness", _process, _log_path)
                dependencies = read_item(bridge, "delivery.externalDependencies", ["text"]).get("text", "")
                require("合成器轨（离线）" in dependencies and
                        "org.divisi.synthetic.missing-fixture" in dependencies,
                        f"actionable affected track/device list missing: {dependencies!r}")
                save_review_screenshot(bridge, "delivery")
                consent = bounds(bridge, "delivery.externalFrozenConsent")
                require(consent.get("visible") is True and consent.get("enabled") is True,
                        f"valid freeze opt-in should be available after preflight: {consent!r}")
                require(read_item(bridge, "delivery.externalFrozenConsent", ["checked"]).get("checked") is False,
                        "frozen-only export consent must default to off")

                export_parent = temp_root / "exports"
                export_parent.mkdir(mode=0o700)
                set_entry(bridge, "delivery.outputParent", str(export_parent))
                require(bounds(bridge, "delivery.startExport").get("enabled") is True,
                        "export button should be enabled for the explicit refusal test")
                click(bridge, "delivery.startExport")
                error = wait_until(
                    lambda: text_containing_all(bridge, "delivery.error", "device.external", "track.external"),
                    "default export refusal with device+track list", _process, _log_path, 60.0)
                require(not (export_parent / "Delivery").exists(),
                        "default refusal must not publish an export or silently omit a missing device")
                require("device.external" in error and "track.external" in error,
                        f"default refusal is missing actionable IDs: {error!r}")

                click(bridge, "delivery.externalFrozenConsent")
                require(read_item(bridge, "delivery.externalFrozenConsent", ["checked"]).get("checked") is True,
                        "a real click must explicitly opt in to the verified frozen source")
                click(bridge, "delivery.startExport")
                wait_until(
                    lambda: text_containing(bridge, "delivery.status", "导出完成"),
                    "explicit frozen-only export", _process, _log_path, 90.0)
                require((export_parent / "Delivery").is_dir(), "explicit frozen-only export did not publish its synthetic fixture")
                require(read_item(bridge, "delivery.externalFrozenConsent", ["checked"]).get("checked") is False,
                        "external freeze consent must reset after one use")

                # Re-consent, then switch projects through the visible Open
                # dialog. The old pinned consent must not survive the new head.
                click(bridge, "delivery.externalFrozenRefresh")
                wait_for_validated_readiness(
                    bridge, "fresh preflight after one-shot consent use", _process, _log_path)
                click(bridge, "delivery.externalFrozenConsent")
                require(read_item(bridge, "delivery.externalFrozenConsent", ["checked"]).get("checked") is True,
                        "second consent click did not arm the current project")
                open_project_via_ui(bridge, unavailable_project)
                wait_until(lambda: project_named(bridge, "未冻结的缺失设备工程"),
                           "project switch to no-freeze fixture", _process, _log_path, 60.0)
                if not bounds(bridge, "delivery.panel").get("visible"):
                    click(bridge, "dock.delivery")
                wait_until(
                    lambda: text_containing(bridge, "delivery.externalReadinessStatus", "没有当前有效冻结绑定"),
                    "new project preflight refusal", _process, _log_path, 60.0)
                consent_after_switch = read_item(bridge, "delivery.externalFrozenConsent", ["checked"])
                require(consent_after_switch.get("checked") is False,
                        "switching project/head must invalidate and clear prior consent")
                disabled = bounds(bridge, "delivery.externalFrozenConsent")
                require(disabled.get("enabled") is False,
                        f"unavailable freeze option must explain and remain disabled: {disabled!r}")
                click(bridge, "dock.rack")
                if not read_item(bridge, "chain.device:device.external", ["checked"]).get("checked"):
                    click(bridge, "chain.device:device.external")
                missing_state = wait_until(
                    lambda: text_containing(bridge, "device.missingState", "状态数据缺失"),
                    "missing opaque saved-state status", _process, _log_path)
                require("状态数据缺失" in missing_state,
                        f"missing opaque saved-state status was not shown: {missing_state!r}")
            except BaseException as error:
                workflow_error = error
            finally:
                if bridge is not None:
                    try:
                        bridge.close()
                    except OSError:
                        pass
                try:
                    os.killpg(_process.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                try:
                    _process.wait(timeout=6)
                except subprocess.TimeoutExpired:
                    try:
                        os.killpg(_process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    _process.wait(timeout=6)
        log_text = _log_path.read_text(encoding="utf-8", errors="replace")
        log_nonempty = bool(log_text.strip())
        qml_errors = qml_error_lines(log_text)
        returncode_ok = _process.returncode in (0, -signal.SIGTERM, 128 + signal.SIGTERM)
        status = "passed" if workflow_error is None and returncode_ok and log_nonempty and not qml_errors else "failed"
        evidence_path = write_workflow_evidence(artifact_directory, {
            "schema_version": 1,
            "workflow": "tests/workflow/p5_missing.py",
            "status": status,
            "binary_name": binary.name,
            "display": "private Xvfb 2560x1440x24; Qt scale 1.25",
            "fixture": "synthetic missing-device project and frozen PCM; --no-audio",
            "desktop_returncode": _process.returncode,
            "desktop_log": str(_log_path.resolve()),
            "desktop_log_bytes": len(log_text.encode("utf-8")),
            "desktop_log_nonempty": log_nonempty,
            "screenshots": list(_screenshot_paths),
            "coverage": [
                "inert device identity, saved parameters/state, and preserved chain position",
                "collaboration branchCount is nonzero; branch.create is disabled; refresh preserves read-only branch data",
                "edit.undo and edit.redo are visibly disabled; history snapshots report ready:2:2",
                "history diff detail renders 合成器轨（离线） → 合成器轨（离线）·快照核对",
                "Save As preserves missing-device state and managed assets",
                "default export refusal, one-shot frozen-only consent, stale-project consent invalidation",
            ],
            "qml_scan": {
                "status": "clean" if log_nonempty and not qml_errors else "failed",
                "scanner_self_test": "passed",
                "diagnostic_count": len(qml_errors),
                "diagnostics": qml_errors,
            },
            "failure_type": type(workflow_error).__name__ if workflow_error is not None else None,
            "failure": str(workflow_error)[:2000] if workflow_error is not None else None,
        })
        print(f"Desktop log: {_log_path}")
        print(f"Workflow evidence: {evidence_path}")
        if workflow_error is not None:
            if qml_errors:
                raise RuntimeError(
                    f"{workflow_error}\nstrict QML log scan found {len(qml_errors)} diagnostic(s): "
                    f"{qml_errors!r}\nlog: {_log_path}") from workflow_error
            raise workflow_error
        if not returncode_ok:
            raise RuntimeError(f"desktop workflow exited with {_process.returncode}\n{log_text[-12000:]}")
        require(log_nonempty, f"desktop log is empty; refusing to report an unscanned pass: {_log_path}")
        require(not qml_errors,
                f"strict QML log scan found {len(qml_errors)} diagnostic(s): {qml_errors!r}\nlog: {_log_path}")


def main() -> int:
    parser = argparse.ArgumentParser(description="在私有 QHD Xvfb 会话验证缺失插件只读恢复与导出同意。")
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--fixture-cli", required=True, type=Path)
    args = parser.parse_args()
    try:
        test_qml_log_scanner()
    except AssertionError as error:
        print(f"p5_missing: log scanner self-test failed: {error}", file=sys.stderr)
        return 1
    if not args.binary.is_file() or not os.access(args.binary, os.X_OK):
        parser.error(f"desktop executable is not executable: {args.binary}")
    if not args.fixture_cli.is_file() or not os.access(args.fixture_cli, os.X_OK):
        parser.error(f"synthetic fixture CLI is not executable: {args.fixture_cli}")
    try:
        run(args.binary.resolve(), args.fixture_cli.resolve())
    except (AssertionError, OSError, RuntimeError, TimeoutError, subprocess.CalledProcessError, ValueError) as error:
        print(f"p5_missing: {error}", file=sys.stderr)
        return 1
    print("p5_missing: PASS (scanner self-test; inert device, collaboration read-only recovery, state retention, "
          "Save As, default refusal, one-shot consent, stale-project guard; QML log clean)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
