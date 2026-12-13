#!/usr/bin/env python3
"""QHD production acceptance using real QML input, private PipeWire, and the Python SDK.

Run only after Main signals that the joined desktop binary is ready. The optional
phase flag always starts a fresh private desktop and replays only the visible-UI
prerequisites for that target phase; it never restores or mutates UI/model state.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import struct
import subprocess
import sys
import time
import traceback
import wave
from pathlib import Path
from typing import Any, Iterable

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

from acceptance import BINARY as DEFAULT_BINARY, PIPEWIRE_RUNNER, Harness, clean, qn, require  # noqa: E402

_binary_override = os.environ.get("DIVISI_WORKFLOW_BINARY")
if _binary_override:
    _candidate_binary = Path(_binary_override).expanduser()
    if _candidate_binary.is_dir() or (not _candidate_binary.is_file() and _candidate_binary.name != "divisi"):
        _candidate_binary = _candidate_binary / "divisi"
    BINARY = _candidate_binary
else:
    BINARY = DEFAULT_BINARY
BINARY = BINARY.resolve()

MIDI_NODE = "divisi-workflow-midi-source"
MIDI_DURATION_MS = 30_000
MIDI_INTERVAL_MS = 250

# One fresh launch per command. Targeted runs replay only the prerequisites
# needed by that phase; A02 intentionally remains an independent demo-only run.
PHASES: dict[str, tuple[str, ...]] = {
    "all": ("a02", "new", "kit", "synth", "routing", "automation", "audio", "midi", "save"),
    "a02": ("a02",),
    "new": ("new",),
    "new-graph-integrity": ("demo-loop-memory", "new", "new-graph-integrity"),
    "kit": ("new", "kit"),
    "synth": ("new", "synth"),
    "synth-track": ("new", "synth-track"),
    "routing": ("new", "synth-track", "routing"),
    "automation": ("new", "synth-track", "automation"),
    "audio": ("new", "audio"),
    "midi": ("new", "synth-track", "midi"),
    "save": ("new", "kit", "synth-track", "audio", "midi", "save"),
    # Focused lifecycle probes stay separate from the normal real-PipeWire smoke
    # so their edge-case failures cannot make its take capture flaky.
    "record-stopped": ("new", "synth-track", "record-stopped"),
    "take-switch": ("new", "synth-track", "take-switch"),
    "take-disconnect": ("new", "synth-track", "take-disconnect"),
    # Deferred until the next integrated build; the current binary predates these QML IDs.
    "keyboard-audition": ("new", "kit", "synth-track", "keyboard-audition"),
}

# The shell wrapper owns the same private D-Bus/PipeWire runtime for both the
# desktop and optional MIDI source. The source starts only after the harness has
# made the signal file following real UI setup; no global audio/MIDI device is
# opened, and app exit tears down the source and private runtime.
PRIVATE_DESKTOP = r"""
set -euo pipefail
app=$1
gateway=$2
debug=$3
screen=$4
start_flag=$5
sender=$6
sender_log=$7
duration_ms=$8
stop_flag=$9
stop_ack_flag=${10}
focus_info_file=${11}
xvfb-run -a -s "-screen 0 $screen" bash -c '
focus_info=$1
app=$2
gateway=$3
debug=$4
printf "%s\\n%s\\n%s\\n" "$DISPLAY" "${XAUTHORITY:-}" "$$" >"$focus_info"
chmod 600 "$focus_info"
exec "$app" --demo --socket "$gateway" --debug-socket "$debug"
' workflow-private-app "$focus_info_file" "$app" "$gateway" "$debug" &
app_pid=$!
midi_pid=""
cleanup() {
    status=$?
    trap - EXIT INT TERM
    if [[ -n "$midi_pid" ]]; then
        kill -TERM "$midi_pid" 2>/dev/null || true
        wait "$midi_pid" 2>/dev/null || true
    fi
    if kill -0 "$app_pid" 2>/dev/null; then
        kill -TERM "$app_pid" 2>/dev/null || true
        wait "$app_pid" 2>/dev/null || true
    fi
    exit "$status"
}
trap cleanup EXIT INT TERM
while [[ ! -e "$start_flag" ]]; do
    if ! kill -0 "$app_pid" 2>/dev/null; then
        if wait "$app_pid"; then exit 0; else exit $?; fi
    fi
    sleep 0.1
done
"$sender" --node-name divisi-workflow-midi-source --duration-ms "$duration_ms" \
    --interval-ms 250 >"$sender_log" 2>&1 &
midi_pid=$!
while [[ -n "$midi_pid" ]]; do
    if [[ -e "$stop_flag" ]]; then
        kill -TERM "$midi_pid" 2>/dev/null || true
        wait "$midi_pid" 2>/dev/null || true
        midi_pid=""
        printf 'stopped by private QA signal\n' >"$stop_ack_flag"
        chmod 600 "$stop_ack_flag"
        break
    fi
    if ! kill -0 "$midi_pid" 2>/dev/null; then
        wait "$midi_pid" 2>/dev/null || true
        midi_pid=""
        break
    fi
    if ! kill -0 "$app_pid" 2>/dev/null; then
        break
    fi
    sleep 0.05
done
wait "$app_pid"
"""


def children(node: dict[str, Any]) -> Iterable[dict[str, Any]]:
    for child in node.get("children", []):
        if isinstance(child, dict):
            yield child
            yield from children(child)


def tree_nodes(tree: dict[str, Any]) -> list[dict[str, Any]]:
    root = tree.get("tree", {})
    return [root, *children(root)] if isinstance(root, dict) else []


def bounds(node: dict[str, Any]) -> dict[str, float]:
    value = node.get("bounds", {})
    return {key: float(value.get(key, 0.0)) for key in ("x", "y", "width", "height")}


def point_time(value: Any) -> float:
    return qn(value)


def find_device(project: dict[str, Any], kind: str) -> dict[str, Any]:
    device = next((item for item in project.get("devices", []) if item.get("kind") == kind), None)
    require(device is not None, f"工程中没有 {kind} 设备")
    return device


def find_owner(project: dict[str, Any], device_id: str) -> dict[str, Any]:
    track = next((item for item in project.get("tracks", [])
                  if device_id in item.get("device_ids", [])), None)
    require(track is not None, f"设备 {device_id} 没有所属轨道")
    return track


def project_counts(project: dict[str, Any]) -> dict[str, int]:
    return {
        key: len(project.get(key, []))
        for key in ("tracks", "devices", "patterns", "clips", "assets", "automation", "modulations")
    }


def project_digest(project: dict[str, Any]) -> str:
    payload = json.dumps(clean(project), ensure_ascii=False, sort_keys=True,
                         separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(payload).hexdigest()

def project_content_digest(project: dict[str, Any]) -> str:
    content = clean(project)
    if isinstance(content, dict):
        content = dict(content)
        content.pop("revision_id", None)
        content.pop("parent_revision_id", None)
    payload = json.dumps(content, ensure_ascii=False, sort_keys=True,
                         separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(payload).hexdigest()

def is_disconnected_incomplete_take(take: dict[str, Any]) -> bool:
    reason = " ".join(str(take.get(key, "")) for key in
                      ("reason", "loss_reason", "termination_reason")).lower()
    disconnected = (take.get("source_terminal") is True or "断开" in reason or
                    "disconnected" in reason or "source terminated" in reason)
    partial = (take.get("partial") is True or take.get("interrupted") is True or
               take.get("source_terminal") is True)
    return take.get("status") == "incomplete" and partial and disconnected


class ProductionHarness(Harness):
    def __init__(self, *, phase: str, midi_sender: Path, midi_duration_ms: int) -> None:
        super().__init__()
        self.evidence["binary"] = str(BINARY)
        self.out.chmod(0o700)
        self.log_path.chmod(0o600)
        self.evidence["harness"] = "tests/workflow/production.py"
        self.evidence["suite"] = "QHD black-box production UI + Python SDK"
        self.evidence["requested_phase"] = phase
        self.evidence["phases"] = list(PHASES[phase])
        self.evidence["midi_source"] = {
            "node_name": MIDI_NODE,
            "sender": str(midi_sender),
            "duration_ms": midi_duration_ms,
            "interval_ms": MIDI_INTERVAL_MS,
            "transport": "tests/pipewire/run-private.sh private graph shared with desktop",
        }
        self.midi_sender = midi_sender
        self.midi_duration_ms = midi_duration_ms
        self.midi_start_flag = self.out / "private" / "midi.start"
        self.midi_stop_flag = self.out / "private" / "midi.stop"
        self.midi_stop_ack_flag = self.out / "private" / "midi.stop-ack"
        self.xvfb_focus_info_file = self.out / "private" / "xvfb-focus-info.txt"
        self.midi_sender_log = self.out / "midi-sender.log"
        self.fixture_path = self.out / "private" / "fixture-44100.wav"
        self.fixture_hash = ""
        self.fixture_frames = 44_100
        self.saved_project_path = self.out / "private" / "home" / "Documents" / "workflow-saved.divisi"
        self.take_copy_path = self.private / "home" / "Documents" / "workflow-take-switch-copy.divisi"
        self.loop_demo_copy_path = self.private / "home" / "Documents" / "workflow-loop-demo.divisi"
        self.loop_demo_copy_summary: dict[str, Any] | None = None
        self.new_graph_adoptions_before = 0
        self.evidence["preflight_risks"] = [
            "project.new 的确认 Popup 及其取消/继续 Pad 没有 objectName；脚本通过 DebugBridge 树读取屏幕实际 bounds，再对居中确认框最右侧底部 Pad 发送真实点击，并以 project.id 改变作验收。",
            "RoutingPanel 和 AutomationPanel 的部分 Pad/RoutePicker 没有唯一 objectName；脚本依据真实 QML 树中的 bounds 与组件公开布局尺寸点击，任何目标或模型不匹配都会失败并保留树/截图。",
            "Gateway inspect 不公开主机内存中的 MIDI take 数组；停止录音后以真实可见的 performance.take.accept.<id> 控件证明可提交非空 Take，再用 SDK project 检查提交音符及 Undo。",
        ]
        self.flush()

    def flush(self) -> None:
        super().flush()
        if self.evidence_path.exists():
            self.evidence_path.chmod(0o600)

    def capture(self, name: str) -> dict[str, Any]:
        result = super().capture(name)
        Path(result["file"]).chmod(0o600)
        return result

    def write_json(self, name: str, value: Any) -> dict[str, Any]:
        path = self.out / name
        payload = json.dumps(clean(value), ensure_ascii=False, indent=2) + "\n"
        path.write_text(payload, encoding="utf-8")
        path.chmod(0o600)
        return {"file": str(path), "bytes": path.stat().st_size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}

    def snapshot(self, label: str) -> tuple[dict[str, Any], dict[str, Any], dict[str, Any]]:
        require(self.client is not None, "Python SDK 未连接")
        summary = self.sdk_summary(self.client, branch="main")
        project = self.sdk_project(self.client, branch="main", revision=str(summary.get("revision", "")))
        file_record = self.write_json(f"inspect-{label}.json", project)
        result = {
            "revision": summary.get("revision"),
            "project_id": project.get("id"),
            "project_name": project.get("name"),
            "sample_rate": project.get("sample_rate"),
            "counts": project_counts(project),
            "sha256": project_digest(project),
            "snapshot": file_record,
        }
        return summary, project, result
    def read_project(self) -> dict[str, Any]:
        require(self.client is not None, "Python SDK 未连接")
        return self.sdk_project(self.client, branch="main")


    def start_desktop(self) -> None:
        require(BINARY.is_file() and os.access(BINARY, os.X_OK),
                f"集成桌面尚未就绪：{BINARY}（仅在 Main 明确确认 joinafter build ready 后运行）")
        self.private.mkdir(mode=0o700)
        home = self.private / "home"
        xdg = self.private / "xdg"
        for directory in (home, xdg, xdg / "config", xdg / "data", xdg / "cache",
                          xdg / "state", self.gateway_dir):
            directory.mkdir(mode=0o700, parents=True, exist_ok=True)
            directory.chmod(0o700)
        self.saved_project_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.saved_project_path.parent.chmod(0o700)
        self.midi_sender_log.touch(mode=0o600)
        self.midi_sender_log.chmod(0o600)
        for flag in (self.midi_start_flag, self.midi_stop_flag,
                     self.midi_stop_ack_flag, self.xvfb_focus_info_file):
            if flag.exists():
                flag.unlink()

        env = os.environ.copy()
        env.update({
            "QT_QPA_PLATFORM": "xcb",
            "QSG_RHI_BACKEND": "opengl",
            "LIBGL_ALWAYS_SOFTWARE": "1",
            "QT_SCALE_FACTOR": "1",
            "DIVISI_DEV_BRIDGE": "1",
            "PYTHONPATH": str(ROOT / "python"),
        })
        env.pop("QT_QUICK_BACKEND", None)
        env.pop("WAYLAND_DISPLAY", None)
        command = [
            str(PIPEWIRE_RUNNER), "env",
            f"HOME={home}",
            f"XDG_CONFIG_HOME={xdg / 'config'}",
            f"XDG_DATA_HOME={xdg / 'data'}",
            f"XDG_CACHE_HOME={xdg / 'cache'}",
            f"XDG_STATE_HOME={xdg / 'state'}",
            "bash", "-c", PRIVATE_DESKTOP, "workflow-private-desktop",
            str(BINARY), str(self.gateway_dir), str(self.debug_socket), self.xvfb_screen,
            str(self.midi_start_flag), str(self.midi_sender), str(self.midi_sender_log),
            str(self.midi_duration_ms),
            str(self.midi_stop_flag), str(self.midi_stop_ack_flag),
            str(self.xvfb_focus_info_file),
        ]
        self.evidence["launch"] = {
            "command": command,
            "home": str(home),
            "xdg_root": str(xdg),
            "display": self.xvfb_screen,
            "midi_starts_on_signal": str(self.midi_start_flag),
            "midi_stop_signal": str(self.midi_stop_flag),
            "midi_stop_acknowledgement": str(self.midi_stop_ack_flag),
            "xvfb_focus_descriptor": str(self.xvfb_focus_info_file),
        }
        self.flush()
        self.proc = subprocess.Popen(command, cwd=ROOT, env=env, stdout=self.log_file,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.bridge = self.connect_bridge(timeout=45)
        from divisi.sdk import DivisiClient, DivisiError
        self.client = DivisiClient(str(self.gateway_socket), client_identity="workflow-production",
                                   capabilities={"audio": True, "image": True}, timeout=90)
        started = time.monotonic()
        deadline = started + 45
        attempts = 0
        last_error: BaseException | None = None
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"桌面在 Gateway 就绪前退出 ({self.proc.returncode}); 请查看 {self.log_path}")
            attempts += 1
            try:
                self.client.connect()
                break
            except (OSError, DivisiError) as error:
                last_error = error
                time.sleep(0.1)
        else:
            raise TimeoutError(f"Gateway 未就绪：{last_error}")
        self.record("gateway_connected_after_startup", {
            "socket": str(self.gateway_socket), "attempts": attempts,
            "wait_ms": round((time.monotonic() - started) * 1000),
            "session_id": self.client.session_id,
        })
        summary: dict[str, Any] = {}
        last_error_text = ""
        deadline = time.monotonic() + 45
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"桌面退出 ({self.proc.returncode}); 请查看 {self.log_path}")
            try:
                summary = self.sdk_summary(self.client)
                if summary.get("id"):
                    break
            except Exception as error:
                last_error_text = str(error)
                time.sleep(0.2)
        else:
            raise TimeoutError(f"示例工程未能通过 Gateway inspect：{last_error_text}")

        def demo_visible() -> bool:
            state = self.stats().get("project", {})
            if state.get("loading") is not False or state.get("projectName") != summary.get("name"):
                return False
            names = ("transport.play", "transport.loop", "track:demo.chord_bus")
            bounds_now = [self.dbg("bounds", objectName=name) for name in names]
            return all(item.get("visible") is True and item.get("enabled") is True
                       for item in bounds_now)

        self.wait_for("demo and QHD transport controls visible", demo_visible, timeout=45)
        self.record("launch_demo_private_services", {
            "pid": self.proc.pid,
            "gateway_socket": str(self.gateway_socket),
            "debug_socket": str(self.debug_socket),
            "project_summary": summary,
        })

    def project_now(self, *, label: str) -> tuple[dict[str, Any], dict[str, Any]]:
        summary, project, evidence = self.snapshot(label)
        self.record("sdk_inspect:" + label, evidence)
        return summary, project

    def read(self, name: str, *properties: str) -> dict[str, Any]:
        return self.dbg("read", objectName=name, properties=list(properties)).get("values", {})

    def click(self, name: str, **local: float) -> dict[str, Any]:
        item = self.wait_for(f"visible and enabled GUI item {name}", lambda: self.dbg("bounds", objectName=name))
        require(item.get("visible") is True and item.get("enabled") is True,
                f"真实 GUI 控件不可见或未启用：{name}: {item!r}")
        return self.dbg("click", objectName=name, **local)

    def click_window(self, x: float, y: float, *, evidence: str) -> dict[str, Any]:
        require(math.isfinite(x) and math.isfinite(y), f"无效实测点击坐标：{x}, {y}")
        result = self.dbg("click", windowX=x, windowY=y)
        self.record("real_click_at:" + evidence, {"windowX": x, "windowY": y, "result": result})
        return result

    def read_tree(self, *, name: str, root: str | None = None, max_depth: int = 14) -> dict[str, Any]:
        params: dict[str, Any] = {"maxDepth": max_depth}
        if root:
            params["root"] = root
        tree = self.dbg("tree", **params)
        self.write_json(name, tree)
        return tree

    def trigger_project_action(self, action: str) -> None:
        self.click("project.menu")
        action_name = "project." + action
        self.wait_for(f"project menu action {action}", lambda: (
            item if (item := self.dbg("bounds", objectName=action_name)).get("visible") is True
            and item.get("enabled") is True else None))
        self.click(action_name)

    def confirm_new_project(self, previous_project_id: str) -> dict[str, Any]:
        initial_engine = self.dbg("stats").get("engine", {})
        self.new_graph_adoptions_before = int(
            initial_engine.get("counters", {}).get("graph_adoptions", 0))
        self.trigger_project_action("new")
        tree = self.read_tree(name="new-confirm-tree.json", max_depth=16)
        nodes = [node for node in tree_nodes(tree)
                 if "PopupItem" in str(node.get("type", "")) and node.get("visible") is True]
        screen_width, screen_height = (int(part) for part in self.xvfb_screen.split("x")[:2])
        popups = []
        for node in nodes:
            box = bounds(node)
            if 250 <= box["width"] <= 700 and 100 <= box["height"] <= 350:
                if abs(box["x"] + box["width"] / 2 - screen_width / 2) < screen_width * 0.2 and \
                        abs(box["y"] + box["height"] / 2 - screen_height / 2) < screen_height * 0.2:
                    popups.append((node, box))
        require(len(popups) == 1,
                f"新建确认框没有唯一可测量的居中 Popup；请保留树证据并修复显式 UI 命名/布局：{[(n.get('type'), b) for n, b in popups]!r}")
        popup, popup_box = popups[0]
        buttons = []
        for node in children(popup):
            box = bounds(node)
            center_x = box["x"] + box["width"] / 2
            center_y = box["y"] + box["height"] / 2
            inside_bottom = center_y >= popup_box["y"] + popup_box["height"] * 0.58
            inside_right = center_x >= popup_box["x"] + popup_box["width"] * 0.50
            if (node.get("visible") is True and node.get("enabled") is True and
                    34 <= box["width"] <= 120 and 20 <= box["height"] <= 54 and
                    inside_bottom and inside_right):
                buttons.append((node, box))
        require(buttons,
                f"新建确认 Popup 底部右侧没有可区分的真实 Pad；请保留截图/树，避免误点：{popup!r}")
        button, button_box = max(buttons, key=lambda item: item[1]["x"] + item[1]["width"] / 2)
        self.capture("new-01-confirm-popup-before-continue")
        click_record = {
            "popup": {"type": popup.get("type"), "bounds": popup_box},
            "unnamed_button": {"type": button.get("type"), "bounds": button_box},
            "selector": "rightmost enabled 34–120px Pad/MouseArea in lower half of measured centered confirmation Popup",
            "tree_file": str(self.out / "new-confirm-tree.json"),
        }
        self.click_window(button_box["x"] + button_box["width"] / 2,
                          button_box["y"] + button_box["height"] / 2,
                          evidence="new-project-confirm-continue")

        def changed() -> bool:
            require(self.client is not None, "Python SDK 未连接")
            return self.sdk_summary(self.client, branch="main").get("id") != previous_project_id
        self.wait_for("New Project confirmation created a different project through the GUI", changed, timeout=35)
        summary, project, evidence = self.snapshot("new-master-only")
        tracks = project.get("tracks", [])
        require(len(tracks) == 1 and tracks[0].get("kind") == "master",
                f"新建工程并非仅含 Master 轨道：{[(t.get('id'), t.get('kind')) for t in tracks]!r}")
        for key in ("devices", "patterns", "clips", "assets", "automation", "modulations"):
            require(not project.get(key), f"Master-only 新工程意外包含 {key}: {len(project.get(key, []))}")
        self.record("gui_new_master_only_project", {
            **click_record,
            "old_project_id": previous_project_id,
            "new_project_id": project.get("id"),
            "project_revision": summary.get("revision"),
            "counts": project_counts(project),
            "snapshot": evidence["snapshot"],
        })
        self.capture("new-02-master-only-project")
        return project

    def verify_demo_loop_memory(self) -> None:
        initial = self.transport()
        if initial.get("playing") is True:
            self.click("transport.play")
            initial = self.wait_for("pause demo before loop-memory test with real Play control", lambda: (
                state if (state := self.transport()).get("playing") is False else None))
        require(initial.get("playing") is False and initial.get("loopEnabled") is True and
                math.isclose(float(initial.get("loopStartQuarterNotes", -1)), 64.0, abs_tol=1e-9) and
                math.isclose(float(initial.get("loopEndQuarterNotes", -1)), 96.0, abs_tol=1e-9),
                f"demo 启动 loop 应为 on 且选区 [17,25)：{initial!r}")
        demo_summary = self.sdk_summary(self.client, branch="main")
        self.capture("loop-memory-01-demo-loop-on-before-toggle")

        self.click("transport.loop")
        demo_off = self.wait_for("demo loop toggled off through visible transport control", lambda: (
            state if (state := self.transport()).get("loopEnabled") is False else None))
        require(math.isclose(float(demo_off.get("loopStartQuarterNotes", -1)), 64.0, abs_tol=1e-9) and
                math.isclose(float(demo_off.get("loopEndQuarterNotes", -1)), 96.0, abs_tol=1e-9),
                f"demo loop off 后丢失 [17,25) 选区记忆：{demo_off!r}")
        self.click("transport.loop")
        demo_on = self.wait_for("demo loop toggled on again through visible transport control", lambda: (
            state if (state := self.transport()).get("loopEnabled") is True else None))
        require(math.isclose(float(demo_on.get("loopStartQuarterNotes", -1)), 64.0, abs_tol=1e-9) and
                math.isclose(float(demo_on.get("loopEndQuarterNotes", -1)), 96.0, abs_tol=1e-9) and
                abs(float(demo_on.get("playheadQuarterNotes", -1)) -
                    float(initial.get("playheadQuarterNotes", 0))) < 1e-9,
                f"demo loop on 后没有恢复 [17,25) 或暂停播放头被移动：{demo_on!r}")

        saved = self.save_as_copy_via_gui(self.loop_demo_copy_path)
        require(saved.get("id") == demo_summary.get("id"),
                f"保存 demo 内容副本时工程身份意外变化：{demo_summary!r} -> {saved!r}")
        saved_transport = self.transport()
        require(saved_transport.get("playing") is False and saved_transport.get("loopEnabled") is True and
                math.isclose(float(saved_transport.get("loopStartQuarterNotes", -1)), 64.0, abs_tol=1e-9) and
                math.isclose(float(saved_transport.get("loopEndQuarterNotes", -1)), 96.0, abs_tol=1e-9) and
                abs(float(saved_transport.get("playheadQuarterNotes", -1)) -
                    float(demo_on.get("playheadQuarterNotes", 0))) < 1e-9,
                f"同内容 Save As 未保留 demo loop/transport：{saved_transport!r}")
        self.loop_demo_copy_summary = saved
        _, saved_project, saved_meta = self.snapshot("loop-demo-saved-copy")
        self.record("gui_demo_loop_toggle_and_same_content_save_as_preserve_range", {
            "demo_before": initial, "demo_after_toggle_off": demo_off, "demo_after_toggle_on": demo_on,
            "demo_after_save_as": saved_transport, "source_project_id": demo_summary.get("id"),
            "saved_project_id": saved.get("id"), "saved_project_revision": saved_meta.get("revision"),
            "saved_project_path": str(self.loop_demo_copy_path),
            "saved_project_counts": project_counts(saved_project),
        })
        self.capture("loop-memory-02-demo-loop-preserved-through-save-as")

    def verify_new_project_graph_integrity(self) -> None:
        require(self.client is not None, "Python SDK 未连接")
        summary, project, snapshot = self.snapshot("new-graph-integrity")
        expected_revision = str(summary.get("revision", ""))
        expected_project_id = str(project.get("id", ""))
        require(expected_project_id and expected_revision,
                f"New Project snapshot omitted identity/revision: {snapshot!r}")

        def adopted() -> dict[str, Any] | None:
            debug = self.dbg("stats")
            controller = debug.get("controller", {})
            host_project = controller.get("project", {})
            engine = debug.get("engine", {})
            counters = engine.get("counters", {})
            if (host_project.get("loading") is False and
                    engine.get("graph_compiling") is False and
                    not engine.get("graph_error") and
                    engine.get("active_revision") == expected_revision == host_project.get("revisionId") and
                    engine.get("active_branch") == host_project.get("branchName") and
                    int(counters.get("graph_adoptions", 0)) > self.new_graph_adoptions_before):
                return {"controller": controller, "engine": engine}
            return None

        adopted_state = self.wait_for("New Project live graph adopted the current main revision", adopted, timeout=30)
        current_project = self.read_project()
        tracks = current_project.get("tracks", [])
        expected_track_ids = {str(track.get("id")) for track in tracks}
        meter_map = adopted_state.get("controller", {}).get("meters", {}).get("trackPeaks", {})
        meter_keys = set(meter_map) if isinstance(meter_map, dict) else set()
        demo_meter_keys = sorted(key for key in meter_keys if str(key).startswith("demo."))
        foreign_meter_keys = sorted(key for key in meter_keys if key not in expected_track_ids)
        transport = adopted_state.get("controller", {}).get("transport", {})
        position = self.read("transport.position", "value", "display")
        require(len(tracks) == 1 and tracks[0].get("kind") == "master",
                f"图采用后工程不再是单 Master：{[(t.get('id'), t.get('kind')) for t in tracks]!r}")
        require(not demo_meter_keys and not foreign_meter_keys,
                f"新工程图的 trackPeaks 泄漏旧 demo/未知轨道：demo={demo_meter_keys!r}, foreign={foreign_meter_keys!r}, meters={meter_map!r}")
        require(abs(float(transport.get("playheadQuarterNotes", -1))) < 1e-9 and
                math.isclose(float(position.get("value", 0)), 1.0, abs_tol=1e-9) and
                str(position.get("display", "")).startswith("001"),
                f"新工程图采用后播放头没有回到第 1 小节：transport={transport!r}, position={position!r}")
        default_start = float(transport.get("loopStartQuarterNotes", -1))
        default_end = float(transport.get("loopEndQuarterNotes", -1))
        require(transport.get("playing") is False and transport.get("loopEnabled") is False and
                math.isclose(default_start, 0.0, abs_tol=1e-9) and
                math.isclose(default_end, 16.0, abs_tol=1e-9),
                f"New Project 应从第 1 小节开始、loop 关闭且记住 [1,5)：{transport!r}")
        self.capture("new-03-graph-adopted-no-demo-meter-bar-one")

        self.click("transport.loop")
        new_loop_on = self.wait_for("new-project loop toggled on through real transport control", lambda: (
            state if (state := self.transport()).get("loopEnabled") is True else None))
        require(math.isclose(float(new_loop_on.get("loopStartQuarterNotes", -1)), 0.0, abs_tol=1e-9) and
                math.isclose(float(new_loop_on.get("loopEndQuarterNotes", -1)), 16.0, abs_tol=1e-9),
                f"新工程 loop on 没有恢复安全默认 [1,5)：{new_loop_on!r}")
        self.click("transport.loop")
        new_loop_off = self.wait_for("new-project loop toggled off through real transport control", lambda: (
            state if (state := self.transport()).get("loopEnabled") is False else None))
        new_position = self.read("transport.position", "value", "display")
        require(math.isclose(float(new_loop_off.get("loopStartQuarterNotes", -1)), 0.0, abs_tol=1e-9) and
                math.isclose(float(new_loop_off.get("loopEndQuarterNotes", -1)), 16.0, abs_tol=1e-9) and
                abs(float(new_loop_off.get("playheadQuarterNotes", -1))) < 1e-9 and
                math.isclose(float(new_position.get("value", 0)), 1.0, abs_tol=1e-9),
                f"新工程 loop off 后未保留 [1,5)/第 1 小节：transport={new_loop_off!r}, position={new_position!r}")

        require(self.loop_demo_copy_summary is not None,
                "普通 Open 回归缺少真实 GUI 保存的 demo 副本")
        demo_id = str(self.loop_demo_copy_summary.get("id", ""))
        require(demo_id and demo_id != expected_project_id,
                f"普通 Open 应切换到另一工程身份：new={expected_project_id!r}, demo={demo_id!r}")
        open_graph_baseline = int(self.dbg("stats").get("engine", {}).get("counters", {}).get("graph_adoptions", 0))
        self.trigger_project_action("open")
        self.wait_for("ordinary Open path field visible for a different saved project", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(self.loop_demo_copy_path))
        typed_open = self.read("source.path", "text")
        require(typed_open.get("text") == str(self.loop_demo_copy_path),
                f"普通 Open 的不同工程路径输入错误：{typed_open!r}")
        self.click("source.submit")

        def different_project_adopted() -> dict[str, Any] | None:
            current_summary = self.sdk_summary(self.client, branch="main")
            debug = self.dbg("stats")
            controller = debug.get("controller", {})
            host_project = controller.get("project", {})
            engine = debug.get("engine", {})
            counters = engine.get("counters", {})
            if (current_summary.get("id") == demo_id and host_project.get("loading") is False and
                    engine.get("graph_compiling") is False and not engine.get("graph_error") and
                    engine.get("active_revision") == current_summary.get("revision") == host_project.get("revisionId") and
                    int(counters.get("graph_adoptions", 0)) > open_graph_baseline):
                return {"summary": current_summary, "controller": controller, "engine": engine}
            return None

        opened = self.wait_for("ordinary Open switched to and adopted the other saved project",
                               different_project_adopted, timeout=45)

        def opened_at_bar_one() -> dict[str, Any] | None:
            state = self.transport()
            entry = self.read("transport.position", "value", "display")
            if (state.get("playing") is False and state.get("loopEnabled") is False and
                    math.isclose(float(state.get("loopStartQuarterNotes", -1)), 0.0, abs_tol=1e-9) and
                    math.isclose(float(state.get("loopEndQuarterNotes", -1)), 16.0, abs_tol=1e-9) and
                    abs(float(state.get("playheadQuarterNotes", -1))) < 1e-9 and
                    math.isclose(float(entry.get("value", 0)), 1.0, abs_tol=1e-9) and
                    str(entry.get("display", "")).startswith("001")):
                return {"transport": state, "position": entry}
            return None

        opened_transport = self.wait_for(
            "ordinary different-project Open stops at bar 1 with loop off and safe [1,5) remembered",
            opened_at_bar_one, timeout=20)
        self.record("new_and_ordinary_open_reset_transport_without_demo_meter_leaks", {
            "new_project_id": expected_project_id, "new_revision": expected_revision,
            "graph_adoptions_before_new": self.new_graph_adoptions_before,
            "engine_after_new_adoption": adopted_state.get("engine", {}),
            "new_track_ids": sorted(expected_track_ids), "new_meters_after_adoption": meter_map,
            "demo_meter_keys": demo_meter_keys, "foreign_meter_keys": foreign_meter_keys,
            "new_transport_after_adoption": transport, "new_position": position,
            "new_loop_after_toggle_on": new_loop_on, "new_loop_after_toggle_off": new_loop_off,
            "new_position_after_toggle": new_position, "new_project_snapshot": snapshot["snapshot"],
            "ordinary_open_saved_path": str(self.loop_demo_copy_path),
            "ordinary_open_adoption": opened, "ordinary_open_transport_at_bar_one": opened_transport,
        })
        self.capture("new-04-ordinary-open-resets-to-bar-one-loop-off")
    def make_synth_track(self) -> tuple[dict[str, Any], dict[str, Any]]:
        self.click("workspace.arrange")
        self.click("tracks.add")
        self.click("tracks.create:synth")

        def ready() -> bool:
            return any(item.get("kind") == "synth" for item in self.read_project().get("devices", []))

        self.wait_for("轨道菜单真实点击创建了 Synth 设备", ready, timeout=30)
        _, project, evidence = self.snapshot("synth-track-created")
        device = find_device(project, "synth")
        track = find_owner(project, str(device["id"]))
        track_name = "track:" + str(track["id"])
        row = self.wait_for("synth track row visible", lambda: self.dbg("bounds", objectName=track_name))
        row_width, row_height = float(row.get("width", 0)), float(row.get("height", 0))
        require(row_width > 0 and row_height > 0, f"合成器轨道行 bounds 无效：{row!r}")
        # The row number is the real select control; a click in the volume field
        # (row center) would edit volume instead of selecting this track.
        self.click(track_name, x=min(19.0, row_width * 0.06), y=row_height / 2)
        current = self.wait_for("synth row selected by real number-area click", lambda: (
            item if (item := self.read(track_name, "current")).get("current") is True else None))
        self.click("workspace.rack")
        chain_name = "chain.device:" + str(device["id"])
        self.wait_for("new Synth device selectable in Rack", lambda: self.dbg("bounds", objectName=chain_name))
        self.click(chain_name)
        self.record("gui_create_select_synth", {
            "device_id": device["id"], "track_id": track["id"], "track_selection": current,
            "counts": project_counts(project), "snapshot": evidence["snapshot"],
        })
        self.capture("synth-01-created-and-selected")
        return project, device

    def edit_entry(self, name: str, value: str) -> None:
        self.click(name)
        self.dbg("key", objectName=name + ".input", text=value)
        self.dbg("key", objectName=name + ".input", key="Enter")

    def parameter_value(self, project: dict[str, Any], device_id: str, key: str) -> float:
        device = next((item for item in project.get("devices", []) if item.get("id") == device_id), None)
        require(device is not None, f"没有设备 {device_id}")
        value = device.get("parameters", {}).get(key)
        require(isinstance(value, (int, float)), f"{device_id}/{key} 不是数值参数：{value!r}")
        return float(value)

    def synth_and_preset(self) -> None:
        _, device = self.make_synth_track()
        device_id = str(device["id"])
        parameter = "osc1_level"
        entry = f"dialValue:{device_id}/{parameter}"
        self.wait_for("Synth 声部电平的真实参数输入控件可见", lambda: (
            item if (item := self.dbg("bounds", objectName=entry)).get("visible") is True
            and item.get("enabled") is True else None))
        _, before, before_meta = self.snapshot("synth-before-parameter")
        original = self.parameter_value(before, device_id, parameter)
        require(original != 0.8, f"Synth 参数基线意外等于测试值：{original}")
        self.edit_entry(entry, "0.8")

        def changed_to_08() -> bool:
            current = self.read_project()
            return math.isclose(self.parameter_value(current, device_id, parameter), 0.8, abs_tol=1e-9)

        self.wait_for("真实参数输入提交到工程", changed_to_08)
        _, edited, edit_meta = self.snapshot("synth-parameter-edited")
        require(edit_meta["revision"] != before_meta["revision"], "参数编辑没有生成新 revision")
        self.capture("synth-02-parameter-edited")
        self.click("edit.undo")

        def restored() -> bool:
            current = self.read_project()
            return math.isclose(self.parameter_value(current, device_id, parameter), original, abs_tol=1e-9)

        self.wait_for("GUI Undo 撤销单次 Synth 参数编辑", restored)
        _, after_undo, undo_meta = self.snapshot("synth-parameter-undo")
        self.record("gui_parameter_change_and_single_undo", {
            "device_id": device_id, "parameter": parameter,
            "before": original, "edited": self.parameter_value(edited, device_id, parameter),
            "restored": self.parameter_value(after_undo, device_id, parameter),
            "revision_before": before_meta["revision"], "revision_after_edit": edit_meta["revision"],
            "revision_after_undo": undo_meta["revision"],
        })
        self.capture("synth-03-parameter-undo")

        self.edit_entry(entry, "0.75")
        self.wait_for("second real Synth parameter edit committed", lambda: (
            project if math.isclose(self.parameter_value(
                (project := self.sdk_project(self.client, branch="main")), device_id, parameter),
                0.75, abs_tol=1e-9) else None))
        preset_name = "Workflow " + self.run_id[-8:]
        shelf_trigger_bounds = self.dbg("bounds", objectName="chain.presets")
        shelf_click = self.click("chain.presets")

        def shelf_debug() -> dict[str, Any]:
            result: dict[str, Any] = {"trigger_bounds": shelf_trigger_bounds, "click": shelf_click}
            for name in ("chain.presets", "preset.name", "preset.save", "preset.browser", "preset.showAll"):
                try:
                    result[name] = self.dbg("bounds", objectName=name)
                except Exception as error:
                    result[name] = {"error": str(error)}
            return result

        self.record("preset_shelf_after_real_chain_button_click", shelf_debug())
        self.capture("synth-03b-preset-shelf-after-click")
        try:
            self.wait_for("named Preset Shelf open through its visible entry field", lambda: (
                item if (item := self.dbg("bounds", objectName="preset.name")).get("visible") is True
                and item.get("enabled") is True else None))
        except Exception as error:
            self.record("preset_shelf_open_failure_diagnostics", {
                "error": str(error), "live_controls": shelf_debug(),
                "status_text": self.read("status.message", "text"),
            })
            self.capture("synth-preset-shelf-open-failure")
            raise
        self.click("preset.name")
        self.dbg("key", objectName="preset.name", text=preset_name)
        self.click("preset.save")
        row_index = 4  # Four built-in synth patches precede this fresh private-QSettings entry.
        saved_row = self.wait_for("named personal preset row 4 appears in the fresh private settings", lambda: (
            item if (item := self.dbg("bounds", objectName=f"preset.row.{row_index}")).get("visible") is True
            and item.get("enabled") is True else None))
        selected_row = self.read(f"preset.row.{row_index}", "selected")
        require(selected_row.get("selected") is True,
                f"保存命名预设后没有选中其新个人行：{selected_row!r}")
        self.record("gui_save_named_preset", {
            "name": preset_name, "row_index": row_index, "selected_row": selected_row,
            "row_bounds": saved_row.get("bounds"),
            "local_private_settings": str(self.private / "xdg" / "config"),
        })
        self.capture("synth-04-named-preset-saved")
        self.click("preset.close")

        def preset_child_closed() -> dict[str, Any] | None:
            try:
                item = self.dbg("bounds", objectName="preset.name")
            except Exception as error:
                if "not_found" in str(error):
                    return {"visible": False, "absent": True}
                raise
            return item if item.get("visible") is False else None

        self.wait_for("Preset Shelf closed before editing the underlying parameter",
                      preset_child_closed, timeout=8)

        self.edit_entry(entry, "0.5")
        self.wait_for("Synth parameter changed away from saved named preset", lambda: (
            project if math.isclose(self.parameter_value(
                (project := self.sdk_project(self.client, branch="main")), device_id, parameter),
                0.5, abs_tol=1e-9) else None))
        self.click("chain.presets")
        self.wait_for("saved preset shelf reopened through its visible entry field", lambda: (
            item if (item := self.dbg("bounds", objectName="preset.name")).get("visible") is True
            and item.get("enabled") is True else None))
        self.click(f"preset.row.{row_index}")
        selected_row = self.wait_for("saved named preset selected by real row click", lambda: (
            values if (values := self.read(f"preset.row.{row_index}", "selected")).get("selected") is True else None))
        self.click("preset.apply")

        def preset_applied() -> bool:
            current = self.read_project()
            return math.isclose(self.parameter_value(current, device_id, parameter), 0.75, abs_tol=1e-9)

        self.wait_for("named preset applied through its GUI row", preset_applied)
        _, result, meta = self.snapshot("synth-named-preset-applied")
        require(meta["revision"] != edit_meta["revision"], "应用命名预设未提交工程修订")
        self.record("gui_apply_named_preset", {
            "name": preset_name, "parameter": f"{device_id}/{parameter}",
            "changed_away_value": 0.5,
            "restored_preset_value": self.parameter_value(result, device_id, parameter),
            "revision": meta["revision"],
        })
        self.capture("synth-05-named-preset-applied")

    def create_bus_track(self) -> dict[str, Any]:
        self.click("workspace.arrange")
        self.click("tracks.add")
        self.click("tracks.create:bus")

        def ready() -> bool:
            project = self.read_project()
            return any(track.get("kind") == "bus" for track in project.get("tracks", []))

        self.wait_for("真实轨道菜单创建 Bus", ready)
        _, project, evidence = self.snapshot("bus-created")
        bus = next(track for track in project.get("tracks", []) if track.get("kind") == "bus")
        self.record("gui_create_bus_track", {"track_id": bus["id"], "snapshot": evidence["snapshot"]})
        self.capture("routing-01-bus-created")
        return bus

    def route_tree(self) -> tuple[dict[str, Any], dict[str, Any], list[dict[str, Any]]]:
        tree = self.read_tree(name="routing-panel-tree.json", root="routingPanel", max_depth=16)
        root = tree.get("tree", {})
        all_nodes = tree_nodes(tree)
        return tree, root, all_nodes

    def select_send_target(self, panel_nodes: list[dict[str, Any]], section: dict[str, Any],
                           bus_id: str, project: dict[str, Any], source_track_id: str) -> dict[str, Any]:
        section_box = bounds(section)
        route_pickers = [node for node in panel_nodes if node.get("objectName") == "routePicker"
                         and node.get("visible") is True]
        in_section = [node for node in route_pickers
                      if section_box["y"] + 24 <= bounds(node)["y"] <= section_box["y"] + 65
                      and section_box["x"] <= bounds(node)["x"] <= section_box["x"] + section_box["width"]]
        require(len(in_section) == 1,
                f"FX Send 目标 RoutePicker 未能从真实树中唯一识别：{[(bounds(n), n.get('type')) for n in in_section]!r}")
        picker = in_section[0]
        picker_box = bounds(picker)
        candidates = [track for track in project.get("tracks", [])
                      if track.get("kind") in ("bus", "master") and track.get("id") != source_track_id]
        candidates.sort(key=lambda item: (0 if item.get("kind") == "bus" else 1,
                                          float(item.get("order", 0))))
        expected_index = next((index for index, track in enumerate(candidates)
                               if track.get("id") == bus_id), None)
        require(expected_index is not None, f"Bus {bus_id} 不是 FX Send 可用目标：{candidates!r}")
        panel_values = self.read("routingPanel", "newSendTargetId")
        if panel_values.get("newSendTargetId") == bus_id:
            return {"picker_bounds": picker_box, "selected_target": bus_id,
                    "selection": "RoutingPanel 初始真实 UI 默认目标"}

        self.click_window(picker_box["x"] + picker_box["width"] / 2,
                          picker_box["y"] + picker_box["height"] / 2,
                          evidence="routing-send-target-picker")
        full_tree = self.read_tree(name="routing-send-target-popup-tree.json", max_depth=16)
        popup_nodes = [node for node in tree_nodes(full_tree)
                       if "PopupItem" in str(node.get("type", "")) and node.get("visible") is True]
        popup_options = []
        for node in popup_nodes:
            box = bounds(node)
            if (abs(box["x"] - picker_box["x"]) < 20 and
                    box["y"] >= picker_box["y"] + picker_box["height"] - 2 and
                    abs(box["width"] - picker_box["width"]) < 20):
                popup_options.append((node, box))
        require(len(popup_options) == 1,
                f"FX Send 目标弹出菜单未唯一匹配到测量的 RoutePicker：{[(n.get('type'), b) for n, b in popup_options]!r}")
        popup, popup_box = popup_options[0]
        option_y = popup_box["y"] + 4 + expected_index * 31 + 14.5
        self.click_window(popup_box["x"] + popup_box["width"] / 2, option_y,
                          evidence="routing-send-target-row-" + str(expected_index))
        selected = self.wait_for("GUI 选择 FX Send Bus 目标", lambda: (
            values if (values := self.read("routingPanel", "newSendTargetId")).get("newSendTargetId") == bus_id
            else None))

        def popup_closed() -> bool:
            tree_now = self.dbg("tree", maxDepth=16)
            return not any(
                "PopupItem" in str(node.get("type", "")) and node.get("visible") is True and
                abs(bounds(node)["x"] - picker_box["x"]) < 20 and
                abs(bounds(node)["width"] - picker_box["width"]) < 20 and
                bounds(node)["y"] >= picker_box["y"] + picker_box["height"] - 2
                for node in tree_nodes(tree_now))

        self.wait_for("RoutePicker menu closed after target selection before Add Send", popup_closed)
        return {"picker_bounds": picker_box, "popup_bounds": popup_box,
                "target_index": expected_index, "selected_target": bus_id,
                "selection": "measured Popup row via real click", "after": selected,
                "popup_closed_before_add": True}

    def routing(self) -> None:
        bus = self.create_bus_track()
        _, project, _ = self.snapshot("routing-pre")
        synth = find_device(project, "synth")
        source = find_owner(project, str(synth["id"]))
        row_name = "track:" + str(source["id"])
        row_box = self.wait_for("routing source track row", lambda: self.dbg("bounds", objectName=row_name))
        self.click(row_name, x=min(19.0, float(row_box["width"]) * 0.06), y=float(row_box["height"]) / 2)
        self.click("dock.routing")
        self.wait_for("RoutingPanel visible", lambda: (
            item if (item := self.dbg("bounds", objectName="routingPanel")).get("visible") is True else None))
        tree, _, nodes = self.route_tree()
        root_box = bounds(tree["tree"])
        sections = [node for node in nodes
                    if "Rectangle" in str(node.get("type", "")) and node.get("visible") is True
                    and abs(bounds(node)["width"] - (root_box["width"] - 20)) <= 2
                    and bounds(node)["height"] >= 70]
        sections.sort(key=lambda node: bounds(node)["y"])
        require(len(sections) >= 2, f"RoutingPanel 真实 QML 树缺少主输出/FX Send 两个 section：{sections!r}")
        send_section = sections[1]
        target = self.select_send_target(nodes, send_section, str(bus["id"]), project, str(source["id"]))
        tree_box = bounds(send_section)
        pickers = [node for node in nodes if node.get("objectName") == "routePicker"
                   and tree_box["y"] + 24 <= bounds(node)["y"] <= tree_box["y"] + 65]
        require(len(pickers) == 1, f"FX Send picker changed during target selection: {len(pickers)}")
        picker_box = bounds(pickers[0])
        add_send_click = self.click_window(picker_box["x"] + picker_box["width"] + 6 + 42.5,
                                           picker_box["y"] + picker_box["height"] / 2,
                                           evidence="routing-add-send-button-from-measured-picker")
        self.capture("routing-02-after-add-send-click")

        def send_committed() -> bool:
            current = self.read_project()
            current_source = next((item for item in current.get("tracks", [])
                                   if item.get("id") == source["id"]), None)
            return bool(current_source and any(item.get("target_track_id") == bus["id"]
                                               for item in current_source.get("sends", [])))

        try:
            self.wait_for("GUI + Send created a synth-to-bus connection", send_committed)
        except Exception as error:
            current = self.read_project()
            source_now = next((item for item in current.get("tracks", [])
                               if item.get("id") == source["id"]), None)
            diagnostics: dict[str, Any] = {
                "error": str(error), "add_send_click": add_send_click,
                "selected_target": self.read("routingPanel", "newSendTargetId"),
                "status_text": self.read("status.message", "text"),
                "source_sends_after_click": (source_now or {}).get("sends", []),
            }
            self.read_tree(name="routing-add-send-failure-tree.json", root="routingPanel", max_depth=16)
            self.record("routing_add_send_failure_diagnostics", diagnostics)
            self.capture("routing-add-send-failure")
            raise
        _, sent_project, sent_meta = self.snapshot("routing-send-created")
        sent_track = next(item for item in sent_project.get("tracks", []) if item.get("id") == source["id"])
        send = next(item for item in sent_track.get("sends", []) if item.get("target_track_id") == bus["id"])
        send_name = "routeSend:" + str(send["id"])
        send_box = self.wait_for("new send row in RoutingPanel", lambda: self.dbg("bounds", objectName=send_name))
        send_tree = self.read_tree(name="routing-send-row-tree.json", root="routingPanel", max_depth=16)
        send_node = next((node for node in tree_nodes(send_tree) if node.get("objectName") == send_name), None)
        require(send_node is not None, f"RoutingPanel tree lost committed send row {send_name}")
        send_row = bounds(send_node)
        nested_route = next((node for node in children(send_node) if node.get("objectName") == "routePicker"), None)
        require(nested_route is not None, f"Send row {send_name} has no measured target control")
        destination = bounds(nested_route)
        sidechain_x = (destination["x"] + destination["width"] + 8 + 92 + 8 + 73 + 6 + 49)
        sidechain_y = send_row["y"] + send_row["height"] / 2
        self.click_window(sidechain_x, sidechain_y, evidence="routing-send-sidechain-toggle")

        def sidechain_committed() -> bool:
            current = self.read_project()
            track = next((item for item in current.get("tracks", []) if item.get("id") == source["id"]), None)
            row = next((item for item in (track or {}).get("sends", []) if item.get("id") == send["id"]), None)
            return bool(row and row.get("sidechain") is True)

        self.wait_for("真实 Send 控件启用 sidechain", sidechain_committed)
        _, result, meta = self.snapshot("routing-send-sidechain")
        result_track = next(item for item in result.get("tracks", []) if item.get("id") == source["id"])
        result_send = next(item for item in result_track.get("sends", []) if item.get("id") == send["id"])
        require(result_send.get("target_track_id") == bus["id"] and result_send.get("sidechain") is True,
                f"路由/侧链结果不符：{result_send!r}")
        self.record("gui_send_connection_and_sidechain", {
            "source_track_id": source["id"], "bus_track_id": bus["id"],
            "send": result_send, "revision_after_send_and_sidechain": meta.get("revision"),
            "target_picker": target, "measured_send_row": send_row,
            "sidechain_window_point": {"x": sidechain_x, "y": sidechain_y},
        })
        self.capture("routing-02-send-sidechain-committed")

    def automation_add_button(self) -> dict[str, Any]:
        values = self.read("automationPanel", "width", "height", "densityScale",
                           "timeOrigin", "selectorWidth", "newTargetAddress")
        scale = float(values.get("densityScale", 1.0))
        route_height = round(29 * scale)
        x = 8 + (float(values["selectorWidth"]) - 16) / 2
        y = 42 + 8 + route_height + 5 + route_height + 5 + 14.5
        return {"values": values, "x": x, "y": y}

    def automation(self) -> None:
        # Selecting the existing synth makes the panel's first valid target an
        # automatable parameter belonging to a real track/device.
        _, project, _ = self.snapshot("automation-before")
        synth = find_device(project, "synth")
        owner = find_owner(project, str(synth["id"]))
        row_name = "track:" + str(owner["id"])
        row = self.dbg("bounds", objectName=row_name)
        self.click(row_name, x=min(19.0, float(row["width"]) * 0.06), y=float(row["height"]) / 2)
        prior_transport = self.transport()
        if prior_transport.get("playing"):
            self.click("transport.stop")
            prior_transport = self.wait_for("automation test transport stopped through GUI", lambda: (
                state if (state := self.transport()).get("playing") is False else None))
        if abs(float(prior_transport.get("playheadQuarterNotes", 0))) > 1e-9:
            position = "transport.position"
            self.dbg("doubleClick", objectName=position)
            self.dbg("key", objectName=position + ".input", text="1")
            self.dbg("key", objectName=position + ".input", key="Enter")
            prior_transport = self.wait_for("automation start set to QN 0 via real position input", lambda: (
                state if abs(float((state := self.transport()).get("playheadQuarterNotes", 1))) < 1e-9 else None))
        self.click("dock.automation")
        panel = self.wait_for("AutomationPanel visible", lambda: (
            item if (item := self.dbg("bounds", objectName="automationPanel")).get("visible") is True else None))
        control = self.wait_for("AutomationPanel has a real editable parameter target", lambda: (
            item if (item := self.automation_add_button())["values"].get("newTargetAddress") else None))
        require(control["values"].get("newTargetAddress"),
                f"AutomationPanel 没有默认可自动化目标：{control!r}")
        self.record("automation_create_button_measurement", {"control": control, "panel_bounds": panel})
        click_result = self.click("automationPanel", x=control["x"], y=control["y"])

        def created() -> bool:
            current = self.read_project()
            return bool(current.get("automation"))

        try:
            self.wait_for("通过 AutomationPanel 的创建曲线按钮建立自动化", created)
        except Exception as error:
            diagnostics = {
                "error": str(error), "control": control, "panel_bounds": panel,
                "feedback": self.read("automationPanel", "feedback"),
                "automation_objects": self.read_project().get("automation", []),
                "status_text": self.read("status.message", "text"),
                "debug_stats": self.dbg("stats"),
                "click_result": click_result,
            }
            self.read_tree(name="automation-create-failure-tree.json",
                           root="automationPanel", max_depth=16)
            self.record("automation_create_failure_diagnostics", diagnostics)
            self.capture("automation-create-failure")
            raise
        _, after_lane, lane_meta = self.snapshot("automation-lane-created")
        lane = after_lane["automation"][-1]
        lane_id = str(lane["id"])
        require(len(lane.get("points", [])) == 2, f"新曲线应由两个端点组成：{lane!r}")
        panel_values = self.read("automationPanel", "width", "height", "timeOrigin",
                                 "visibleStartQuarterNotes", "pixelsPerQuarter", "graphBottom", "graphHeight")
        time_origin = float(panel_values["timeOrigin"])
        visible_start = float(panel_values["visibleStartQuarterNotes"])
        ppq = float(panel_values["pixelsPerQuarter"])
        graph_height = float(panel_values["graphHeight"])
        width = float(panel_values["width"])
        require(ppq > 0 and graph_height > 0 and visible_start <= 2.0 and
                time_origin + (2.0 - visible_start) * ppq < width,
                f"自动化曲线中点不在可见绘图区：{panel_values!r}")
        point_x = time_origin + (2.0 - visible_start) * ppq
        point_y = 66 + graph_height * 0.65
        self.click("automationPanel", x=point_x, y=point_y)

        def point_added() -> bool:
            current = self.read_project()
            current_lane = next((item for item in current.get("automation", []) if item.get("id") == lane_id), None)
            return bool(current_lane and any(abs(point_time(item.get("at")) - 2.0) < 1e-9
                                            for item in current_lane.get("points", [])))

        self.wait_for("曲线画布真实点击添加 QN 2 自动化点", point_added)
        _, point_added_project, point_added_meta = self.snapshot("automation-point-added-before-drag")
        point_added_lane = next((item for item in point_added_project.get("automation", [])
                                 if item.get("id") == lane_id), None)
        require(point_added_lane is not None,
                f"SDK snapshot after actual QN 2 click lost the lane: {point_added_project.get('automation')!r}")
        original_point = next((item for item in point_added_lane.get("points", [])
                               if abs(point_time(item.get("at")) - 2.0) < 1e-9), None)
        require(original_point is not None,
                f"SDK snapshot after actual QN 2 click omitted the new point: {point_added_lane!r}")
        point_name = "automationPoint:2"
        point_props = self.wait_for("QN 2 point control exists", lambda: (
            values if (values := self.read(point_name, "pointAt", "value", "minValue", "maxValue", "unit",
                                           "laneTop", "laneHeight", "timeOrigin", "visibleStartQuarterNotes",
                                           "pixelsPerQuarter", "snapQuarterNotes", "logarithmic")).get("pointAt") == 2
            else None))
        point_box = self.dbg("bounds", objectName=point_name)
        old_at = 2.0
        next_at = old_at + 0.25
        delta_x = (next_at - old_at) * float(point_props["pixelsPerQuarter"])
        delta_y = max(8.0, min(16.0, float(point_props["laneHeight"]) * 0.08))
        width_pt = float(point_box["width"])
        height_pt = float(point_box["height"])
        from_point = {"objectName": point_name, "x": width_pt / 2, "y": height_pt / 2}
        to_point = {"objectName": point_name, "x": width_pt / 2 + delta_x,
                    "y": height_pt / 2 + delta_y}
        self.real_drag(from_point, to_point, steps=8)

        def point_moved() -> bool:
            current = self.read_project()
            current_lane = next((item for item in current.get("automation", []) if item.get("id") == lane_id), None)
            return bool(current_lane and any(abs(point_time(item.get("at")) - next_at) < 1e-9
                                            for item in current_lane.get("points", [])))

        self.wait_for("AutomationPoint 的真实拖动修改曲线点位置/值", point_moved)
        _, final_project, final_meta = self.snapshot("automation-point-moved")
        final_lane = next(item for item in final_project.get("automation", []) if item.get("id") == lane_id)
        moved_point = next(item for item in final_lane.get("points", [])
                           if abs(point_time(item.get("at")) - next_at) < 1e-9)
        require(abs(float(moved_point.get("value", 0)) - float(original_point.get("value", 0))) > 1e-9,
                f"自动化拖动没有改变曲线值：before={original_point!r}, after={moved_point!r}")
        self.record("gui_draw_and_modify_automation", {
            "lane_id": lane_id, "target": lane.get("target"),
            "created_at_qn": 2.0, "moved_to_qn": next_at,
            "before_point": original_point, "after_point": moved_point,
            "revision_after_lane": lane_meta.get("revision"),
            "revision_after_point_added": point_added_meta.get("revision"),
            "revision_after_draw_and_drag": final_meta.get("revision"),
            "panel_bounds": panel.get("bounds"), "panel_transform": panel_values,
            "draw_local_point": {"x": point_x, "y": point_y},
            "drag_control": {"from": from_point, "to": to_point},
        })
        self.capture("automation-02-point-drawn-and-moved")

    def create_wave_fixture(self) -> dict[str, Any]:
        self.fixture_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        rate = 44_100
        frames = self.fixture_frames
        data = bytearray()
        for frame in range(frames):
            phase = 2.0 * math.pi * frame / rate
            envelope = min(1.0, frame / 128.0, (frames - frame) / 128.0)
            left = int(32767 * 0.22 * envelope * (math.sin(phase * 440) + 0.23 * math.sin(phase * 880)))
            right = int(32767 * 0.20 * envelope * (math.sin(phase * 554.365) + 0.17 * math.sin(phase * 1108.73)))
            data.extend(struct.pack("<hh", left, right))
        with wave.open(str(self.fixture_path), "wb") as output:
            output.setnchannels(2)
            output.setsampwidth(2)
            output.setframerate(rate)
            output.writeframes(data)
        self.fixture_path.chmod(0o600)
        self.fixture_hash = hashlib.sha256(self.fixture_path.read_bytes()).hexdigest()
        result = {"path": str(self.fixture_path), "sha256": self.fixture_hash,
                  "sample_rate": rate, "channels": 2, "frames": frames,
                  "duration_seconds": frames / rate, "format": "stereo PCM16 RIFF/WAVE"}
        self.record("generate_local_audio_fixture", result)
        return result

    def enter_source_path(self, action: str, path: Path) -> None:
        self.trigger_project_action(action)
        self.wait_for(f"SourceActions {action} path control visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(path))
        field = self.read("source.path", "text")
        require(field.get("text") == str(path), f"真实路径输入框内容不符：{field!r}")
        self.click("source.submit")

    def import_fixture(self, action: str, *, label: str) -> dict[str, Any]:
        before_summary, before, _ = self.snapshot(label + "-before")
        before_clip_ids = {item.get("id") for item in before.get("clips", [])}
        self.enter_source_path(action, self.fixture_path)

        def imported() -> bool:
            current = self.read_project()
            matching = [asset for asset in current.get("assets", [])
                        if str(asset.get("content_hash", "")).lower() == self.fixture_hash]
            new_clips = [clip for clip in current.get("clips", []) if clip.get("id") not in before_clip_ids]
            return bool(matching and new_clips)

        self.wait_for(f"真实 UI {action} 导入 44.1kHz WAV", imported, timeout=45)
        summary, project, evidence = self.snapshot(label + "-imported")
        asset = next(item for item in project.get("assets", [])
                     if str(item.get("content_hash", "")).lower() == self.fixture_hash)
        require(int(asset.get("sample_rate", 0)) == 44_100 and int(asset.get("frames", 0)) == self.fixture_frames,
                f"导入素材采样率/帧数不符合生成文件：{asset!r}")
        new_clips = [clip for clip in project.get("clips", []) if clip.get("id") not in before_clip_ids]
        require(new_clips, f"导入后没有新增音频片段：{label}")
        clip = new_clips[-1]
        track = next((item for item in project.get("tracks", []) if item.get("id") == clip.get("track_id")), None)
        expected_kind = "reference" if action == "reference" else "audio"
        require(track is not None and track.get("kind") == expected_kind,
                f"{action} 导入片段轨道类型错误：track={track!r}, clip={clip!r}")
        require(int(project.get("sample_rate", 0)) == 48_000,
                f"工程不是 48 kHz：{project.get('sample_rate')!r}")
        self.record("gui_import_44100_wav_" + label, {
            "action": action, "asset_id": asset.get("id"), "asset_sha256": asset.get("content_hash"),
            "source_rate": asset.get("sample_rate"), "source_frames": asset.get("frames"),
            "project_rate": project.get("sample_rate"), "track_kind": track.get("kind"),
            "track_id": track.get("id"), "clip_id": clip.get("id"), "clip": clip,
            "revision_before": before_summary.get("revision"), "revision_after": summary.get("revision"),
            "snapshot": evidence["snapshot"],
        })
        self.capture("audio-" + label + "-imported")
        return {"project": project, "asset": asset, "track": track, "clip": clip,
                "revision": summary.get("revision")}

    def open_audio_editor(self, project: dict[str, Any], clip: dict[str, Any]) -> dict[str, Any]:
        self.click("workspace.arrange")
        timeline = self.wait_for("arrangement timeline visible", lambda: (
            item if (item := self.dbg("bounds", objectName="timeline.arrange")).get("visible") is True else None))
        values = self.read("timeline.arrange", "visibleStartQuarterNotes", "pixelsPerQuarter",
                           "rowHeight", "headerHeight", "scrollY")
        tracks = sorted(project.get("tracks", []), key=lambda item: (item.get("order", 0), item.get("id", "")))
        index = next((i for i, item in enumerate(tracks) if item.get("id") == clip.get("track_id")), None)
        require(index is not None, f"片段轨道没有 timeline row：{clip.get('track_id')}")
        start = qn(clip.get("start"))
        length = qn(clip.get("length"))
        x = (start + length / 2 - float(values["visibleStartQuarterNotes"])) * float(values["pixelsPerQuarter"])
        y = float(values["headerHeight"]) + index * float(values["rowHeight"]) - float(values["scrollY"]) + float(values["rowHeight"]) / 2
        box = timeline.get("bounds", {})
        require(0 <= x < float(box.get("width", 0)) and 0 <= y < float(box.get("height", 0)),
                f"片段在真实 Arrangement 视口外：x={x}, y={y}, bounds={box!r}, transform={values!r}")
        self.dbg("doubleClick", objectName="timeline.arrange", x=x, y=y)
        editor_bounds = self.wait_for("双击真实 Arrangement 音频片段打开 AudioEditor", lambda: (
            item if (item := self.dbg("bounds", objectName="editor.audio")).get("visible") is True else None))
        props = self.read("editor.audio", "validSource", "validAudioTrack", "isReference",
                          "assetId", "sourceRate", "projectRate", "totalFrames")
        require(props.get("validSource") is True and props.get("validAudioTrack") is True,
                f"AudioEditor 没有打开所选音频素材：{props!r}")
        self.record("gui_open_audio_editor_by_arrangement_double_click", {
            "clip_id": clip.get("id"), "timeline_transform": values,
            "arrangement_bounds": box,
            "double_click_local": {"x": x, "y": y}, "audio_editor": props,
            "editor_bounds": editor_bounds.get("bounds"),
        })
        self.capture("audio-03-audio-editor-open")
        return props

    def trim_audio_waveform(self, imported: dict[str, Any]) -> None:
        project = imported["project"]
        clip = imported["clip"]
        self.open_audio_editor(project, clip)
        waveform_name = "audio.sourceWaveform"
        wave_item = self.wait_for("真实音频源波形控件可见", lambda: (
            item if (item := self.dbg("bounds", objectName=waveform_name)).get("visible") is True
            and item.get("enabled") is True else None))
        wave_values = self.read(waveform_name, "sourceFrames", "sourceSampleRate", "viewStartFrame",
                                "framesPerPixel", "selectionStartFrame", "selectionEndFrame")
        frames = float(wave_values["sourceFrames"])
        width = float(wave_item["width"])
        height = float(wave_item["height"])
        scale = float(wave_values["framesPerPixel"])
        start_x = (float(wave_values["selectionStartFrame"]) - float(wave_values["viewStartFrame"])) / scale
        delta_frames = min(frames / 50, frames - 2)
        delta_x = delta_frames / scale
        require(frames == self.fixture_frames and int(wave_values["sourceSampleRate"]) == 44_100 and
                width > 20 and height > 20 and delta_x > 1 and start_x + delta_x < width - 1,
                f"音频波形的帧/像素映射不可用于真实拖动：{wave_values!r}, bounds={wave_item!r}")
        before = self.snapshot("audio-trim-before")[1]
        original_clip = next(item for item in before.get("clips", []) if item.get("id") == clip.get("id"))
        drag_from = {"objectName": waveform_name, "x": start_x + 3, "y": height / 2}
        drag_to = {"objectName": waveform_name, "x": start_x + 3 + delta_x, "y": height / 2}
        self.real_drag(drag_from, drag_to, steps=8)
        preview = self.wait_for("音频波形左切点真实拖动预览", lambda: (
            values if (values := self.read(waveform_name, "selectionStartFrame", "selectionEndFrame")).get(
                "selectionStartFrame", 0) > float(wave_values["selectionStartFrame"]) else None))
        self.click("audio.applySourceRange")

        def changed() -> bool:
            current = self.read_project()
            current_clip = next((item for item in current.get("clips", []) if item.get("id") == clip.get("id")), None)
            return bool(current_clip and int(current_clip.get("source_start_frame", 0)) >
                        int(original_clip.get("source_start_frame", 0)))

        self.wait_for("真实 waveform 源入点切割应用到片段", changed)
        _, trimmed_project, trimmed_meta = self.snapshot("audio-trimmed")
        trimmed = next(item for item in trimmed_project.get("clips", []) if item.get("id") == clip.get("id"))
        require(int(trimmed.get("source_end_frame", 0)) == int(original_clip.get("source_end_frame", self.fixture_frames)),
                f"裁切不应改变源出点：before={original_clip!r}, after={trimmed!r}")
        self.capture("audio-04-waveform-trim-committed")
        self.click("edit.undo")

        def undone() -> bool:
            current = self.read_project()
            current_clip = next((item for item in current.get("clips", []) if item.get("id") == clip.get("id")), None)
            return bool(current_clip and int(current_clip.get("source_start_frame", 0)) ==
                        int(original_clip.get("source_start_frame", 0)))

        self.wait_for("GUI Undo 撤销 waveform 源切点事务", undone)
        _, restored_project, restored_meta = self.snapshot("audio-trim-undo")
        restored = next(item for item in restored_project.get("clips", []) if item.get("id") == clip.get("id"))
        self.record("gui_waveform_cut_and_undo", {
            "clip_id": clip.get("id"), "source_start_before": original_clip.get("source_start_frame"),
            "waveform_preview": preview,
            "source_start_after_cut": trimmed.get("source_start_frame"),
            "source_start_after_undo": restored.get("source_start_frame"),
            "revision_after_cut": trimmed_meta.get("revision"),
            "revision_after_undo": restored_meta.get("revision"),
            "measured_waveform_bounds": wave_item.get("bounds"),
            "drag": {"from": drag_from, "to": drag_to},
        })
        self.capture("audio-05-waveform-trim-undone")

    def audio_and_reference(self) -> None:
        fixture = self.create_wave_fixture()
        audio = self.import_fixture("audio", label="audio-track")
        require(fixture["sha256"] == str(audio["asset"].get("content_hash", "")).lower(),
                "音频轨素材内容哈希与本地生成 WAV 不一致")
        reference = self.import_fixture("reference", label="reference-track")
        require(reference["asset"].get("id") == audio["asset"].get("id"),
                "相同 WAV 作为 Reference 导入时未复用同一 hash asset")
        require(reference["track"].get("kind") == "reference", "Reference 没有落入独立参考轨")
        self.record("audio_and_reference_same_verified_asset", {
            "fixture": fixture, "audio_track_id": audio["track"].get("id"),
            "reference_track_id": reference["track"].get("id"),
            "asset_id": audio["asset"].get("id"), "asset_hash": audio["asset"].get("content_hash"),
            "source_rate": audio["asset"].get("sample_rate"),
            "project_rate": audio["project"].get("sample_rate"),
        })
        self.trim_audio_waveform(audio)

    def start_midi_sender(self) -> None:
        require(self.midi_sender.is_file() and os.access(self.midi_sender, os.X_OK),
                f"私有 PipeWire MIDI sender 尚未构建/不可执行：{self.midi_sender}; 请只构建目标 tests/pipewire/midi_sender.cpp 对应的 divisi-midi-sender")
        if self.midi_start_flag.exists():
            self.midi_start_flag.unlink()
        self.midi_start_flag.write_text("start\n", encoding="ascii")
        self.midi_start_flag.chmod(0o600)
        self.record("private_midi_source_start_signal", {
            "signal_file": str(self.midi_start_flag), "node_name": MIDI_NODE,
            "sender": str(self.midi_sender), "private_runtime_retained": True,
        })

    def stop_private_midi_sender(self) -> dict[str, Any]:
        require(self.midi_start_flag.exists(),
                "Refusing to stop MIDI source before this run started its private sender")
        require(not self.midi_stop_flag.exists(), "Private MIDI sender stop signal was already issued")
        self.midi_stop_flag.write_text("stop\n", encoding="ascii")
        self.midi_stop_flag.chmod(0o600)

        def stopped() -> dict[str, Any] | None:
            if not self.midi_stop_ack_flag.is_file():
                return None
            ack = self.midi_stop_ack_flag.read_text(encoding="utf-8")
            log = self.midi_sender_log.read_text(encoding="utf-8", errors="replace")
            return {"ack": ack, "sender_log": log} if ack.strip() else None

        result = self.wait_for("private wrapper terminated and reaped only its own MIDI sender",
                               stopped, timeout=10)
        require("stopped by private QA signal" in result["ack"],
                f"Scoped PipeWire MIDI sender stop was not acknowledged: {result!r}")
        require(f"private MIDI source '{MIDI_NODE}' sent" in result["sender_log"],
                f"Private MIDI sender did not exit cleanly after the scoped stop: {result!r}")
        record = {
            "node_name": MIDI_NODE, "stop_signal": str(self.midi_stop_flag),
            "stop_acknowledgement": str(self.midi_stop_ack_flag),
            "sender_log": str(self.midi_sender_log), "sender_output": result["sender_log"],
            "scope": "private desktop wrapper TERM'd and reaped only its own MIDI sender child",
        }
        self.record("private_midi_source_disconnected_by_owned_wrapper", record)
        return record

    def choose_private_midi_input(self) -> dict[str, Any]:
        self.click("dock.performance")
        self.wait_for("PerformancePanel visible", lambda: (
            item if (item := self.dbg("bounds", objectName="performance.panel")).get("visible") is True else None))
        combo_name = "performance.midi.input"
        refresh_clicks = 0
        next_refresh_at = 0.0

        def enumerated() -> dict[str, Any] | None:
            nonlocal refresh_clicks, next_refresh_at
            now = time.monotonic()
            if now >= next_refresh_at:
                self.click("performance.midi.refresh")
                refresh_clicks += 1
                next_refresh_at = now + 0.75
            state = self.read(combo_name, "count", "currentIndex", "currentText")
            if int(state.get("count", 0)) >= 2:
                return {**state, "refresh_clicks": refresh_clicks}
            return None

        try:
            before = self.wait_for("private PipeWire MIDI node enumerated by repeated real GUI refreshes",
                                   enumerated, timeout=15)
        except Exception as error:
            diagnostics: dict[str, Any] = {"error": str(error), "signal_file_exists": self.midi_start_flag.exists()}
            try:
                diagnostics["combo"] = self.read(combo_name, "count", "currentIndex", "currentText")
                diagnostics["performance"] = self.read(
                    "performance.panel", "midiInputReady", "midiChoiceIndex", "connectionText",
                    "midiMonitoring", "selectedArmed")
                diagnostics["status_text"] = self.read("status.message", "text")
                diagnostics["debug_stats"] = self.dbg("stats")
                self.read_tree(name="midi-input-enumeration-failure-tree.json",
                               root="performance.panel", max_depth=12)
                self.capture("midi-input-enumeration-failure")
            except Exception as diagnostic_error:
                diagnostics["diagnostic_error"] = str(diagnostic_error)
            self.record("midi_input_enumeration_failure_diagnostics", diagnostics)
            raise
        require(int(before.get("count", 0)) == 2,
                f"隔离图应只包含系统默认项和本 harness 的 MIDI source，实际选择数为 {before!r}")
        self.click(combo_name)
        tree = self.read_tree(name="midi-input-popup-tree.json", max_depth=16)
        combo_box = bounds(self.dbg("bounds", objectName=combo_name))
        popup_candidates = []
        for node in tree_nodes(tree):
            if "PopupItem" not in str(node.get("type", "")) or node.get("visible") is not True:
                continue
            box = bounds(node)
            if (abs(box["x"] - combo_box["x"]) <= 10 and
                    box["width"] >= combo_box["width"] - 10 and
                    box["height"] >= 29 and
                    box["y"] >= combo_box["y"] - 5 and box["y"] <= combo_box["y"] + combo_box["height"] + 5):
                popup_candidates.append({"type": node.get("type"), "bounds": box})
        self.capture("midi-input-popup-after-real-click")
        require(len(popup_candidates) == 1,
                f"Real MIDI input ComboBox click did not expose one nearby visible popup: "
                f"combo={combo_box!r}, candidates={popup_candidates!r}, tree={tree!r}")
        popup_state = {"bounds": popup_candidates[0]["bounds"],
                       "tree_file": str(self.out / "midi-input-popup-tree.json")}
        self.dbg("key", objectName=combo_name, key="End")
        end_state = self.read(combo_name, "count", "currentIndex", "currentText")
        require(int(end_state.get("count", 0)) == 2,
                f"ComboBox End 后私有源列表已变化：{end_state!r}")
        self.dbg("key", objectName=combo_name, key="Enter")
        selected = self.wait_for("private MIDI source selected by real ComboBox keyboard input", lambda: (
            values if (values := self.read("performance.panel", "midiChoiceIndex", "midiInputReady",
                                           "midiMonitoring", "selectedArmed", "connectionText"))
            .get("midiInputReady") is True and int(values.get("midiChoiceIndex", -1)) == 1 else None), timeout=10)
        after = self.read(combo_name, "currentIndex", "currentText", "count")
        label = str(after.get("currentText", "")).lower()
        require(int(after.get("currentIndex", -1)) == 1 and int(after.get("count", 0)) == 2
                and (MIDI_NODE in label or "divisi" in label or "private" in label),
                f"ComboBox 确认后没有选择唯一私有 MIDI source：{after!r}")
        result = {"choices_count_in_isolated_graph": 2, "selected_index": 1,
                  "selected_label": after.get("currentText"), "combo_before": before,
                  "popup_open": popup_state, "highlighted": end_state,
                  "combo_after": after, "performance_state": selected}
        self.record("gui_select_private_pipewire_midi_input", result)
        self.capture("midi-01-private-input-selected")
        return result

    def midi_take_states(self) -> list[dict[str, Any]]:
        values = self.read("performance.panel", "takes")
        states = values.get("takes", [])
        require(isinstance(states, list) and all(isinstance(item, dict) for item in states),
                f"PerformancePanel 未暴露可检查的 MIDI Take 状态：{values!r}")
        return states

    def save_as_copy_via_gui(self, target: Path) -> dict[str, Any]:
        if target.exists():
            require(target.is_dir() and not any(target.iterdir()),
                    f"拒绝覆盖已有 Save As 目标：{target}")
        self.trigger_project_action("saveAs")
        self.wait_for("take-target Save As real path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed = self.read("source.path", "text")
        require(typed.get("text") == str(target), f"Take target Save As path input differs: {typed!r}")
        self.click("source.submit")
        require(self.client is not None, "Python SDK 未连接")
        summary = self.wait_for("GUI Save As completed and switched to its cloned project", lambda: (
            value if target.is_dir() and any(target.iterdir()) and
            (value := self.sdk_summary(self.client, branch="main")).get("id") else None), timeout=45)
        return summary

    def current_project_path_via_open_dialog(self) -> Path:
        self.trigger_project_action("open")
        self.wait_for("Open Project path field visible to read current root path", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None))
        value = self.read("source.path", "text").get("text", "")
        require(isinstance(value, str) and value.strip(),
                f"Open Project dialog omitted the current exact project path: {value!r}")
        path = Path(value).expanduser().resolve()
        require(path.is_dir() and (path / "project.json").is_file(),
                f"Open Project path is not a readable private project bundle: {path}")
        require(path.is_relative_to(self.private.resolve()),
                f"Refusing to retain a non-private project path for QA: {path}")
        self.dbg("key", objectName="source.path", key="Escape")

        def path_dialog_closed() -> dict[str, Any] | None:
            try:
                item = self.dbg("bounds", objectName="source.path")
            except Exception as error:
                if "not_found" in str(error):
                    return {"visible": False, "absent": True}
                raise
            return item if item.get("visible") is False else None

        try:
            self.wait_for("close current-path probe through real Escape", path_dialog_closed, timeout=5)
        except Exception:
            tree = self.read_tree(name="current-project-path-dialog-close-tree.json", max_depth=16)
            try:
                submit = bounds(self.dbg("bounds", objectName="source.submit"))
            except Exception as error:
                self.record("current_project_path_dialog_close_failure", {
                    "error": str(error), "path_field": self.dbg("bounds", objectName="source.path"),
                    "tree_file": str(self.out / "current-project-path-dialog-close-tree.json"),
                })
                self.capture("current-project-path-dialog-close-failure")
                raise
            cancel_candidates = []
            for node in tree_nodes(tree):
                box = bounds(node)
                if (node.get("visible") is True and node.get("enabled") is True and
                        "Pad" in str(node.get("type", "")) and
                        abs(box["y"] - submit["y"]) <= 4 and
                        abs(box["height"] - submit["height"]) <= 4 and
                        box["x"] + box["width"] <= submit["x"] + 2):
                    cancel_candidates.append((node, box))
            require(len(cancel_candidates) == 1,
                    f"Open path probe lacks a unique measured Cancel Pad: {cancel_candidates!r}")
            _, cancel_box = cancel_candidates[0]
            self.click_window(cancel_box["x"] + cancel_box["width"] / 2,
                              cancel_box["y"] + cancel_box["height"] / 2,
                              evidence="cancel-current-project-path-probe")
            self.wait_for("close current-path probe with its measured Cancel Pad", path_dialog_closed,
                          timeout=5)
        self.record("gui_current_project_path_read_from_open_dialog", {
            "path": str(path), "method": "real Project > Open dialog field",
        })
        return path

    def project_bundle_fingerprint(self, root: Path) -> dict[str, Any]:
        root = root.resolve()
        require(root.is_dir() and (root / "project.json").is_file(),
                f"Project bundle fingerprint requires a private saved project directory: {root}")
        require(root.is_relative_to(self.private.resolve()),
                f"Refusing to fingerprint a project outside the private QA tree: {root}")
        files = []
        digest = hashlib.sha256()
        for path in sorted(root.rglob("*")):
            if path.name == ".writer.lock" or not path.is_file() or path.is_symlink():
                continue
            relative = path.relative_to(root).as_posix()
            payload = path.read_bytes()
            file_hash = hashlib.sha256(payload).hexdigest()
            digest.update(relative.encode("utf-8") + b"\\0" + bytes.fromhex(file_hash))
            files.append({"path": relative, "bytes": len(payload), "sha256": file_hash})
        return {"root": str(root), "sha256": digest.hexdigest(), "files": files}

    def accept_incomplete_take_on_original_path(
            self, *, original_path: Path, source_project: dict[str, Any],
            source_summary: dict[str, Any], source_digest: str, take_id: str,
            retained: dict[str, Any], copy_path: Path, copy_meta: dict[str, Any],
            copy_digest: str, copy_bundle_before: dict[str, Any]) -> dict[str, Any]:
        require(self.client is not None, "Python SDK 未连接")
        source_content_digest = project_content_digest(source_project)
        require(source_project.get("revision_id") == source_summary.get("revision"),
                f"Frozen source project revision does not match the captured main head: {source_summary!r}")
        original_path = original_path.resolve()
        require(original_path.is_dir() and (original_path / "project.json").is_file() and
                original_path.is_relative_to(self.private.resolve()),
                f"Refusing to reopen anything but this run's exact private original project: {original_path}")
        self.trigger_project_action("open")
        self.wait_for("Open Project field visible to restore the exact original root", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(original_path))
        typed = self.read("source.path", "text")
        require(typed.get("text") == str(original_path),
                f"Original-root Open path field differs from the captured path: {typed!r}")
        self.click("source.submit")

        def original_head_active() -> dict[str, Any] | None:
            summary = self.sdk_summary(self.client, branch="main")
            debug = self.dbg("stats")
            controller = debug.get("controller", {})
            host_project = controller.get("project", {})
            engine = debug.get("engine", {})
            if (summary.get("id") == source_summary.get("id") and
                    summary.get("revision") == source_summary.get("revision") and
                    host_project.get("loading") is False and
                    engine.get("graph_compiling") is False and not engine.get("graph_error") and
                    engine.get("active_revision") == source_summary.get("revision") and
                    engine.get("active_branch") == host_project.get("branchName")):
                return {"summary": summary, "controller": controller, "engine": engine}
            return None

        reopened = self.wait_for("original path reopened at the Take's frozen main head", original_head_active,
                                 timeout=40)
        observed_original_path = None
        for _ in range(8):
            observed_original_path = self.current_project_path_via_open_dialog()
            if observed_original_path == original_path:
                break
            time.sleep(0.25)
        require(observed_original_path == original_path,
                f"GUI reopened a different project root: wanted {original_path}, got {observed_original_path}")
        opened_summary = reopened["summary"]
        source_branch = str(source_summary.get("branch", source_summary.get("branch_name", "main")))
        opened_branch = str(opened_summary.get("branch", opened_summary.get("branch_name", "main")))
        require(source_branch == opened_branch == "main" and
                opened_summary.get("id") == source_summary.get("id") and
                opened_summary.get("revision") == source_summary.get("revision"),
                f"Exact original reopen did not restore matching branch/head: source={source_summary!r}, opened={opened_summary!r}")

        before_accept = self.read_project()
        before_accept_digest = project_digest(before_accept)
        before_pattern_count = len(before_accept.get("patterns", []))
        before_note_count = sum(len(pattern.get("notes", [])) for pattern in before_accept.get("patterns", []))
        require(before_accept_digest == source_digest and
                before_pattern_count == len(source_project.get("patterns", [])) and
                before_note_count == sum(len(pattern.get("notes", []))
                                         for pattern in source_project.get("patterns", [])),
                "Incomplete source Take was implicitly accepted while reopening the original project")
        current_take = next((item for item in self.midi_take_states() if item.get("id") == take_id), None)
        require(current_take is not None and current_take.get("status") in {"incomplete", "stale"} and
                current_take.get("partial") is True and
                int(current_take.get("note_count", 0)) == int(retained.get("note_count", 0)) and
                current_take.get("source_terminal") == retained.get("source_terminal"),
                f"Original root lost or altered the explicit disconnected partial Take before Accept: {current_take!r}")
        expected_note_ops = sum(1 for operation in retained.get("operations", [])
                                if operation.get("op") == "note.create")
        expected_pattern_ops = sum(1 for operation in retained.get("operations", [])
                                   if operation.get("op") == "pattern.create")
        require(expected_note_ops == int(retained.get("note_count", 0)) and expected_pattern_ops == 1,
                f"Frozen incomplete Take operations do not describe one real note pattern: {retained!r}")
        accept_name = f"performance.take.accept.{take_id}"
        accept_bounds = self.wait_for("stale partial Take exposes the explicit original-root Accept control", lambda: (
            item if (item := self.dbg("bounds", objectName=accept_name)).get("visible") is True
            and item.get("enabled") is True else None), timeout=12)
        self.capture("midi-switch-05-original-reopened-before-explicit-accept")
        self.click(accept_name)

        def accepted_on_original() -> dict[str, Any] | None:
            project = self.read_project()
            summary = self.sdk_summary(self.client, branch="main")
            patterns = project.get("patterns", [])
            note_count = sum(len(pattern.get("notes", [])) for pattern in patterns)
            if (summary.get("id") == source_summary.get("id") and
                    summary.get("revision") != source_summary.get("revision") and
                    len(patterns) == before_pattern_count + expected_pattern_ops and
                    note_count == before_note_count + expected_note_ops):
                return {"project": project, "summary": summary, "pattern_count": len(patterns),
                        "note_count": note_count}
            return None

        committed = self.wait_for(
            "explicit original-root Accept commits exactly the retained partial Take transaction",
            accepted_on_original, timeout=25)
        accepted_meta, accepted_project, accepted_snapshot = self.snapshot("original-root-take-accepted")
        new_patterns = [pattern for pattern in accepted_project.get("patterns", [])
                        if pattern.get("id") not in {item.get("id") for item in before_accept.get("patterns", [])}]
        require(len(new_patterns) == expected_pattern_ops and
                sum(len(pattern.get("notes", [])) for pattern in new_patterns) == expected_note_ops and
                accepted_meta.get("revision") == committed["summary"].get("revision"),
                f"Original-root Accept did not create one exact Take pattern transaction: {new_patterns!r}")
        self.capture("midi-switch-06-original-take-accepted")
        self.click("edit.undo")

        def undone_on_original() -> dict[str, Any] | None:
            project = self.read_project()
            summary = self.sdk_summary(self.client, branch="main")
            if (project_content_digest(project) == source_content_digest and
                    len(project.get("patterns", [])) == before_pattern_count and
                    sum(len(pattern.get("notes", [])) for pattern in project.get("patterns", [])) == before_note_count and
                    summary.get("id") == source_summary.get("id") and
                    project.get("revision_id") == summary.get("revision") and
                    project.get("revision_id") != accepted_meta.get("revision") and
                    project.get("parent_revision_id") == accepted_meta.get("revision")):
                return {"project": project, "summary": summary}
            return None

        try:
            undone = self.wait_for("one GUI Undo removes the entire explicitly accepted Take transaction",
                                   undone_on_original, timeout=25)
        except Exception as error:
            project_after_undo_attempt = self.read_project()
            self.record("original_take_undo_failure_diagnostics", {
                "error": str(error), "project_digest": project_digest(project_after_undo_attempt),
                "project_content_digest": project_content_digest(project_after_undo_attempt),
                "revision_id": project_after_undo_attempt.get("revision_id"),
                "parent_revision_id": project_after_undo_attempt.get("parent_revision_id"),
                "pattern_count": len(project_after_undo_attempt.get("patterns", [])),
                "note_count": sum(len(pattern.get("notes", []))
                                  for pattern in project_after_undo_attempt.get("patterns", [])),
                "undo_control": self.dbg("bounds", objectName="edit.undo"),
                "take_states": self.midi_take_states(),
                "status_text": self.read("status.message", "text"),
            })
            self.capture("midi-switch-original-undo-failure")
            raise
        _, undone_project, undone_snapshot = self.snapshot("original-root-take-undo")
        clone_bundle_after = self.project_bundle_fingerprint(copy_path)
        require(clone_bundle_after["sha256"] == copy_bundle_before["sha256"],
                f"Accept/Undo on the original modified the independent Save As clone: "
                f"{copy_bundle_before!r} -> {clone_bundle_after!r}")
        require((copy_path / "objects" / f"{copy_digest}.json").is_file(),
                f"Save As clone lost its pre-attempt content/revision object {copy_digest}")
        result = {
            "original_path": str(original_path), "observed_original_path_after_open": str(observed_original_path),
            "original_project_id": opened_summary.get("id"), "branch": "main",
            "head_before_accept": opened_summary.get("revision"),
            "take_id": take_id, "take_before_original_accept": current_take,
            "accept_control_bounds": accept_bounds.get("bounds"),
            "expected_note_operations": expected_note_ops, "expected_pattern_operations": expected_pattern_ops,
            "project_digest_before_accept": before_accept_digest,
            "project_digest_after_accept": project_digest(accepted_project),
            "project_digest_after_undo": project_digest(undone_project),
            "project_content_digest_before_accept": source_content_digest,
            "project_content_digest_after_undo": project_content_digest(undone_project),
            "undo_revision_parent": undone_project.get("parent_revision_id"),
            "revision_after_accept": accepted_meta.get("revision"),
            "revision_after_undo": undone["summary"].get("revision"),
            "accepted_pattern_ids": [pattern.get("id") for pattern in new_patterns],
            "undo_snapshot": undone_snapshot["snapshot"], "accept_snapshot": accepted_snapshot["snapshot"],
            "save_as_copy_revision": copy_meta.get("revision"),
            "save_as_copy_digest": copy_digest,
            "save_as_copy_bundle_before": copy_bundle_before,
            "save_as_copy_bundle_after": clone_bundle_after,
        }
        self.record("gui_reopened_original_accepts_partial_take_once_then_undo_removes_it", result)
        self.capture("midi-switch-07-original-undo-clone-unchanged")
        return result

    def verify_take_target_switch(self, source_project: dict[str, Any], selected_input: dict[str, Any],
                                  record_start: dict[str, Any], start_time: float, *,
                                  disconnect_source_during_take: bool = False,
                                  original_project_path: Path | None = None) -> None:
        active_before = self.wait_for("real MIDI Take has captured notes before Save As", lambda: (
            next((item for item in self.midi_take_states()
                  if item.get("status") == "recording" and int(item.get("note_count", 0)) >= 4), None)),
            timeout=12)
        source_summary = self.sdk_summary(self.client, branch="main")
        require(source_project.get("id") == source_summary.get("id"),
                f"MIDI take source project changed before Save As probe: {source_project.get('id')!r} != {source_summary.get('id')!r}")
        source_digest = project_digest(self.read_project())
        target = self.take_copy_path
        if disconnect_source_during_take:
            require(original_project_path is not None and original_project_path.is_dir() and
                    (original_project_path / "project.json").is_file() and
                    original_project_path.resolve().is_relative_to(self.private.resolve()) and
                    original_project_path.resolve() != target.resolve(),
                    f"Disconnected Take recovery requires the distinct exact private original root: {original_project_path!r}")
        require(not target.exists(), f"Take-target Save As probe refuses pre-existing folder: {target}")
        status_before = str(self.read("status.message", "text").get("text", ""))
        self.capture("midi-switch-01-take-recording-in-source")

        self.click("project.menu")
        save_as_button = self.wait_for("Save As menu item visible during recording", lambda: (
            item if (item := self.dbg("bounds", objectName="project.saveAs")).get("visible") is True else None))
        blocked_by_menu = save_as_button.get("enabled") is False
        final_status = status_before
        if blocked_by_menu:
            self.dbg("key", objectName="project.menu", key="Escape")
        else:
            self.click("project.saveAs")
            self.wait_for("Save As dialog opened during recording", lambda: (
                item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True else None))
            self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
            self.dbg("key", objectName="source.path", text=str(target))
            typed = self.read("source.path", "text")
            require(typed.get("text") == str(target),
                    f"Take-target Save As path input differs: {typed!r}")
            self.click("source.submit")
            def save_as_outcome() -> dict[str, Any] | None:
                status = str(self.read("status.message", "text").get("text", ""))
                if target.exists() or (status != status_before and not status.startswith("正在保存工程副本")):
                    return {"status": status, "target_exists": target.exists()}
                return None
            settled_request = self.wait_for(
                "active-take Save As request was rejected or completed", save_as_outcome, timeout=10)
            final_status = str(settled_request.get("status", ""))

        after_block_summary = self.sdk_summary(self.client, branch="main")
        after_block_project = self.read_project()
        after_block_states = self.midi_take_states()
        blocked = (
            (blocked_by_menu or final_status != status_before) and
            not target.exists() and
            after_block_summary.get("id") == source_summary.get("id") and
            project_digest(after_block_project) == source_digest
        )
        self.record("gui_save_as_blocked_during_active_take", {
            "save_as_menu_item": save_as_button,
            "blocked_by_disabled_menu_item": blocked_by_menu,
            "status_before": status_before, "status_after": final_status,
            "target_path": str(target), "target_created": target.exists(),
            "source_project_id_before": source_summary.get("id"),
            "source_project_id_after": after_block_summary.get("id"),
            "source_revision_before": source_summary.get("revision"),
            "source_revision_after": after_block_summary.get("revision"),
            "source_digest_before": source_digest,
            "source_digest_after": project_digest(after_block_project),
            "take_before_attempt": active_before, "take_after_attempt": after_block_states,
        })
        self.capture("midi-switch-02-save-as-blocked-while-recording")
        require(blocked, "Save As while a MIDI Take is active was not visibly rejected without switching or mutating the project")

        active_after_block = next((item for item in after_block_states
                                   if item.get("status") in {"starting", "recording", "stopping"}), None)
        disconnected_take = None
        sender_stop = None
        midi_state_after_disconnect = None
        if disconnect_source_during_take:
            require(active_after_block is not None and active_after_block.get("status") == "recording",
                    f"源断开必须在 Save As 被阻止后、Take 仍录制时发生：{active_after_block!r}")
            take_id = str(active_before.get("id", ""))
            require(take_id, f"录制中的 Take 没有稳定 ID：{active_before!r}")
            sender_stop = self.stop_private_midi_sender()
            midi_state_after_disconnect = self.wait_for(
                "PerformancePanel reports the private MIDI source disconnected", lambda: (
                    state if (state := self.read(
                        "performance.panel", "midiInputReady", "midiChoiceIndex", "midiMonitoring"))
                    .get("midiInputReady") is False else None), timeout=12)

            def source_ended() -> dict[str, Any] | None:
                current = next((item for item in self.midi_take_states() if item.get("id") == take_id), None)
                if (current and is_disconnected_incomplete_take(current) and
                        int(current.get("note_count", 0)) >= int(active_before.get("note_count", 0))):
                    return current
                return None

            try:
                disconnected_take = self.wait_for(
                    "actual private MIDI source termination retained this Take as incomplete",
                    source_ended, timeout=25)
            except Exception as error:
                diagnostics = {
                    "error": str(error), "take_id": take_id,
                    "take_states": self.midi_take_states(),
                    "record_checked": self.read("transport.record", "checked"),
                    "performance_midi_state": self.read(
                        "performance.panel", "midiInputReady", "midiChoiceIndex", "midiMonitoring"),
                    "sender_stop": sender_stop,
                }
                self.read_tree(name="take-source-disconnect-failure-tree.json",
                               root="performance.panel", max_depth=12)
                self.record("take_source_disconnect_failure_diagnostics", diagnostics)
                self.capture("take-source-disconnect-failure")
                raise
            record_checked = self.read("transport.record", "checked")
            self.record("gui_private_midi_source_disconnect_retains_incomplete_take", {
                "take_id": take_id, "take_before_disconnect": active_before,
                "take_after_disconnect": disconnected_take, "sender_stop": sender_stop,
                "record_checked_after_disconnect": record_checked,
                "performance_midi_state_after_disconnect": midi_state_after_disconnect,
            })
            self.capture("midi-switch-02b-source-ended-incomplete-take")
            active_after_block = disconnected_take
        elif active_after_block and active_after_block.get("status") == "recording":
            remaining = max(0.0, 5.2 - (time.monotonic() - start_time))
            if remaining:
                time.sleep(remaining)
            self.click("transport.record")
            self.wait_for("take-target probe stopped recording with real Record button", lambda: (
                value if (value := self.read("transport.record", "checked")).get("checked") is False else None))
        def settled_take_states(include_committing: bool) -> dict[str, Any] | None:
            states = self.midi_take_states()
            busy = {"starting", "recording", "stopping"}
            if include_committing:
                busy.add("committing")
            if any(item.get("status") in busy for item in states):
                return None
            return {"states": states}

        if not (active_after_block and active_after_block.get("status") == "recording"):
            self.wait_for("blocked Save As left the Take stopped by Studio", lambda: settled_take_states(False),
                          timeout=20)
        settled_result = self.wait_for("Take target probe settled after stop",
                                       lambda: settled_take_states(True), timeout=20)
        settled = settled_result["states"]
        retained = next((item for item in settled
                         if int(item.get("note_count", 0)) > 0 and
                         item.get("status") in {"ready", "incomplete", "stale", "failed"}), None)
        if disconnect_source_during_take:
            require(retained is not None and is_disconnected_incomplete_take(retained) and
                    int(retained.get("note_count", 0)) >= 4,
                    f"私有 MIDI source 断开后必须留下实际非空 incomplete Take：{settled!r}")
        self.record("gui_take_stop_completed_before_copy", {
            "take_states_after_stop": settled,
            "transport_after_stop": self.transport(),
        })

        # Only after the active Take has ended may this GUI action switch roots.
        saved_summary = self.save_as_copy_via_gui(target)
        require(saved_summary.get("id") == source_summary.get("id"),
                f"Save As copy did not preserve project identity: {source_summary!r} -> {saved_summary!r}")
        _, copy_baseline, copy_meta = self.snapshot("take-switch-copy-after-save-as")
        copy_digest = project_digest(copy_baseline)
        copy_bundle_before = self.project_bundle_fingerprint(target) if disconnect_source_during_take else None
        if retained is None:
            self.gap("take-switch:retained-accept-retry",
                     "Take was committed or not retained after Stop; there is no retained plan to exercise against the Save As clone.")
            self.record("take_switch_retained_plan_not_available", {
                "take_states_after_stop": settled, "copy_path": str(target),
                "copy_revision": saved_summary.get("revision"),
                "copy_digest": copy_digest,
            })
            self.capture("midi-switch-03-copy-after-stop-no-retained-take")
            return

        take_id = str(retained.get("id", ""))
        require(take_id, f"Retained Take has no stable ID: {retained!r}")
        after_save_states = self.midi_take_states()
        still_retained = next((item for item in after_save_states if item.get("id") == take_id), None)
        require(still_retained is not None,
                f"Save As clone discarded the retained source Take instead of preserving its frozen target: {retained!r}")
        if disconnect_source_during_take:
            require(still_retained.get("status") in {"incomplete", "stale"} and
                    still_retained.get("partial") is True and
                    int(still_retained.get("note_count", 0)) == int(retained.get("note_count", 0)) and
                    still_retained.get("source_terminal") == retained.get("source_terminal"),
                    f"Save As clone 中没有保留原样的 disconnected partial Take：{still_retained!r}")

        def attempt_state(attempts_before: int, previous: dict[str, Any]) -> dict[str, Any] | None:
            current = next((item for item in self.midi_take_states() if item.get("id") == take_id), None)
            if not current or current.get("status") == "committing":
                return None
            changed = (int(current.get("attempts", 0)) > attempts_before or
                       current.get("status") != previous.get("status") or
                       current.get("reason") != previous.get("reason"))
            if changed and current.get("reason"):
                require(current.get("project_id") == source_summary.get("id"),
                        f"Retained Take lost its frozen project identity: {current!r}")
                require(int(current.get("note_count", 0)) == int(retained.get("note_count", 0)),
                        f"Rejected accept/retry changed the frozen Take contents: {retained!r} -> {current!r}")
                return current
            return None
        def stable_stale_state(*, attempts: int, submission_attempted: bool) -> dict[str, Any] | None:
            stable = {"signature": None, "since": 0.0}

            def poll() -> dict[str, Any] | None:
                current = next((item for item in self.midi_take_states() if item.get("id") == take_id), None)
                if (not current or current.get("status") != "stale" or not current.get("reason") or
                        int(current.get("attempts", 0)) != attempts or
                        bool(current.get("submission_attempted")) is not submission_attempted or
                        int(current.get("note_count", 0)) != int(retained.get("note_count", 0))):
                    stable["signature"] = None
                    return None
                signature = (current.get("status"), current.get("reason"), current.get("attempts"),
                             current.get("submission_attempted"), current.get("note_count"))
                now = time.monotonic()
                if signature != stable["signature"]:
                    stable["signature"], stable["since"] = signature, now
                    return None
                return current if now - stable["since"] >= 0.25 else None

            return self.wait_for("frozen-base Take rejection remains stably stale", poll, timeout=5)

        action = "retry" if still_retained.get("submission_attempted") else "accept"
        attempted_before = int(still_retained.get("attempts", 0))
        self.click(f"performance.take.{action}.{take_id}")
        if disconnect_source_during_take and still_retained.get("status") == "stale":
            after_accept = stable_stale_state(
                attempts=int(still_retained.get("attempts", 0)),
                submission_attempted=bool(still_retained.get("submission_attempted")))
        else:
            after_accept = self.wait_for(f"retained Take {action} rejected against the Save As root", lambda: (
                state if (state := attempt_state(attempted_before, still_retained)) is not None else None), timeout=20)
        _, after_accept_project, after_accept_meta = self.snapshot("take-switch-copy-after-accept-attempt")
        digest_after_accept = project_digest(after_accept_project)
        require(digest_after_accept == copy_digest and after_accept_meta.get("revision") == copy_meta.get("revision"),
                "Accept/retry of a retained source Take changed the Save As clone")
        if disconnect_source_during_take:
            require(after_accept.get("status") == "stale",
                    f"Clone 上的 Accept/Retry 未将冻结 Take 明确拒绝为 stale：{after_accept!r}")
        self.record("gui_retained_take_rejected_after_save_as", {
            "take_id": take_id, "take_state_after_attempt": after_accept,
            "attempt": action, "copy_revision_before": copy_meta.get("revision"),
            "copy_revision_after": after_accept_meta.get("revision"),
            "copy_digest_before": copy_digest, "copy_digest_after": digest_after_accept,
        })

        recovery = None
        clone_followup_action = None
        clone_followup_state = None
        clone_bundle_after_repeat = None
        if disconnect_source_during_take:
            require(original_project_path is not None and copy_bundle_before is not None,
                    "Disconnected Take recovery requires the captured exact original path and clone fingerprint")
            clone_followup_action = "retry" if after_accept.get("submission_attempted") else "accept"
            followup_name = f"performance.take.{clone_followup_action}.{take_id}"
            followup_bounds = self.wait_for(
                f"stale clone exposes the explicit {clone_followup_action} control", lambda: (
                    item if (item := self.dbg("bounds", objectName=followup_name)).get("visible") is True
                    and item.get("enabled") is True else None), timeout=12)
            followup_attempts = int(after_accept.get("attempts", 0))
            self.click(followup_name)
            if clone_followup_action == "retry":
                clone_followup_state = self.wait_for(
                    "explicit Retry on the clone remains rejected against the frozen original root", lambda: (
                        state if (state := attempt_state(followup_attempts, after_accept)) is not None else None),
                    timeout=20)
            else:
                clone_followup_state = stable_stale_state(
                    attempts=followup_attempts, submission_attempted=False)
            require(clone_followup_state.get("status") == "stale" and
                    clone_followup_state.get("partial") is True and
                    int(clone_followup_state.get("note_count", 0)) == int(retained.get("note_count", 0)) and
                    clone_followup_state.get("source_terminal") == retained.get("source_terminal"),
                    f"Repeated clone Accept/Retry did not preserve the same stale partial plan: {clone_followup_state!r}")
            _, after_repeat_project, after_repeat_meta = self.snapshot("take-switch-copy-after-clone-repeat")
            digest_after_retry = project_digest(after_repeat_project)
            require(digest_after_retry == copy_digest and
                    after_repeat_meta.get("revision") == copy_meta.get("revision"),
                    f"Repeated stale clone {clone_followup_action} changed its copied project revision")
            clone_bundle_after_repeat = self.project_bundle_fingerprint(target)
            require(clone_bundle_after_repeat["sha256"] == copy_bundle_before["sha256"],
                    "Repeated stale clone Accept/Retry changed the Save As bundle")
            retry_bounds = followup_bounds
            after_retry = clone_followup_state if clone_followup_action == "retry" else None
            after_retry_meta = after_repeat_meta
            recovery = self.accept_incomplete_take_on_original_path(
                original_path=original_project_path, source_project=source_project,
                source_summary=source_summary, source_digest=source_digest, take_id=take_id,
                retained=retained, copy_path=target, copy_meta=copy_meta,
                copy_digest=copy_digest, copy_bundle_before=copy_bundle_before)
        elif action == "accept":
            retry_name = f"performance.take.retry.{take_id}"
            retry_bounds = self.dbg("bounds", objectName=retry_name)
            if retry_bounds.get("visible") is not True or retry_bounds.get("enabled") is not True:
                self.read_tree(name="take-stale-retry-unavailable-tree.json",
                               root="performance.panel", max_depth=14)
                self.record("take_retry_control_missing_after_stale_accept", {
                    "take_id": take_id, "take_state_after_accept": after_accept,
                    "retry_control": retry_bounds,
                    "copy_revision_before_accept": copy_meta.get("revision"),
                    "copy_revision_after_accept": after_accept_meta.get("revision"),
                    "copy_digest_before_accept": copy_digest,
                    "copy_digest_after_accept": digest_after_accept,
                })
                self.capture("take-stale-retry-unavailable")
            require(retry_bounds.get("visible") is True and retry_bounds.get("enabled") is True,
                    f"Stale Take Accept 后没有可用的显式 Retry UI：{retry_bounds!r}; take={after_accept!r}")
            retry_before = int(after_accept.get("attempts", 0))
            self.click(retry_name)
            after_retry = self.wait_for("explicit retained Take retry remains rejected and retained", lambda: (
                state if (state := attempt_state(retry_before, after_accept)) is not None else None), timeout=20)
            _, after_retry_project, after_retry_meta = self.snapshot("take-switch-copy-after-retry-attempt")
            digest_after_retry = project_digest(after_retry_project)
            require(digest_after_retry == copy_digest and after_retry_meta.get("revision") == copy_meta.get("revision"),
                    "Retry of the frozen retained Take changed the Save As clone")
        else:
            retry_bounds = self.dbg("bounds", objectName=f"performance.take.retry.{take_id}")
            after_retry = None
            digest_after_retry = copy_digest
            after_retry_meta = copy_meta
        if disconnect_source_during_take:
            digest_after_retry = copy_digest
        self.record("gui_take_target_frozen_across_save_as_accept_retry", {
            "source_project_id": source_summary.get("id"),
            "saved_copy_id": saved_summary.get("id"), "saved_copy_path": str(target),
            "take_before_save_as": active_before, "take_after_block_attempt": after_block_states,
            "take_after_stop": settled, "take_after_save_as": after_save_states,
            "take_after_accept": after_accept, "take_after_retry": after_retry,
            "accept_retry_control_bounds": retry_bounds.get("bounds"),
            "record_start_transport": record_start, "transport_after_stop": self.transport(),
            "selected_private_input": selected_input,
            "copy_digest_after_save_as": copy_digest, "copy_digest_after_accept": digest_after_accept,
            "copy_digest_after_retry": digest_after_retry,
            "copy_revision_after_save_as": copy_meta.get("revision"),
            "copy_revision_after_accept": after_accept_meta.get("revision"),
            "copy_revision_after_retry": after_retry_meta.get("revision"),
            "private_source_stop": sender_stop,
            "incomplete_take_after_disconnect": disconnected_take,
            "midi_state_after_disconnect": midi_state_after_disconnect,
            "original_project_path": str(original_project_path) if original_project_path else None,
            "clone_followup_action": clone_followup_action,
            "clone_followup_state": clone_followup_state,
            "clone_bundle_before": copy_bundle_before,
            "clone_bundle_after_repeat": clone_bundle_after_repeat,
            "original_root_recovery": recovery,
        })
        self.capture("midi-switch-08-original-recovery-final" if disconnect_source_during_take
                     else "midi-switch-04-frozen-take-rejected")
    def run_midi_take(self, *, start_stopped: bool = False,
                      switch_project_during_take: bool = False,
                      disconnect_source_during_take: bool = False) -> None:
        self.start_midi_sender()
        selected = self.choose_private_midi_input()
        _, project, _ = self.snapshot("midi-pre-arm")
        original_project_path = (self.current_project_path_via_open_dialog()
                                 if disconnect_source_during_take else None)
        synth = find_device(project, "synth")
        track = find_owner(project, str(synth["id"]))
        row_name = "track:" + str(track["id"])
        row = self.dbg("bounds", objectName=row_name)
        self.click(row_name, x=min(19.0, float(row["width"]) * 0.06), y=float(row["height"]) / 2)
        self.click("performance.arm")
        self.wait_for("real Arm button targets selected Synth", lambda: (
            values if (values := self.read("performance.panel", "selectedArmed")).get("selectedArmed") is True else None))
        self.click("performance.monitor")
        self.wait_for("real MIDI monitor enabled", lambda: (
            values if (values := self.read("performance.panel", "midiMonitoring")).get("midiMonitoring") is True else None))
        self.click("performance.metronome")
        metro = self.wait_for("PerformancePanel GUI metronome click toggled the host state", lambda: (
            values if (values := self.read("transport.metronome", "checked")).get("checked") is True else None))
        require(metro.get("checked") is True, f"演奏面板真实节拍器点击未生效：{metro!r}")
        transport = self.transport()
        if not transport.get("loopEnabled"):
            self.click("transport.loop")
            transport = self.wait_for("MIDI loop enabled by real transport button", lambda: (
                value if (value := self.transport()).get("loopEnabled") is True else None))
        require(float(transport.get("loopEndQuarterNotes", 0)) > float(transport.get("loopStartQuarterNotes", 0)),
                f"新工程 Loop 区间无效：{transport!r}")
        stopped_before_record = None
        if start_stopped:
            if transport.get("playing"):
                self.click("transport.play")
                transport = self.wait_for("record-while-stopped probe paused the running transport", lambda: (
                    value if (value := self.transport()).get("playing") is False else None))
            stopped_before_record = self.transport()
            require(stopped_before_record.get("playing") is False,
                    f"Record-stopped 探针开始前走带仍在运行：{stopped_before_record!r}")
        elif not transport.get("playing"):
            self.click("transport.play")
            transport = self.wait_for("loop transport playing", lambda: (
                value if (value := self.transport()).get("playing") is True else None))
        self.click("transport.record")
        self.wait_for("real MIDI Take recording indicator", lambda: (
            value if (value := self.read("transport.record", "checked")).get("checked") is True else None))
        if start_stopped:
            try:
                self.wait_for("real Record press while stopped starts the Studio transport", lambda: (
                    value if (value := self.transport()).get("playing") is True else None), timeout=8)
            except Exception as error:
                if self.read("transport.record", "checked").get("checked") is True:
                    self.click("transport.record")
                    self.wait_for("failed stopped Record probe stops its temporary take", lambda: (
                        value if (value := self.read("transport.record", "checked")).get("checked") is False else None))
                self.record("record_press_while_stopped_failed", {
                    "transport_before_record": stopped_before_record, "error": str(error),
                    "record_was_stopped_cleanly": self.read("transport.record", "checked").get("checked") is False,
                })
                raise AssertionError("Record while stopped did not start the Studio transport") from error
        record_start = self.transport()
        start_time = time.monotonic()
        if start_stopped:
            self.record("gui_record_press_started_transport_from_paused", {
                "transport_before_record": stopped_before_record,
                "transport_after_record": record_start,
                "recording_checked_after_press": self.read("transport.record", "checked").get("checked"),
            })
        if switch_project_during_take:
            self.verify_take_target_switch(
                project, selected, record_start, start_time,
                disconnect_source_during_take=disconnect_source_during_take,
                original_project_path=original_project_path)
            return
        time.sleep(5.2)  # More than two 4-QN cycles at the default 120 BPM.
        record_end = self.transport()
        require(record_end.get("playing") is True and record_end.get("loopEnabled") is True,
                f"MIDI Take 期间 transport 未继续播放/循环：{record_end!r}")
        require(float(record_end.get("playheadQuarterNotes", 0)) != float(record_start.get("playheadQuarterNotes", 0)),
                f"MIDI Take 期间播放头没有推进：start={record_start!r}, end={record_end!r}")
        self.click("transport.record")
        self.wait_for("Take recording stopped through real transport Record button", lambda: (
            value if (value := self.read("transport.record", "checked")).get("checked") is False else None))
        self.capture("midi-02-take-after-real-record-stop")
        tree = self.read_tree(name="midi-retained-take-tree.json", max_depth=16)
        accept_controls = [node for node in tree_nodes(tree)
                           if str(node.get("objectName", "")).startswith("performance.take.accept.")
                           and node.get("visible") is True and node.get("enabled") is True]
        before_notes = sum(len(pattern.get("notes", [])) for pattern in project.get("patterns", []))

        def accepted() -> bool:
            current = self.read_project()
            return sum(len(pattern.get("notes", [])) for pattern in current.get("patterns", [])) > before_notes

        if not accept_controls:
            self.wait_for("GUI Record stop auto-committed its ready PipeWire MIDI Take", accepted, timeout=20)
            _, accepted_project, accepted_meta = self.snapshot("midi-take-auto-committed")
            accepted_notes = sum(len(pattern.get("notes", [])) for pattern in accepted_project.get("patterns", []))
            self.capture("midi-03-take-auto-committed")
            self.click("edit.undo")

            def auto_commit_undone() -> bool:
                current = self.read_project()
                return sum(len(pattern.get("notes", [])) for pattern in current.get("patterns", [])) == before_notes

            self.wait_for("GUI Undo reversed the automatically committed MIDI Take", auto_commit_undone, timeout=20)
            _, undone_project, undone_meta = self.snapshot("midi-take-auto-commit-undo")
            self.record("gui_pipewire_midi_take_auto_commit_and_undo", {
                "take_id": None, "source_node": MIDI_NODE,
                "record_duration_seconds": round(time.monotonic() - start_time, 3),
                "record_start_transport": record_start, "record_end_transport": record_end,
                "pattern_note_count_before": before_notes,
                "pattern_note_count_after_auto_commit": accepted_notes,
                "pattern_note_count_after_undo": sum(len(p.get("notes", [])) for p in undone_project.get("patterns", [])),
                "revision_after_auto_commit": accepted_meta.get("revision"),
                "revision_after_undo": undone_meta.get("revision"),
                "private_midi_sender_log": str(self.midi_sender_log),
            })
            self.capture("midi-04-auto-commit-undo")
            return

        require(len(accept_controls) == 1,
                f"停止后没有唯一可提交的非空 MIDI Take UI 控件：{accept_controls!r}")
        accept_name = str(accept_controls[0]["objectName"])
        take_id = accept_name.rsplit(".", 1)[-1]
        self.record("retained_midi_take_visible_nonempty", {
            "accept_control": accept_name,
            "bounds": bounds(accept_controls[0]),
            "visibility_contract": "PerformancePanel shows this control only for ready/incomplete with note_count > 0",
            "record_duration_seconds": round(time.monotonic() - start_time, 3),
            "transport_at_record_start": record_start,
            "transport_at_record_stop": record_end,
            "selected_input": selected,
        })
        self.click(accept_name)

        self.wait_for("GUI Accept committed actual PipeWire MIDI notes to project", accepted, timeout=20)
        _, accepted_project, accepted_meta = self.snapshot("midi-take-accepted")
        accepted_notes = sum(len(pattern.get("notes", [])) for pattern in accepted_project.get("patterns", []))
        require(accepted_notes > before_notes,
                f"Take accept did not produce audible instrument-pattern note data: {before_notes} -> {accepted_notes}")
        self.capture("midi-03-take-accepted")
        self.click("edit.undo")

        def undone() -> bool:
            current = self.read_project()
            return sum(len(pattern.get("notes", [])) for pattern in current.get("patterns", [])) == before_notes

        self.wait_for("GUI Undo reversed the single accepted MIDI Take transaction", undone, timeout=20)
        _, undone_project, undone_meta = self.snapshot("midi-take-undo")
        self.record("gui_pipewire_midi_take_accept_and_undo", {
            "take_id": take_id, "source_node": MIDI_NODE,
            "record_duration_seconds": round(time.monotonic() - start_time, 3),
            "record_start_transport": record_start, "record_end_transport": record_end,
            "pattern_note_count_before_accept": before_notes,
            "pattern_note_count_after_accept": accepted_notes,
            "pattern_note_count_after_undo": sum(len(p.get("notes", [])) for p in undone_project.get("patterns", [])),
            "revision_after_accept": accepted_meta.get("revision"),
            "revision_after_undo": undone_meta.get("revision"),
            "private_midi_sender_log": str(self.midi_sender_log),
        })
        self.capture("midi-04-take-undo")

    def audition_metrics(self, track_id: str) -> dict[str, Any]:
        debug = self.dbg("stats")
        engine = debug.get("engine", {})
        counters = engine.get("counters", {})
        controller = debug.get("controller", {})
        track_peaks = controller.get("meters", {}).get("trackPeaks", {})
        values = track_peaks.get(track_id, []) if isinstance(track_peaks, dict) else []
        peaks = [float(value) for value in values if isinstance(value, (int, float))]
        return {
            "events": int(counters.get("midi_input_events", 0)),
            "active_notes": int(counters.get("midi_active_notes", 0)),
            "rejected_events": int(counters.get("midi_input_rejected_events", 0)),
            "track_id": track_id, "track_peaks": values,
            "peak": max(peaks, default=0.0),
        }

    def hold_keyboard_note(self, *, target: str, track_id: str,
                           pitch: int, label: str) -> dict[str, Any]:
        target_state = self.wait_for(f"{label} key visible and enabled", lambda: (
            item if (item := self.dbg("bounds", objectName=target)).get("visible") is True
            and item.get("enabled") is True else None))
        before = self.audition_metrics(track_id)
        require(before["active_notes"] == 0,
                f"{label} 鼠标按下前存在未释放的 MIDI 音符：{before!r}")
        require(before["peak"] <= 1e-5,
                f"{label} 按下前项目轨道 meter 尚未回到静音：{before!r}")
        self.dbg("mousePress", objectName=target)
        try:
            held = self.wait_for(f"{label} real mouse hold submits an audible note", lambda: (
                metrics if (metrics := self.audition_metrics(track_id))["events"] > before["events"]
                and metrics["active_notes"] > 0 and metrics["peak"] > 1e-5
                and metrics["peak"] > before["peak"] + 1e-6 else None), timeout=8)
        finally:
            self.dbg("mouseRelease", objectName=target)
        released = self.wait_for(f"{label} mouse release submits note-off and clears active count", lambda: (
            metrics if (metrics := self.audition_metrics(track_id))["events"] > held["events"]
            and metrics["active_notes"] == 0 else None), timeout=8)
        silent = self.wait_for(f"{label} released note tail returns the track peak to silence", lambda: (
            metrics if (metrics := self.audition_metrics(track_id))["active_notes"] == 0
            and metrics["peak"] <= 1e-5 else None), timeout=12)
        record = {
            "target": target, "pitch": pitch, "target_bounds": target_state.get("bounds"),
            "midi_events_before": before["events"], "midi_events_during_hold": held["events"],
            "midi_events_after_release": released["events"],
            "active_notes_during_hold": held["active_notes"],
            "active_notes_after_release": released["active_notes"],
            "peak_before": before["peak"], "peak_during_hold": held["peak"],
            "peak_after_silent_tail": silent["peak"],
            "rejected_events_before": before["rejected_events"],
            "rejected_events_after": silent["rejected_events"],
        }
        require(silent["rejected_events"] == before["rejected_events"],
                f"{label} 电脑键盘 audition 不应成为被拒收的外部 MIDI：{record!r}")
        self.record("real_mouse_keyboard_audition:" + label, record)
        self.capture("keyboard-audition-" + label)
        return record

    def keyboard_geometry(self, *, base_note: int, label: str) -> dict[str, Any]:
        wrapper = self.wait_for(f"{label} PerformanceKeyboard wrapper has nonzero real bounds", lambda: (
            item if (item := self.dbg("bounds", objectName="performance.keyboard")).get("visible") is True
            and item.get("enabled") is True and float(item.get("width", 0)) > 0
            and float(item.get("height", 0)) > 0 else None))
        focus = self.wait_for(f"{label} inner keyFocus has nonzero real bounds", lambda: (
            item if (item := self.dbg("bounds", objectName="performance.keyboard.focus")).get("visible") is True
            and item.get("enabled") is True and float(item.get("width", 0)) > 0
            and float(item.get("height", 0)) > 0 else None))
        root = bounds(focus)
        width = root["width"]
        height = root["height"]
        white_notes = [0, 2, 4, 5, 7, 9, 11, 12, 14, 16, 17, 19, 21, 23]
        black_keys = [(1, 0), (3, 1), (6, 3), (8, 4), (10, 5),
                      (13, 7), (15, 8), (18, 10), (20, 11), (22, 12)]
        white_bounds: dict[int, dict[str, float]] = {}
        black_bounds: dict[int, dict[str, float]] = {}
        for index, offset in enumerate(white_notes):
            pitch = base_note + offset
            object_name = f"performance.keyboard.white.{pitch}"
            item = self.wait_for(f"{label} white semitone {pitch} exists", lambda name=object_name: (
                value if (value := self.dbg("bounds", objectName=name)).get("visible") is True
                and value.get("enabled") is True else None))
            box = bounds(item)
            expected_x = root["x"] + index * width / 14
            expected_width = width / 14
            require(abs(box["x"] - expected_x) <= 1.5 and
                    abs(box["y"] - root["y"]) <= 1.5 and
                    abs(box["width"] - expected_width) <= 1.5 and
                    abs(box["height"] - height) <= 1.5,
                    f"{label} white key geometry differs from the measured two-octave keyboard: "
                    f"pitch={pitch}, bounds={box!r}, root={root!r}, index={index}")
            require(box["x"] >= root["x"] - 1.5 and box["x"] + box["width"] <= root["x"] + width + 1.5,
                    f"{label} white key {pitch} escapes keyboard bounds: key={box!r}, root={root!r}")
            white_bounds[pitch] = box

        for offset, white_index in black_keys:
            pitch = base_note + offset
            object_name = f"performance.keyboard.black.{pitch}"
            item = self.wait_for(f"{label} black semitone {pitch} exists", lambda name=object_name: (
                value if (value := self.dbg("bounds", objectName=name)).get("visible") is True
                and value.get("enabled") is True else None))
            box = bounds(item)
            expected_x = root["x"] + (
                (math.floor(offset / 12) * 7 + white_index % 7 + 0.64) * width / 14)
            require(abs(box["x"] - expected_x) <= 1.5 and
                    abs(box["y"] - root["y"]) <= 1.5 and
                    abs(box["width"] - (width / 14 * 0.58)) <= 1.5 and
                    abs(box["height"] - (height * 0.59)) <= 1.5,
                    f"{label} black key geometry differs from the measured semitone layout: "
                    f"pitch={pitch}, bounds={box!r}, root={root!r}, offset={offset}")
            require(box["x"] >= root["x"] - 1.5 and box["x"] + box["width"] <= root["x"] + width + 1.5 and
                    box["y"] + box["height"] <= root["y"] + height + 1.5,
                    f"{label} black key {pitch} escapes keyboard bounds: key={box!r}, root={root!r}")
            black_bounds[pitch] = box

        require(len(white_bounds) == 14 and len(black_bounds) == 10,
                f"{label} must expose exactly 14 white and 10 black keys: "
                f"white={sorted(white_bounds)}, black={sorted(black_bounds)}")
        return {
            "label": label, "base_note": base_note, "range_end": base_note + 23,
            "wrapper_bounds": wrapper.get("bounds"), "focus_bounds": focus.get("bounds"),
            "white_keys": white_bounds, "black_keys": black_bounds,
        }

    def focus_private_xvfb_app_window(self) -> dict[str, Any]:
        focus_file = self.wait_for("private Xvfb app focus descriptor exists", lambda: (
            item if (item := {"path": str(self.xvfb_focus_info_file)})
            and self.xvfb_focus_info_file.is_file() else None), timeout=15)
        values = Path(focus_file["path"]).read_text(encoding="utf-8").splitlines()
        require(len(values) == 3, f"Private Xvfb focus descriptor is malformed: {values!r}")
        display, authority_text, pid_text = values
        require(display.startswith(":") and display[1:].replace(".", "").isdigit(),
                f"Refusing to use non-private/non-X11 DISPLAY value: {display!r}")
        authority = Path(authority_text).resolve()
        require(authority.is_file() and authority.parent.name.startswith("xvfb-run.") and
                authority.stat().st_mode & 0o077 == 0,
                f"Refusing to use an unverified XAUTHORITY: {authority}")
        pid = int(pid_text)
        require(pid > 0, f"Invalid per-run GUI PID in Xvfb descriptor: {pid_text!r}")
        cmdline_path = Path(f"/proc/{pid}/cmdline")
        require(cmdline_path.is_file(), f"Per-run GUI process is absent: pid={pid}")
        argv = [part.decode("utf-8", errors="replace") for part in cmdline_path.read_bytes().split(bytes([0])) if part]
        require(argv and argv[0] == str(BINARY) and
                "--socket" in argv and str(self.gateway_dir) in argv and
                "--debug-socket" in argv and str(self.debug_socket) in argv,
                f"Xvfb PID is not this QA run's exact app invocation: pid={pid}, argv={argv!r}")
        display_env = os.environ.copy()
        display_env["DISPLAY"] = display
        display_env["XAUTHORITY"] = str(authority)

        def xdo(*arguments: str, check: bool = True) -> str:
            result = subprocess.run(["xdotool", *arguments], env=display_env,
                                    capture_output=True, text=True, timeout=5)
            if check:
                require(result.returncode == 0,
                        f"Private Xvfb xdotool {arguments!r} failed: {result.stderr.strip()!r}")
            return result.stdout.strip()

        search = subprocess.run(
            ["xdotool", "search", "--onlyvisible", "--pid", str(pid), "--name", ".*"],
            env=display_env, capture_output=True, text=True, timeout=5)
        window_ids = [line.strip() for line in search.stdout.splitlines() if line.strip().isdigit()]
        if not window_ids:
            all_visible = subprocess.run(["xdotool", "search", "--onlyvisible", "--name", ".*"],
                                         env=display_env, capture_output=True, text=True, timeout=5)
            for line in all_visible.stdout.splitlines():
                candidate = line.strip()
                if not candidate.isdigit():
                    continue
                owner = xdo("getwindowpid", candidate, check=False)
                if owner == str(pid):
                    window_ids.append(candidate)
        windows = []
        for window_id in window_ids:
            owner = xdo("getwindowpid", window_id, check=False)
            name = xdo("getwindowname", window_id, check=False)
            if owner == str(pid):
                windows.append({"id": window_id, "pid": owner, "name": name})
        require(windows, f"No visible X11 window belongs to this exact app PID {pid}")
        target = next((item for item in windows if "DIVISI" in item["name"].upper()), windows[0])
        focus_before = xdo("getwindowfocus", "-f", check=False)
        focus_before_pid = xdo("getwindowpid", focus_before, check=False) if focus_before else ""
        xdo("windowfocus", "--sync", target["id"])
        focus_after = xdo("getwindowfocus", check=False)
        focus_after_pid = xdo("getwindowpid", focus_after, check=False) if focus_after else ""
        require(focus_after == target["id"] or focus_after_pid == str(pid),
                f"Private Xvfb input focus did not land on the owned app window: "
                f"target={target!r}, focus_after={focus_after!r}, focus_pid={focus_after_pid!r}")
        evidence = {
            "display": display, "xauthority": str(authority), "app_pid": pid, "app_argv": argv,
            "owned_visible_windows": windows, "target_window": target,
            "focused_window_before": focus_before, "focused_pid_before": focus_before_pid,
            "focused_window_after": focus_after, "focused_pid_after": focus_after_pid,
            "method": "xdotool windowfocus --sync on the PID-verified app in this run's Xvfb",
        }
        self.record("private_xvfb_focused_only_this_run_app_window", evidence)
        return evidence

    def keyboard_audition(self) -> None:
        require(self.client is not None, "Python SDK 未连接")
        project = self.read_project()
        initial_summary = self.sdk_summary(self.client, branch="main")
        initial_project_digest = project_digest(project)
        synth = find_device(project, "synth")
        synth_track = find_owner(project, str(synth["id"]))
        drum = find_device(project, "drums")
        drum_track = find_owner(project, str(drum["id"]))
        kick = next((pad for pad in drum.get("pads", []) if int(pad.get("key", -1)) == 36), None)
        require(kick is not None, f"内置鼓组没有 MIDI 36 kick pad：{drum.get('pads', [])!r}")

        initial_transport = self.transport()
        if initial_transport.get("playing"):
            self.click("transport.stop")
            initial_transport = self.wait_for("keyboard audition paused transport via real Stop", lambda: (
                value if (value := self.transport()).get("playing") is False else None))
        require(initial_transport.get("playing") is False,
                f"键盘 audition 必须从暂停状态开始：{initial_transport!r}")
        start_qn = float(initial_transport.get("playheadQuarterNotes", 0))

        def select_instrument(track: dict[str, Any], base_note: int) -> dict[str, Any]:
            self.click("workspace.arrange")
            row_name = "track:" + str(track["id"])
            row = self.wait_for(f"instrument track {track['id']} row visible", lambda: (
                item if (item := self.dbg("bounds", objectName=row_name)).get("visible") is True
                and item.get("enabled") is True else None))
            row_width, row_height = float(row.get("width", 0)), float(row.get("height", 0))
            require(row_width > 0 and row_height > 0, f"音源轨道 bounds 无效：{row!r}")
            self.click(row_name, x=min(19.0, row_width * 0.06), y=row_height / 2)
            selected = self.wait_for(f"instrument track {track['id']} selected", lambda: (
                item if (item := self.read(row_name, "current")).get("current") is True else None))
            self.click("dock.performance")
            self.wait_for("PerformancePanel visible for keyboard audition", lambda: (
                item if (item := self.dbg("bounds", objectName="performance.panel")).get("visible") is True
                else None))
            state = self.wait_for(f"PerformancePanel targets {track['id']} at MIDI {base_note}", lambda: (
                values if (values := self.read("performance.panel", "selectedInstrument", "selectedArmed",
                                               "midiMonitoring", "midiInputReady", "keyboardBaseNote",
                                               "keyboardRangeLabel", "keyboardTargetInstrument")).get("keyboardTargetInstrument") is True
                and int(values.get("keyboardBaseNote", -1)) == base_note else None))
            require(state.get("selectedInstrument") is True and state.get("selectedArmed") is False
                    and state.get("midiMonitoring") is False and state.get("midiInputReady") is False,
                    f"键盘 audition target 必须未 armed、无外部 MIDI 监听：{state!r}")
            self.click("performance.midi.refresh")
            choices = self.wait_for("private isolated graph has only the default (no external MIDI) choice", lambda: (
                values if (values := self.read("performance.midi.input", "count", "currentIndex")).get("count") == 1
                else None), timeout=8)
            require(int(choices.get("currentIndex", -1)) == 0,
                    f"隔离的键盘 audition 不应选中外部 MIDI source：{choices!r}")
            return {**state, "track_selection": selected, "midi_choices": choices}

        synth_state = select_instrument(synth_track, 48)
        synth_geometry = self.keyboard_geometry(base_note=48, label="unarmed-synth")
        self.capture("keyboard-audition-01-unarmed-synth")
        synth_focus = self.wait_for("inner PerformanceKeyboard keyFocus visible and enabled", lambda: (
            item if (item := self.dbg("bounds", objectName="performance.keyboard.focus")).get("visible") is True
            and item.get("enabled") is True else None))
        black_name = "performance.keyboard.black.61"
        black_key = synth_geometry["black_keys"].get(61)
        require(black_key is not None and 58 in synth_geometry["black_keys"],
                f"Synth two-octave keyboard geometry omitted its black semitones 58/61: {synth_geometry!r}")
        private_window_focus = self.focus_private_xvfb_app_window()
        self.click("performance.keyboard.capture")

        def keyboard_activation_state() -> dict[str, Any]:
            return {
                "keyboard": self.read("performance.keyboard", "captureEnabled", "keyboardActive", "visible"),
                "inner_focus": self.read("performance.keyboard.focus", "activeFocus"),
                "panel": self.read("performance.panel", "keyboardActive"),
            }

        try:
            activation = self.wait_for("real capture click enables and focuses inner keyFocus", lambda: (
                state if (state := keyboard_activation_state())["keyboard"].get("captureEnabled") is True
                and state["inner_focus"].get("activeFocus") is True
                and state["panel"].get("keyboardActive") is True else None), timeout=6)
        except Exception as error:
            diagnostics = {"error": str(error), "private_window_focus": private_window_focus,
                           "activation_state": keyboard_activation_state(),
                           "keyboard_bounds": self.dbg("bounds", objectName="performance.keyboard"),
                           "focus_bounds": self.dbg("bounds", objectName="performance.keyboard.focus")}
            self.record("keyboard_capture_focus_failure_diagnostics", diagnostics)
            self.capture("keyboard-capture-focus-failure")
            raise
        focus_state = {
            "activation_state": activation,
            "private_window_focus": private_window_focus,
        }
        key_before = self.audition_metrics(str(synth_track["id"]))
        self.dbg("key", objectName="performance.keyboard.focus", key="Q")
        key_after = self.wait_for("real Q key through inner keyFocus emits on/off MIDI events", lambda: (
            metrics if (metrics := self.audition_metrics(str(synth_track["id"])))["events"] >= key_before["events"] + 2
            and metrics["active_notes"] == 0 else None), timeout=8)
        require(key_after["rejected_events"] == key_before["rejected_events"],
                f"Unarmed QWERTY audition must not count as rejected external MIDI: {key_before!r} -> {key_after!r}")
        key_tail_silent = self.wait_for("real QWERTY note release decays to silence", lambda: (
            metrics if (metrics := self.audition_metrics(str(synth_track["id"])))["active_notes"] == 0
            and metrics["peak"] <= 1e-5 else None), timeout=12)
        self.record("keyboard_capture_uses_inner_keyfocus", {
            "focus_bounds": synth_focus.get("bounds"), "focus_state": focus_state,
            "black_key_61_bounds": black_key,
            "synth_black_key_58_bounds": synth_geometry["black_keys"][58],
            "keyboard_base_note": synth_state.get("keyboardBaseNote"),
            "q_key_events_before": key_before["events"], "q_key_events_after": key_after["events"],
            "q_key_peak_after_silent_tail": key_tail_silent["peak"],
            "q_key_active_notes_after": key_after["active_notes"],
        })
        self.click("performance.keyboard.capture")

        def capture_disabled_state() -> dict[str, Any]:
            return {
                "keyboard": self.read("performance.keyboard", "captureEnabled", "keyboardActive", "visible"),
                "inner_focus": self.read("performance.keyboard.focus", "activeFocus"),
                "panel": self.read("performance.panel", "keyboardActive"),
            }

        try:
            capture_disabled = self.wait_for("second real capture click disables QWERTY without focus stealing", lambda: (
                state if (state := capture_disabled_state())["keyboard"].get("captureEnabled") is False
                and state["panel"].get("keyboardActive") is False else None), timeout=8)
        except Exception as error:
            self.record("keyboard_capture_second_click_failure_diagnostics", {
                "error": str(error), "state_after_second_click": capture_disabled_state(),
                "capture_button": self.dbg("bounds", objectName="performance.keyboard.capture"),
                "window_focus": private_window_focus,
            })
            self.capture("keyboard-capture-second-click-failure")
            raise
        synth_note = self.hold_keyboard_note(target=black_name, track_id=str(synth_track["id"]),
                                            pitch=61, label="unarmed-synth-black-61")

        kit_state = select_instrument(drum_track, 36)
        kit_geometry = self.keyboard_geometry(base_note=36, label="unarmed-kit")
        kick_white_name = "performance.keyboard.white.36"
        kick_black_name = "performance.keyboard.black.37"
        kick_white = kit_geometry["white_keys"].get(36)
        kick_black = kit_geometry["black_keys"].get(37)
        require(kick_white is not None and kick_black is not None and
                58 in kit_geometry["black_keys"],
                f"Drum keyboard must reach kick 36, black keys and pitch 58 in its second octave: {kit_geometry!r}")
        require("C2" in str(kit_state.get("keyboardRangeLabel", "")),
                f"Drum keyboard range should start at C2/MIDI36: {kit_state!r}")
        kit_note = self.hold_keyboard_note(target=kick_white_name, track_id=str(drum_track["id"]),
                                           pitch=36, label="unarmed-kit-kick-36")
        final_summary, final_project, final_snapshot = self.snapshot("keyboard-audition-project-unchanged")
        final_project_digest = project_digest(final_project)
        require(final_summary.get("id") == initial_summary.get("id") and
                final_summary.get("revision") == initial_summary.get("revision") and
                final_project_digest == initial_project_digest,
                f"Paused unarmed keyboard audition mutated the project: "
                f"{initial_summary.get('revision')} -> {final_summary.get('revision')}, "
                f"{initial_project_digest} -> {final_project_digest}")

        final_transport = self.transport()
        require(final_transport.get("playing") is False and
                abs(float(final_transport.get("playheadQuarterNotes", -1)) - start_qn) < 1e-9,
                f"暂停时的合成器/未布置鼓组键盘试听不应推进时间线：before={initial_transport!r}, after={final_transport!r}")
        self.record("paused_unarmed_synth_and_kit_keyboard_audition", {
            "transport_before": initial_transport, "transport_after": final_transport,
            "synth_track_id": synth_track["id"], "kit_track_id": drum_track["id"],
            "synth_state": synth_state, "kit_state": kit_state,
            "synth_keyboard_geometry": synth_geometry, "kit_keyboard_geometry": kit_geometry,
            "synth_black_key_61": {"objectName": black_name, "bounds": black_key},
            "kit_kick_white_key": {"objectName": kick_white_name, "bounds": kick_white,
                                   "pad_pitch_36": kick},
            "kit_black_key_37": {"objectName": kick_black_name, "bounds": kick_black},
            "synth_mouse_hold": synth_note, "kit_mouse_hold": kit_note,
            "project_id_before": initial_summary.get("id"),
            "project_revision_before": initial_summary.get("revision"),
            "project_revision_after": final_summary.get("revision"),
            "project_digest_before": initial_project_digest,
            "project_digest_after": final_project_digest,
            "project_unchanged": final_project_digest == initial_project_digest,
            "project_snapshot_after": final_snapshot["snapshot"],
        })
        self.capture("keyboard-audition-04-no-timeline-advance")

    def save_as_and_reopen(self) -> None:
        require(self.fixture_hash, "Save/reopen 需要先运行音频素材导入阶段")
        _, before, before_meta = self.snapshot("save-before")
        hashes_before = sorted(str(asset.get("content_hash", "")).lower()
                               for asset in before.get("assets", []))
        require(self.fixture_hash in hashes_before, "保存前工程没有已导入的 WAV hash")
        target = self.saved_project_path
        if target.exists():
            require(target.is_dir(), f"保存目标已存在且不是目录，拒绝覆盖：{target}")
            require(not any(target.iterdir()), f"保存目标目录非空，拒绝覆盖：{target}")
        self.trigger_project_action("saveAs")
        self.wait_for("Save As real path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed = self.read("source.path", "text")
        require(typed.get("text") == str(target), f"Save As GUI 路径输入错误：{typed!r}")
        self.click("source.submit")

        def saved() -> bool:
            if not target.is_dir():
                return False
            try:
                current = self.read_project()
                current_hashes = {str(asset.get("content_hash", "")).lower()
                                  for asset in current.get("assets", [])}
                return current.get("id") and self.fixture_hash in current_hashes
            except Exception:
                return False

        self.wait_for("真实 GUI Save As 切换到可读取的副本，目标包含 44.1kHz asset", saved, timeout=45)
        saved_project = self.snapshot("save-as-copy")[1]
        self.capture("save-01-save-as-copy")
        # Reopen the private saved project through the same visible project menu
        # and SourceActions path field; never call a host method or Gateway path API.
        self.trigger_project_action("open")
        self.wait_for("Open Project path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed_open = self.read("source.path", "text")
        require(typed_open.get("text") == str(target), f"Open GUI 路径输入错误：{typed_open!r}")
        self.click("source.submit")

        def reopened() -> bool:
            try:
                current = self.read_project()
                hashes = {str(asset.get("content_hash", "")).lower()
                          for asset in current.get("assets", [])}
                kinds = {track.get("kind") for track in current.get("tracks", [])}
                return (current.get("id") == saved_project.get("id") and self.fixture_hash in hashes
                        and "reference" in kinds)
            except Exception:
                return False

        self.wait_for("真实 GUI 重新打开 Save As 工程，SDK 校验引用与资产 hash", reopened, timeout=45)
        summary, reopened_project, reopened_meta = self.snapshot("reopened-project")
        hashes_after = sorted(str(asset.get("content_hash", "")).lower()
                              for asset in reopened_project.get("assets", []))
        require(hashes_after == hashes_before,
                f"Save As/open 后素材 hash 集合改变：before={hashes_before!r}, after={hashes_after!r}")
        require(project_counts(reopened_project) == project_counts(saved_project),
                f"Save As/open 后工程对象数量改变：saved={project_counts(saved_project)!r}, reopened={project_counts(reopened_project)!r}")
        self.record("gui_save_as_and_reopen_assets_verified", {
            "target_directory": str(target), "target_exists": target.is_dir(),
            "files": sorted(path.name for path in target.iterdir()),
            "project_id": reopened_project.get("id"), "project_revision": summary.get("revision"),
            "revision_before_save_as": before_meta.get("revision"),
            "revision_after_reopen": reopened_meta.get("revision"),
            "asset_hashes_before": hashes_before, "asset_hashes_after": hashes_after,
            "counts_after_reopen": project_counts(reopened_project),
            "reference_track_ids": [t.get("id") for t in reopened_project.get("tracks", [])
                                    if t.get("kind") == "reference"],
        })
        self.capture("save-02-project-reopened")

    def run(self, phases: tuple[str, ...]) -> None:
        self.start_desktop()
        self.qhd_display_controls()
        self.capture("production-00-demo-ready")
        for phase in phases:
            self.record("phase_start", {"phase": phase})
            try:
                if phase == "a02":
                    self.a02_shared_pattern()
                elif phase == "demo-loop-memory":
                    self.verify_demo_loop_memory()
                elif phase == "new":
                    _, previous, _ = self.snapshot("demo-before-new")
                    self.confirm_new_project(str(previous.get("id", "")))
                elif phase == "new-graph-integrity":
                    self.verify_new_project_graph_integrity()
                elif phase == "kit":
                    self.install_and_trim_kit()
                elif phase == "synth-track":
                    self.make_synth_track()
                elif phase == "synth":
                    self.synth_and_preset()
                elif phase == "routing":
                    self.routing()
                elif phase == "automation":
                    self.automation()
                elif phase == "audio":
                    self.audio_and_reference()
                elif phase == "midi":
                    self.run_midi_take()
                elif phase == "record-stopped":
                    self.run_midi_take(start_stopped=True)
                elif phase == "take-switch":
                    self.run_midi_take(switch_project_during_take=True)
                elif phase == "take-disconnect":
                    self.run_midi_take(switch_project_during_take=True, disconnect_source_during_take=True)
                elif phase == "keyboard-audition":
                    self.keyboard_audition()
                elif phase == "save":
                    self.save_as_and_reopen()
                else:
                    raise AssertionError(f"unknown internal phase {phase}")
                self.record("phase_pass", {"phase": phase})
            except Exception as error:
                self.record("phase_failure", {"phase": phase, "error": str(error),
                                               "traceback": traceback.format_exc()})
                self.gap("phase:" + phase, error)
                raise

    def install_and_trim_kit(self) -> None:
        before_summary, before, _ = self.snapshot("kit-before")
        self.trigger_project_action("kit")
        self.wait_for("内置 Drop Kit 对话框提交按钮可用", lambda: (
            item if (item := self.dbg("bounds", objectName="source.submit")).get("visible") is True
            and item.get("enabled") is True else None))
        self.capture("kit-01-install-dialog")
        self.click("source.submit")

        def installed() -> bool:
            current = self.read_project()
            return any(item.get("kind") == "drums" for item in current.get("devices", []))

        self.wait_for("GUI 安装 builtin.drop 创建 drums 设备", installed, timeout=45)
        _, project, evidence = self.snapshot("kit-installed")
        drum = find_device(project, "drums")
        owner = find_owner(project, str(drum["id"]))
        pads = drum.get("pads", [])
        require(pads, f"内置鼓组没有生成 Pad：{drum!r}")
        self.click("workspace.rack")
        chain_name = "chain.device:" + str(drum["id"])
        self.wait_for("Drum device in DeviceRack", lambda: self.dbg("bounds", objectName=chain_name))
        self.click(chain_name)
        inspector = self.dbg("bounds", objectName="device.inspector")
        if inspector.get("visible") is True and inspector.get("enabled") is True:
            self.click("device.inspector")
        self.wait_for("SamplerPanel actual UI visible", lambda: (
            item if (item := self.dbg("bounds", objectName="sample.panel")).get("visible") is True else None))
        pad = next((item for item in pads if int(item.get("end_frame", 0)) - int(item.get("start_frame", 0)) > 16), pads[0])
        pad_name = "sample.pad:" + str(pad["id"])
        pad_box = self.wait_for("kit Pad tile visible", lambda: self.dbg("bounds", objectName=pad_name))
        self.dbg("mousePress", objectName=pad_name)
        try:
            pressed = self.wait_for("real mouse-down triggers and holds the selected kit pad note", lambda: (
                values if int((values := self.read(pad_name, "held")).get("held", -1)) ==
                int(pad.get("key", -2)) else None))
        finally:
            self.dbg("mouseRelease", objectName=pad_name)
        released = self.wait_for("real mouse-up releases the kit pad audition note", lambda: (
            values if int((values := self.read(pad_name, "held")).get("held", -1)) == -1 else None))
        selected = self.wait_for("actual kit pad selected by mouse interaction", lambda: (
            values if (values := self.read(pad_name, "selected")).get("selected") is True else None))
        wave_name = "sample.waveform"
        wave_item = self.wait_for("selected Pad source waveform visible", lambda: (
            item if (item := self.dbg("bounds", objectName=wave_name)).get("visible") is True
            and item.get("enabled") is True else None))
        asset = next((item for item in project.get("assets", [])
                      if item.get("id") == pad.get("asset_id")), None)
        require(asset is not None, f"Selected kit Pad has no SDK asset: {pad!r}")
        frames = float(asset.get("frames", 0))
        # SampleWave resets leftFrame/frameCount on pad identity change, so the
        # freshly selected real waveform displays the entire SDK-verified asset.
        wave_values = {
            "frames": frames, "first": 0.0, "span": frames,
            "start": float(pad.get("start_frame", 0)),
            "end": float(pad.get("end_frame", 0)),
            "viewport_source": "SDK asset frames + SampleWave identity-reset default full-source viewport",
        }
        start_frame = int(pad.get("start_frame", 0))
        end_frame = int(pad.get("end_frame", 0))
        span = float(wave_values["span"])
        width = float(wave_item["width"])
        height = float(wave_item["height"])
        start_x = (start_frame - float(wave_values["first"])) / span * width
        delta_frames = min(max(16, (end_frame - start_frame) // 100), end_frame - start_frame - 1)
        delta_x = delta_frames / span * width
        require(span > 0 and width > 20 and height > 20 and delta_frames > 0 and
                0 <= start_x <= width and start_x + delta_x < width,
                f"Sampler 源波形映射不足以拖动切点：pad={pad!r}, wave={wave_values!r}, bounds={wave_item!r}")
        _, _, before_meta = self.snapshot("kit-trim-before")
        from_point = {"objectName": wave_name, "x": max(0.0, start_x) + 3, "y": height / 2}
        to_point = {"objectName": wave_name, "x": max(0.0, start_x) + 3 + delta_x, "y": height / 2}
        self.real_drag(from_point, to_point, steps=8)

        def trimmed() -> bool:
            current = self.read_project()
            current_device = next((item for item in current.get("devices", []) if item.get("id") == drum["id"]), None)
            current_pad = next((item for item in (current_device or {}).get("pads", []) if item.get("id") == pad["id"]), None)
            return bool(current_pad and int(current_pad.get("start_frame", 0)) > start_frame)

        self.wait_for("SampleWave 金色起点真实拖动并提交 pad trim", trimmed)
        _, edited, edited_meta = self.snapshot("kit-pad-trimmed")
        edited_pad = next(item for item in find_device(edited, "drums").get("pads", []) if item.get("id") == pad["id"])
        self.capture("kit-02-waveform-cut-edited")
        self.click("edit.undo")

        def restored() -> bool:
            current = self.read_project()
            current_pad = next(item for item in find_device(current, "drums").get("pads", []) if item.get("id") == pad["id"])
            return int(current_pad.get("start_frame", 0)) == start_frame

        self.wait_for("GUI Undo 恢复内置 Pad 的源切点", restored)
        _, undone, undone_meta = self.snapshot("kit-pad-trim-undo")
        undone_pad = next(item for item in find_device(undone, "drums").get("pads", []) if item.get("id") == pad["id"])
        self.record("gui_select_kit_pad_waveform_cut_and_undo", {
            "pad_audition_mouse_down": pressed, "pad_audition_mouse_up": released,
            "selected_pad_ui": selected, "pad_tile_bounds": pad_box.get("bounds"),
            "start_before": start_frame, "start_after_edit": edited_pad.get("start_frame"),
            "start_after_undo": undone_pad.get("start_frame"),
            "revision_before": before_meta.get("revision"), "revision_after_edit": edited_meta.get("revision"),
            "revision_after_undo": undone_meta.get("revision"), "installation_revision": before_summary.get("revision"),
            "snapshot_after_install": evidence["snapshot"],
            "drag": {"from": from_point, "to": to_point},
        })
        self.capture("kit-03-waveform-cut-undone")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="在 QHD Xvfb + 私有 PipeWire 中对集成桌面与 Python SDK 运行真实 UI 验收；仅在 Main 确认 joined binary ready 后运行。",
        epilog=(
            "phases replay only their visible prerequisites in a fresh isolated session.\n"
            "Manual persistent desktop/debug access remains available via:\n"
            "  tests/workflow/workflowctl.py desktop\n"
            "  tests/workflow/workflowctl.py debug tree\n"
            "  tests/workflow/workflowctl.py debug screenshot --output build/workflow/manual/window.png\n"
            "  tests/workflow/workflowctl.py debug click --params '{\"objectName\":\"transport.play\"}'"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--phase", choices=tuple(PHASES), default="all",
                        help="all 或只验收指定阶段并自动重放最少的真实 UI 前置步骤")
    parser.add_argument("--list-phases", action="store_true", help="列出阶段及自动执行前置阶段")
    parser.add_argument("--midi-sender", type=Path,
                        default=Path(os.environ.get("DIVISI_WORKFLOW_MIDI_SENDER", BINARY.parent / "divisi-midi-sender")),
                        help="私有 PipeWire MIDI sender 可执行文件")
    parser.add_argument("--midi-duration-ms", type=int, default=MIDI_DURATION_MS,
                        help="private graph MIDI source 有限运行时长（毫秒）")
    options = parser.parse_args()
    if options.list_phases:
        for name, steps in PHASES.items():
            print(f"{name}: {' -> '.join(steps)}")
        return 0
    if not 10_000 <= options.midi_duration_ms <= 120_000:
        parser.error("--midi-duration-ms 必须在 10000–120000 毫秒内")

    harness = ProductionHarness(phase=options.phase, midi_sender=options.midi_sender,
                                midi_duration_ms=options.midi_duration_ms)
    try:
        harness.run(PHASES[options.phase])
        harness.evidence["status"] = "passed"
        harness.record("suite_pass", {"phase": options.phase, "steps": list(PHASES[options.phase])})
        print(f"生产验收通过：{harness.evidence_path}")
        return 0
    except Exception as error:
        harness.evidence["status"] = "failed"
        try:
            harness.record("fatal", {"error": str(error), "traceback": traceback.format_exc()})
        except Exception:
            pass
        print(f"生产验收失败：{error}\n证据：{harness.evidence_path}\n日志：{harness.log_path}", file=sys.stderr)
        return 1
    finally:
        harness.close()


if __name__ == "__main__":
    raise SystemExit(main())
