#!/usr/bin/env python3
"""QHD production acceptance using real QML input, private PipeWire, and the Python SDK.

Build the target desktop first (`cmake --build --preset desktop-dev`), then run in
the isolated desktop harness. Optional phases start a fresh private desktop and
replay only their visible-UI prerequisites; they never restore or mutate UI state.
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
    "audio-timebase": ("new", "audio-timebase"),
    "midi": ("new", "synth-track", "midi"),
    "save": ("new", "kit", "synth-track", "audio", "midi", "save"),
    # Focused lifecycle probes stay separate from the normal real-PipeWire smoke
    # so their edge-case failures cannot make its take capture flaky.
    "record-stopped": ("new", "synth-track", "record-stopped"),
    "take-switch": ("new", "synth-track", "take-switch"),
    "take-disconnect": ("new", "synth-track", "take-disconnect"),
    "keyboard-audition": ("new", "kit", "synth-track", "keyboard-audition"),
    "saved-working-branch": ("saved-working-branch",),
    "analysis-audition-handoff": ("analysis-audition-handoff",),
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


def pattern_control_data(project: dict[str, Any]) -> dict[str, Any]:
    controls_by_pattern: dict[str, Any] = {}
    for pattern in project.get("patterns", []):
        pattern_id = str(pattern.get("id", ""))
        require(pattern_id and pattern_id not in controls_by_pattern,
                f"工程 pattern id 缺失或重复：{pattern!r}")
        controls = pattern.get("midi_controls", [])
        require(isinstance(controls, list), f"pattern midi_controls 不是数组：{pattern!r}")
        controls_by_pattern[pattern_id] = controls
    return controls_by_pattern


def observe_recorded_midi_controls(before: dict[str, Any],
                                   after: dict[str, Any]) -> dict[str, Any]:
    before_ids = set(pattern_control_data(before))
    created = [pattern for pattern in after.get("patterns", [])
               if str(pattern.get("id", "")) not in before_ids]
    require(len(created) == 1,
            f"一次 MIDI Take 应只新增其 pattern：{[p.get('id') for p in created]!r}")
    pattern = created[0]
    controls = pattern.get("midi_controls", [])
    require(isinstance(controls, list) and controls,
            f"新录制 pattern 缺少 midi_controls：{pattern!r}")

    previous: tuple[int, int] | None = None
    for index, control in enumerate(controls):
        require(isinstance(control, dict), f"midi_controls[{index}] 不是对象：{control!r}")
        at = control.get("at")
        require(isinstance(at, dict) and type(at.get("numerator")) is int and
                type(at.get("denominator")) is int and at["numerator"] >= 0 and
                at["denominator"] > 0 and
                math.gcd(at["numerator"], at["denominator"]) == 1,
                f"midi_controls[{index}].at 不是规范的非负有理数：{at!r}")
        position = (at["numerator"], at["denominator"])
        if previous is not None:
            require(previous[0] * position[1] <= position[0] * previous[1],
                    f"新 pattern 的 midi_controls 未按有理位置排序：{controls!r}")
        previous = position

    cc = [control for control in controls if control.get("kind") == "cc"]
    bends = [control for control in controls if control.get("kind") == "pitch_bend"]
    bend_value = 0x20 | (0x50 << 7)
    require(cc and all(type(control.get("channel")) is int and control.get("channel") == 9 and
                       type(control.get("controller")) is int and control.get("controller") == 1 and
                       type(control.get("value")) is int and control.get("value") == 80
                       for control in cc),
            f"新 pattern 未准确保留 channel 9 CC1=80：{controls!r}")
    require(bends and all(type(control.get("channel")) is int and control.get("channel") == 9 and
                          type(control.get("controller")) is int and control.get("controller") == 0 and
                          type(control.get("value")) is int and control.get("value") == bend_value
                          for control in bends),
            f"新 pattern 未准确保留 channel 9 pitch bend={bend_value}：{controls!r}")
    require(len(cc) + len(bends) == len(controls),
            f"新 pattern 包含默认 MIDI sender 未发送的控制类型：{controls!r}")

    def positions(events: list[dict[str, Any]]) -> dict[str, Any]:
        return {"first_at": events[0]["at"], "last_at": events[-1]["at"]}

    return {
        "pattern_id": str(pattern["id"]),
        "midi_control_count": len(controls),
        "positions_rational_and_sorted": True,
        "cc1": {"kind": "cc", "channel": 9, "controller": 1, "value": 80,
                **positions(cc)},
        "pitch_bend": {"kind": "pitch_bend", "channel": 9, "controller": 0,
                       "value": bend_value, **positions(bends)},
    }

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
                f"集成桌面尚未就绪：{BINARY}（先运行 cmake --build --preset desktop-dev，再在隔离桌面执行）")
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

    def confirm_new_project(self, previous_project_id: str, *,
                            previous_branch: str = "main",
                            previous_summary_branch: str | None = None,
                            require_previous_summary_revision: bool = True,
                            evidence_prefix: str = "new") -> dict[str, Any]:
        prior_stats = self.dbg("stats")
        previous_project_stats = prior_stats.get("controller", {}).get("project", {})
        previous_revision = str(previous_project_stats.get("revisionId", ""))
        require(previous_revision and previous_project_stats.get("loading") is False and
                previous_project_stats.get("branchName") == previous_branch,
                f"DebugBridge lacks the loaded pre-New {previous_branch!r} branch revision: "
                f"{previous_project_stats!r}")
        summary_branch = previous_summary_branch or previous_branch
        previous_summary = self.sdk_summary(self.client, branch=summary_branch)
        require(previous_summary.get("id") == previous_project_id and
                (not require_previous_summary_revision or
                 previous_summary.get("revision") == previous_revision),
                f"pre-New SDK summary and DebugBridge identity disagree: "
                f"summary_branch={summary_branch!r}, sdk={previous_summary!r}, "
                f"active_branch={previous_branch!r}, debug={previous_project_stats!r}")
        old_client = self.client
        require(old_client is not None and old_client.client_id and old_client.session_id,
                "New project action began without an authenticated old SDK session")
        old_client_id, old_session_id = old_client.client_id, old_client.session_id
        require(not getattr(old_client, "grant", None),
                "refusing to carry a project-scoped grant into the New project seam")
        initial_engine = prior_stats.get("engine", {})
        self.new_graph_adoptions_before = int(
            initial_engine.get("counters", {}).get("graph_adoptions", 0))
        self.trigger_project_action("new")
        tree = self.read_tree(name=f"{evidence_prefix}-confirm-tree.json", max_depth=16)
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
        self.capture(f"{evidence_prefix}-01-confirm-popup-before-continue")
        click_record = {
            "popup": {"type": popup.get("type"), "bounds": popup_box},
            "unnamed_button": {"type": button.get("type"), "bounds": button_box},
            "selector": "rightmost enabled 34–120px Pad/MouseArea in lower half of measured centered confirmation Popup",
            "tree_file": str(self.out / f"{evidence_prefix}-confirm-tree.json"),
        }
        self.click_window(button_box["x"] + button_box["width"] / 2,
                          button_box["y"] + button_box["height"] / 2,
                          evidence=f"{evidence_prefix}-confirm-continue")
        self.capture(f"{evidence_prefix}-01-confirm-popup-after-continue")

        latest_debug_state: dict[str, Any] = {}

        def changed() -> dict[str, Any] | None:
            stats = self.dbg("stats")
            project_stats = stats.get("controller", {}).get("project", {})
            engine_stats = stats.get("engine", {})
            revision = str(project_stats.get("revisionId", ""))
            latest_debug_state.clear()
            latest_debug_state.update({
                "controller_project": project_stats,
                "engine_active_revision": engine_stats.get("active_revision"),
            })
            if revision and revision != previous_revision and \
                    project_stats.get("loading") is False and \
                    engine_stats.get("active_revision") == revision:
                return {
                    "revision": revision,
                    "project": project_stats,
                    "engine_active_revision": engine_stats.get("active_revision"),
                }
            return None

        try:
            observed_project = self.wait_for(
                "GUI New publishes a loaded DebugBridge project revision adopted by the engine",
                changed, timeout=35)
        except Exception as error:
            self.record("new_project_debugbridge_revision_wait_failure", {
                "error": str(error), "previous_project_id": previous_project_id,
                "previous_revision": previous_revision,
                "last_debug_state": latest_debug_state,
            })
            self.capture(f"{evidence_prefix}-post-click-stats-wait-failure")
            raise
        new_project_revision = str(observed_project["revision"])
        self.record("new_project_observed_in_debugbridge_stats", {
            "old_project_id": previous_project_id,
            "previous_revision": previous_revision,
            "new_project_revision": new_project_revision,
            "project": observed_project["project"],
            "engine_active_revision": observed_project["engine_active_revision"],
        })
        self.reconnect_gateway_after_project_replacement(
            action="new", previous_project_id=previous_project_id,
            previous_revision=previous_revision,
            old_client_id=old_client_id, old_session_id=old_session_id,
            expected_project_id=None, expected_revision=new_project_revision,
            require_project_id_change=True,
            project_stats=observed_project["project"],
            previous_branch=previous_branch, expected_branch="main")
        summary, project, evidence = self.snapshot(f"{evidence_prefix}-master-only")
        tracks = project.get("tracks", [])
        require(len(tracks) == 1 and tracks[0].get("kind") == "master",
                f"新建工程并非仅含 Master 轨道：{[(t.get('id'), t.get('kind')) for t in tracks]!r}")
        for key in ("devices", "patterns", "clips", "assets", "automation", "modulations"):
            require(not project.get(key), f"Master-only 新工程意外包含 {key}: {len(project.get(key, []))}")
        self.record("gui_new_master_only_project", {
            "evidence_prefix": evidence_prefix,
            **click_record,
            "old_project_id": previous_project_id,
            "new_project_id": project.get("id"),
            "project_revision": summary.get("revision"),
            "counts": project_counts(project),
            "snapshot": evidence["snapshot"],
        })
        self.capture(f"{evidence_prefix}-02-master-only-project")
        return project

    def reconnect_gateway_after_project_replacement(
            self, *, action: str, previous_project_id: str, previous_revision: str,
            old_client_id: str, old_session_id: str,
            expected_project_id: str | None, expected_revision: str | None,
            require_project_id_change: bool, project_stats: dict[str, Any],
            previous_branch: str = "main", expected_branch: str = "main") -> dict[str, Any]:
        from divisi.sdk import DivisiClient, DivisiError

        old_client = self.client
        require(old_client is not None and old_client_id and old_session_id,
                f"{action}: project replacement began without the pre-action SDK identity")
        require(not getattr(old_client, "grant", None),
                f"{action}: refusing to reuse an old access grant across project replacement")
        try:
            old_summary = self.sdk_summary(old_client, branch="main")
            old_connection = {
                "rejected": False, "project_id": old_summary.get("id"),
                "revision": old_summary.get("revision"),
            }
        except (OSError, DivisiError) as error:
            old_connection = {
                "rejected": True, "error_type": type(error).__name__,
                "error_code": getattr(error, "code", ""),
            }
        require(old_connection["rejected"] is True,
                f"{action}: old Gateway session remained readable after project replacement: "
                f"{old_connection!r}")
        socket_path = self.gateway_socket.resolve()
        private_root = self.private.resolve()
        require(socket_path.is_relative_to(private_root),
                f"refusing to reconnect to a Gateway socket outside this run's private tree: {socket_path}")
        old_client.close()
        self.client = None

        identity = f"workflow-production-{action}-" + str(self.evidence.get("run_id", "run"))
        deadline = time.monotonic() + 45
        last_error: BaseException | None = None
        fresh_client = None
        fresh_summary = None
        while time.monotonic() < deadline:
            if self.proc is not None and self.proc.poll() is not None:
                raise RuntimeError(
                    f"desktop exited while the private legacy --socket Gateway restarted; see {self.log_path}")
            if not socket_path.is_socket():
                time.sleep(0.12)
                continue
            candidate = DivisiClient(
                str(socket_path), client_identity=identity,
                capabilities={"audio": True, "image": True}, timeout=10)
            try:
                candidate.connect()
                summary = self.sdk_summary(candidate, branch=expected_branch)
                summary_id = str(summary.get("id", ""))
                summary_revision = str(summary.get("revision", ""))
                id_matches = expected_project_id is None or summary_id == expected_project_id
                if require_project_id_change:
                    id_matches = id_matches and summary_id != previous_project_id
                revision_matches = (expected_revision is None or
                                    summary_revision == expected_revision)
                if id_matches and revision_matches:
                    fresh_client, fresh_summary = candidate, summary
                    break
                last_error = RuntimeError(
                    f"fresh private socket reports id/revision {summary_id!r}/{summary_revision!r}; "
                    f"action={action!r}, expected_branch={expected_branch!r}, "
                    f"expected_id={expected_project_id!r}, expected_revision={expected_revision!r}, "
                    f"old_branch={previous_branch!r}, old_id={previous_project_id!r}")
            except (OSError, DivisiError) as error:
                last_error = error
            candidate.close()
            time.sleep(0.12)
        require(fresh_client is not None and fresh_summary is not None,
                f"fresh no-grant legacy --socket session after {action} could not read the "
                f"UI-selected project within 45s: socket={socket_path}, "
                f"ui_project={project_stats!r}, old_connection={old_connection!r}, "
                f"last={last_error!r}")
        require(fresh_client.session_id and fresh_client.session_id != old_session_id,
                f"{action}: project replacement reused the old Gateway session identity")
        self.client = fresh_client
        self.record("fresh_legacy_socket_sdk_session_after_" + action, {
            "private_socket": str(socket_path),
            "socket_within_this_run_private_tree": True,
            "old_client_closed": True,
            "old_client_id_present": bool(old_client_id),
            "stale_probe_branch": "main",
            "old_session_invalidated_by_host": old_connection,
            "fresh_client_identity": identity,
            "fresh_client_id_present": bool(fresh_client.client_id),
            "fresh_session_distinct": fresh_client.session_id != old_session_id,
            "grant_reused": False,
            "action": action,
            "previous_branch": previous_branch,
            "expected_branch": expected_branch,
            "previous_project_id": previous_project_id,
            "previous_revision": previous_revision,
            "expected_project_id": expected_project_id,
            "expected_revision": expected_revision,
            "fresh_sdk_branch": expected_branch,
            "fresh_sdk_project_id": fresh_summary.get("id"),
            "fresh_sdk_revision": fresh_summary.get("revision"),
            "ui_project": project_stats,
        })
        require((expected_project_id is None or
                 str(fresh_summary.get("id", "")) == expected_project_id) and
                (not require_project_id_change or
                 str(fresh_summary.get("id", "")) != previous_project_id) and
                (expected_revision is None or
                 str(fresh_summary.get("revision", "")) == expected_revision),
                f"fresh legacy --socket client did not read the exact UI-selected project after "
                f"{action}: ui={project_stats!r}, sdk={fresh_summary!r}")
        return fresh_summary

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
        demo_revision = str(self.loop_demo_copy_summary.get("revision", ""))
        require(demo_id and demo_revision and demo_id != expected_project_id,
                f"普通 Open 应切换到另一已保存工程 head："
                f"new={expected_project_id!r}/{expected_revision!r}, "
                f"demo={demo_id!r}/{demo_revision!r}")
        open_graph_baseline = int(self.dbg("stats").get("engine", {}).get("counters", {}).get("graph_adoptions", 0))
        old_client = self.client
        require(old_client is not None and old_client.client_id and old_client.session_id and
                not getattr(old_client, "grant", None),
                "普通 Open began without the fresh, no-grant New-project session")
        old_client_id, old_session_id = old_client.client_id, old_client.session_id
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

        latest_open_state: dict[str, Any] = {}

        def different_project_adopted() -> dict[str, Any] | None:
            debug = self.dbg("stats")
            controller = debug.get("controller", {})
            host_project = controller.get("project", {})
            engine = debug.get("engine", {})
            counters = engine.get("counters", {})
            latest_open_state.clear()
            latest_open_state.update({"controller": controller, "engine": engine})
            if (host_project.get("loading") is False and
                    engine.get("graph_compiling") is False and not engine.get("graph_error") and
                    engine.get("active_revision") == demo_revision == host_project.get("revisionId") and
                    int(counters.get("graph_adoptions", 0)) > open_graph_baseline):
                return {"controller": controller, "engine": engine}
            return None

        opened_state = self.wait_for("ordinary Open switched to and adopted the other saved project",
                                     different_project_adopted, timeout=45)
        actual_ui_path = self.current_project_path_via_open_dialog()
        require(actual_ui_path == self.loop_demo_copy_path.resolve(),
                f"普通 Open 未采用确切的 saved demo path：typed={typed_open.get('text')!r}, "
                f"current_ui_path={str(actual_ui_path)!r}")
        self.reconnect_gateway_after_project_replacement(
            action="open-demo-copy", previous_project_id=expected_project_id,
            previous_revision=expected_revision, old_client_id=old_client_id,
            old_session_id=old_session_id, expected_project_id=demo_id,
            expected_revision=demo_revision, require_project_id_change=True,
            project_stats=opened_state["controller"].get("project", {}))
        opened_summary = self.sdk_summary(self.client, branch="main")
        require(opened_summary.get("id") == demo_id and opened_summary.get("revision") == demo_revision,
                f"fresh SDK session after ordinary Open disagrees with saved demo head: {opened_summary!r}")
        opened = {"summary": opened_summary, **opened_state}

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
        route_pickers = [node for node in panel_nodes if node.get("objectName") == "routing.sendTarget"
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
        pickers = [node for node in nodes if node.get("objectName") == "routing.sendTarget"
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
        button = self.dbg("bounds", objectName="automation.create")
        return {"values": values, "button": button, "button_bounds": button.get("bounds")}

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
        control = self.wait_for("AutomationPanel has a real editable parameter target and active Create button", lambda: (
            item if (item := self.automation_add_button())["values"].get("newTargetAddress")
            and item["button"].get("visible") is True and item["button"].get("enabled") is True else None))
        require(control["values"].get("newTargetAddress"),
                f"AutomationPanel 没有默认可自动化目标：{control!r}")
        self.record("automation_create_button_measurement", {"control": control, "panel_bounds": panel})
        click_result = self.click("automation.create")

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
        graph_bottom = float(panel_values["graphBottom"])
        width = float(panel_values["width"])
        require(ppq > 0 and graph_height > 0 and graph_bottom > graph_height and
                visible_start <= 2.0 and time_origin + (2.0 - visible_start) * ppq < width,
                f"自动化曲线中点不在可见绘图区：{panel_values!r}")
        point_x = time_origin + (2.0 - visible_start) * ppq
        point_y = graph_bottom - graph_height * 0.35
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

    def trim_audio_waveform(self, imported: dict[str, Any], *,
                            undo_after: bool = True,
                            editor_open: bool = False) -> dict[str, Any] | None:
        project = imported["project"]
        clip = imported["clip"]
        if not editor_open:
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
        before_summary, before, before_meta = self.snapshot("audio-trim-before")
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
        if not undo_after:
            result = {
                "project_before": before, "clip_before": original_clip,
                "project_after_trim": trimmed_project, "clip_after_trim": trimmed,
                "revision_before": before_meta.get("revision"),
                "revision_after_trim": trimmed_meta.get("revision"),
                "waveform": wave_values, "preview": preview,
                "drag": {"from": drag_from, "to": drag_to},
            }
            self.record("gui_waveform_source_cut_preserved_for_timebase", {
                "clip_id": clip.get("id"),
                "source_start_before": original_clip.get("source_start_frame"),
                "source_start_after_trim": trimmed.get("source_start_frame"),
                "source_end_before": original_clip.get("source_end_frame"),
                "source_end_after_trim": trimmed.get("source_end_frame"),
                "revision_before": result["revision_before"],
                "revision_after_trim": result["revision_after_trim"],
                "waveform_preview": preview, "drag": result["drag"],
            })
            return result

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

    def audio_timebase(self) -> None:
        require(self.client is not None, "Python SDK 未连接")
        fixture = self.create_wave_fixture()

        def tempo_points(project: dict[str, Any]) -> list[tuple[float, float]]:
            points = sorted(
                ((qn(item.get("at")), float(item.get("bpm", 120.0)))
                 for item in project.get("tempo_map", [])),
                key=lambda item: item[0])
            if not points:
                return [(0.0, 120.0)]
            if points[0][0] > 1e-10:
                points.insert(0, (0.0, points[0][1]))
            return points

        def bpm_at(project: dict[str, Any], position: float = 0.0) -> float:
            current = tempo_points(project)[0][1]
            for at, bpm in tempo_points(project):
                if at > position + 1e-10:
                    break
                current = bpm
            return current

        def seconds_at_qn(project: dict[str, Any], position: float) -> float:
            target = max(0.0, float(position))
            points = tempo_points(project)
            cursor, seconds, bpm = 0.0, 0.0, points[0][1]
            for next_at, next_bpm in points[1:]:
                if next_at <= cursor + 1e-10:
                    bpm = next_bpm
                    continue
                boundary = min(target, next_at)
                seconds += max(0.0, boundary - cursor) * 60.0 / bpm
                if target <= next_at + 1e-10:
                    return seconds
                cursor, bpm = next_at, next_bpm
            return seconds + max(0.0, target - cursor) * 60.0 / bpm

        def frame_at_qn(project: dict[str, Any], position: float) -> int:
            rate = int(project.get("sample_rate", 0))
            require(rate > 0, f"工程采样率无效：{rate!r}")
            return math.floor(seconds_at_qn(project, position) * rate + 0.5)

        def qn_at_frame(project: dict[str, Any], frame: int) -> float:
            rate = int(project.get("sample_rate", 0))
            require(rate > 0 and frame >= 0, f"无效工程帧位置：frame={frame}, rate={rate}")
            remaining = frame / rate
            elapsed, cursor = 0.0, 0.0
            points = tempo_points(project)
            bpm = points[0][1]
            for next_at, next_bpm in points[1:]:
                if next_at <= cursor + 1e-10:
                    bpm = next_bpm
                    continue
                span_seconds = (next_at - cursor) * 60.0 / bpm
                if remaining <= elapsed + span_seconds + 1e-12:
                    return cursor + max(0.0, remaining - elapsed) * bpm / 60.0
                elapsed += span_seconds
                cursor, bpm = next_at, next_bpm
            return cursor + max(0.0, remaining - elapsed) * bpm / 60.0

        def clip_by_id(project: dict[str, Any], clip_id: str) -> dict[str, Any] | None:
            return next((item for item in project.get("clips", [])
                         if item.get("id") == clip_id), None)

        def clip_interval(project: dict[str, Any], clip: dict[str, Any]) -> dict[str, Any]:
            if clip.get("timebase") == "absolute":
                start_frame = int(clip.get("absolute_frame_anchor", 0))
                duration_frames = int(clip.get("absolute_duration_frames", 0))
                require(duration_frames > 0,
                        f"绝对定位音频片段缺少有效帧长：{clip!r}")
                end_frame = start_frame + duration_frames
                start_qn = qn_at_frame(project, start_frame)
                end_qn = qn_at_frame(project, end_frame)
            else:
                start_qn = qn(clip.get("start"))
                end_qn = start_qn + qn(clip.get("length"))
                start_frame = frame_at_qn(project, start_qn)
                end_frame = frame_at_qn(project, end_qn)
                duration_frames = end_frame - start_frame
            require(start_frame >= 0 and end_frame > start_frame,
                    f"音频片段项目区间无效：{clip!r}")
            return {
                "timebase": clip.get("timebase"),
                "start_qn": start_qn, "end_qn": end_qn,
                "start_frame": start_frame, "end_frame": end_frame,
                "duration_frames": end_frame - start_frame,
            }

        def editor_state() -> dict[str, Any]:
            return {
                "editor": self.read(
                    "editor.audio", "clipStartQn", "clipLengthQn",
                    "sourceStart", "sourceEnd", "sourceRate", "projectRate",
                    "totalFrames", "validSource", "validAudioTrack",
                    "operationPending"),
                "musical_button": self.read("audio.timebase.musical", "checked", "enabled"),
                "absolute_button": self.read("audio.timebase.absolute", "checked", "enabled"),
                "musical_bounds": self.dbg("bounds", objectName="audio.timebase.musical"),
                "absolute_bounds": self.dbg("bounds", objectName="audio.timebase.absolute"),
                "waveform_selection": self.read(
                    "audio.sourceWaveform", "selectionStartFrame", "selectionEndFrame"),
                "source_start_entry": self.read(
                    "audio.sourceStartFrame", "value", "display"),
                "source_end_entry": self.read(
                    "audio.sourceEndFrame", "value", "display"),
            }

        def wait_editor_mode(expected: str, project: dict[str, Any],
                            clip: dict[str, Any], label: str) -> dict[str, Any]:
            interval = clip_interval(project, clip)

            def ready() -> dict[str, Any] | None:
                state = editor_state()
                root = state["editor"]
                if clip.get("timebase") != expected or root.get("operationPending") is not False:
                    return None
                if state["musical_button"].get("checked") is not (expected == "musical"):
                    return None
                if state["absolute_button"].get("checked") is not (expected == "absolute"):
                    return None
                start_qn = float(root.get("clipStartQn", float("nan")))
                length_qn = float(root.get("clipLengthQn", float("nan")))
                if not math.isfinite(start_qn) or not math.isfinite(length_qn) or length_qn <= 0:
                    return None
                if abs(frame_at_qn(project, start_qn) - interval["start_frame"]) > 1:
                    return None
                if abs(frame_at_qn(project, start_qn + length_qn) - interval["end_frame"]) > 1:
                    return None
                if state["musical_bounds"].get("visible") is not True or \
                        state["absolute_bounds"].get("visible") is not True:
                    return None
                return state

            return self.wait_for(
                f"{label}: AudioEditor displays {expected} mode and current frame interval",
                ready, timeout=30)

        def assert_editor_state(expected: str, project: dict[str, Any],
                                clip: dict[str, Any], source_start: int,
                                source_end: int, label: str) -> dict[str, Any]:
            state = wait_editor_mode(expected, project, clip, label)
            root = state["editor"]
            interval = clip_interval(project, clip)
            require(root.get("validSource") is True and root.get("validAudioTrack") is True,
                    f"{label}: editor lost the selected ordinary audio source/track: {root!r}")
            require(int(root.get("sourceRate", 0)) == 44_100 and
                    int(root.get("projectRate", 0)) == 48_000 and
                    int(root.get("totalFrames", 0)) == self.fixture_frames,
                    f"{label}: displayed 44.1k→48k source contract changed: {root!r}")
            require(int(clip.get("source_start_frame", -1)) == source_start and
                    int(clip.get("source_end_frame", -1)) == source_end and
                    abs(float(root.get("sourceStart", -1)) - source_start) < 1e-9 and
                    abs(float(root.get("sourceEnd", -1)) - source_end) < 1e-9,
                    f"{label}: model or AudioEditor source selection changed: "
                    f"clip={clip!r}, root={root!r}")
            start_entry = state["source_start_entry"]
            end_entry = state["source_end_entry"]
            require(int(float(start_entry.get("value", -1))) == source_start and
                    int(float(end_entry.get("value", -1))) == source_end and
                    str(source_start) in str(start_entry.get("display", "")) and
                    str(source_end) in str(end_entry.get("display", "")),
                    f"{label}: displayed source-frame selection does not match the clip: "
                    f"start={start_entry!r}, end={end_entry!r}")
            waveform = state["waveform_selection"]
            require(abs(float(waveform.get("selectionStartFrame", -1)) - source_start) <= 0.5 and
                    abs(float(waveform.get("selectionEndFrame", -1)) - source_end) <= 0.5,
                    f"{label}: waveform selection does not show the committed source cut: {waveform!r}")
            require(state["musical_button"].get("enabled") is True and
                    state["absolute_button"].get("enabled") is True and
                    float(state["musical_bounds"].get("width", 0)) > 0 and
                    float(state["absolute_bounds"].get("width", 0)) > 0,
                    f"{label}: public timebase buttons are not both reachable: {state!r}")
            start_display = float(root["clipStartQn"])
            end_display = start_display + float(root["clipLengthQn"])
            start_display_frame = frame_at_qn(project, start_display)
            end_display_frame = frame_at_qn(project, end_display)
            require(abs(start_display_frame - interval["start_frame"]) <= 1 and
                    abs(end_display_frame - interval["end_frame"]) <= 1,
                    f"{label}: displayed clip start/end differs from the current model by >1 frame: "
                    f"display=({start_display},{end_display}), interval={interval!r}, root={root!r}")
            if expected == "musical":
                require(abs(start_display - qn(clip.get("start"))) <= 1e-9 and
                        abs(end_display - qn(clip.get("start")) - qn(clip.get("length"))) <= 1e-9,
                        f"{label}: musical mode does not display its beat-locked start/end: "
                        f"clip={clip!r}, root={root!r}")
            return {
                **state, "model_interval": interval,
                "display_start_qn": start_display, "display_end_qn": end_display,
                "display_start_frame": start_display_frame,
                "display_end_frame": end_display_frame,
            }

        def open_audio_clip_ui(project: dict[str, Any], clip: dict[str, Any],
                              label: str) -> dict[str, Any]:
            track_id = str(clip.get("track_id", ""))
            track = next((item for item in project.get("tracks", [])
                          if item.get("id") == track_id), None)
            require(track is not None and track.get("kind") == "audio",
                    f"{label}: fixture clip is not on an ordinary audio track: {track!r}")
            self.click("workspace.arrange")
            row_name = "track:" + track_id
            row = self.wait_for(f"{label}: audio track row visible", lambda: (
                item if (item := self.dbg("bounds", objectName=row_name)).get("visible") is True
                and item.get("enabled") is True else None))
            row_width, row_height = float(row.get("width", 0)), float(row.get("height", 0))
            require(row_width > 0 and row_height > 0,
                    f"{label}: audio track row has invalid bounds: {row!r}")
            self.click(row_name, x=min(19.0, row_width * 0.06), y=row_height / 2)
            track_selected = self.wait_for(f"{label}: audio track selected by real row click", lambda: (
                item if (item := self.read(row_name, "current")).get("current") is True else None))
            timeline = self.wait_for(f"{label}: arrangement timeline visible", lambda: (
                item if (item := self.dbg("bounds", objectName="timeline.arrange")).get("visible") is True
                else None))
            view = self.read("timeline.arrange", "visibleStartQuarterNotes", "pixelsPerQuarter",
                             "rowHeight", "headerHeight", "scrollY")
            interval = clip_interval(project, clip)
            start_qn, end_qn = interval["start_qn"], interval["end_qn"]
            tracks = sorted(project.get("tracks", []),
                            key=lambda item: (item.get("order", 0), item.get("id", "")))
            row_index = next((index for index, item in enumerate(tracks)
                              if item.get("id") == track_id), None)
            require(row_index is not None, f"{label}: audio track is absent from the timeline")
            x = ((start_qn + end_qn) / 2 -
                 float(view["visibleStartQuarterNotes"])) * float(view["pixelsPerQuarter"])
            y = (float(view["headerHeight"]) + row_index * float(view["rowHeight"]) -
                 float(view["scrollY"]) + float(view["rowHeight"]) / 2)
            bounds_value = timeline.get("bounds", {})
            require(0 <= x < float(bounds_value.get("width", 0)) and
                    0 <= y < float(bounds_value.get("height", 0)),
                    f"{label}: audio clip is outside the real timeline viewport: "
                    f"x={x}, y={y}, bounds={bounds_value!r}, interval={interval!r}")
            self.dbg("doubleClick", objectName="timeline.arrange", x=x, y=y)
            editor_bounds = self.wait_for(f"{label}: real double-click opens AudioEditor", lambda: (
                item if (item := self.dbg("bounds", objectName="editor.audio")).get("visible") is True
                else None))
            selected = self.wait_for(f"{label}: real click selects the audio clip", lambda: (
                item if str(clip.get("id")) in
                (item := self.read("timeline.arrange", "selectedIds")).get("selectedIds", []) else None))
            props = self.read("editor.audio", "validSource", "validAudioTrack", "isReference",
                              "assetId", "sourceRate", "projectRate", "totalFrames",
                              "clipStartQn", "clipLengthQn")
            require(props.get("validSource") is True and props.get("validAudioTrack") is True and
                    props.get("isReference") is False and props.get("assetId") == clip.get("asset_id"),
                    f"{label}: selected AudioEditor does not show this ordinary audio clip: {props!r}")
            result = {
                "clip_id": clip.get("id"), "track_id": track_id, "track_selection": track_selected,
                "selected_clip": selected, "timeline_transform": view,
                "timeline_bounds": bounds_value, "double_click_local": {"x": x, "y": y},
                "editor_bounds": editor_bounds.get("bounds"), "editor": props,
            }
            self.record("gui_audio_timebase_selected_clip_" + label, result)
            self.capture("audio-timebase-" + label + "-selected")
            return result

        def seek_playhead(target_qn: float) -> dict[str, Any]:
            current = self.transport()
            if current.get("playing"):
                self.click("transport.stop")
                current = self.wait_for("audio timebase setup stops transport", lambda: (
                    value if (value := self.transport()).get("playing") is False else None))
            self.click("workspace.arrange")
            timeline = self.wait_for("timeline available to set nonzero audio insertion position", lambda: (
                item if (item := self.dbg("bounds", objectName="timeline.arrange")).get("visible") is True
                else None))
            view = self.read("timeline.arrange", "visibleStartQuarterNotes", "pixelsPerQuarter",
                             "headerHeight", "snapQuarterNotes")
            x = (target_qn - float(view["visibleStartQuarterNotes"])) * float(view["pixelsPerQuarter"])
            y = float(view["headerHeight"]) / 2
            box = timeline.get("bounds", {})
            require(target_qn > 0 and 0 <= x < float(box.get("width", 0)) and
                    0 <= y < float(box.get("height", 0)) and
                    abs(target_qn / float(view["snapQuarterNotes"]) -
                        round(target_qn / float(view["snapQuarterNotes"]))) < 1e-9,
                    f"非零音频导入位置不在可见吸附网格：target={target_qn}, view={view!r}, bounds={box!r}")
            self.click("timeline.arrange", x=x, y=y)
            positioned = self.wait_for("real QHD timeline header click seeks nonzero playhead", lambda: (
                value if abs(float((value := self.transport()).get("playheadQuarterNotes", -1)) -
                             target_qn) < 1e-9 and value.get("playing") is False else None))
            result = {
                "target_qn": target_qn, "transport": positioned, "timeline_transform": view,
                "timeline_bounds": box, "click_local": {"x": x, "y": y},
            }
            self.record("gui_seek_nonzero_position_for_audio_import", result)
            return result

        def set_bpm(target: float, label: str) -> dict[str, Any]:
            before_summary, before_project, _ = self.snapshot("audio-timebase-" + label + "-bpm-before")
            before_bpm = bpm_at(before_project)
            if abs(before_bpm - target) < 1e-9:
                return {"target_bpm": target, "before_bpm": before_bpm,
                        "after_bpm": before_bpm, "changed": False,
                        "revision": before_summary.get("revision")}
            require(20 <= target <= 400, f"test BPM outside supported range: {target}")
            control = self.wait_for("visible transport BPM Entry for real tempo change", lambda: (
                item if (item := self.dbg("bounds", objectName="transport.bpm")).get("visible") is True
                and item.get("enabled") is True else None))
            self.dbg("doubleClick", objectName="transport.bpm")
            self.wait_for("real double-click opens transport BPM TextInput", lambda: (
                state if (state := self.read("transport.bpm", "editing")).get("editing") is True else None))
            self.dbg("key", objectName="transport.bpm.input", key="A", modifiers=["ctrl"])
            self.dbg("key", objectName="transport.bpm.input", text=f"{target:g}")
            self.dbg("key", objectName="transport.bpm.input", key="Enter")

            def committed() -> dict[str, Any] | None:
                current_summary = self.sdk_summary(self.client, branch="main")
                current_project = self.read_project()
                if abs(bpm_at(current_project) - target) < 1e-9 and \
                        current_summary.get("revision") != before_summary.get("revision"):
                    return {"summary": current_summary, "project": current_project}
                return None

            after = self.wait_for(f"{label}: public BPM Entry commits tempo.set through real UI",
                                  committed, timeout=25)
            after_summary, after_project, after_meta = self.snapshot(
                "audio-timebase-" + label + "-bpm-after")
            display = self.read("transport.bpm", "value", "display", "editing")
            require(abs(float(display.get("value", "nan")) - target) < 1e-9 and
                    abs(float(display.get("display", "nan")) - target) < 1e-9,
                    f"{label}: displayed BPM did not follow the committed tempo: {display!r}")
            result = {
                "target_bpm": target, "before_bpm": before_bpm,
                "after_bpm": bpm_at(after_project), "changed": True,
                "entry": control, "display": display,
                "revision_before": before_summary.get("revision"),
                "revision_after": after_summary.get("revision"),
                "project": after_project, "snapshot": after_meta["snapshot"],
            }
            self.record("gui_tempo_change_for_audio_timebase_" + label, result)
            return result

        def require_source_range(clip: dict[str, Any], expected: tuple[int, int],
                                 label: str) -> None:
            actual = (int(clip.get("source_start_frame", -1)),
                      int(clip.get("source_end_frame", -1)))
            require(actual == expected,
                    f"{label}: timebase/BPM action changed the native source cut: "
                    f"expected={expected!r}, actual={actual!r}, clip={clip!r}")

        def require_same_frame_interval(before: dict[str, Any], after: dict[str, Any],
                                        label: str) -> None:
            require(abs(int(before["start_frame"]) - int(after["start_frame"])) <= 1 and
                    abs(int(before["end_frame"]) - int(after["end_frame"])) <= 1,
                    f"{label}: mode switch failed to preserve current project-frame interval "
                    f"within one frame: before={before!r}, after={after!r}")

        def switch_mode(target: str, label: str) -> dict[str, Any]:
            before_summary, before_project, before_meta = self.snapshot(
                "audio-timebase-" + label + "-before")
            before_clip = clip_by_id(before_project, clip_id)
            require(before_clip is not None, f"{label}: selected clip disappeared before toggle")
            require(before_clip.get("timebase") != target,
                    f"{label}: requested mode {target} is already active; no toggle would occur")
            before_interval = clip_interval(before_project, before_clip)
            source_range = (int(before_clip.get("source_start_frame", -1)),
                            int(before_clip.get("source_end_frame", -1)))
            name = "audio.timebase." + target
            button = self.wait_for(f"{label}: public {target} timebase Pad visible/enabled", lambda: (
                item if (item := self.dbg("bounds", objectName=name)).get("visible") is True
                and item.get("enabled") is True else None))
            require(float(button.get("width", 0)) > 0 and float(button.get("height", 0)) > 0,
                    f"{label}: timebase Pad has zero bounds: {button!r}")
            self.click(name)

            def committed() -> dict[str, Any] | None:
                summary = self.sdk_summary(self.client, branch="main")
                project = self.read_project()
                clip = clip_by_id(project, clip_id)
                if clip and clip.get("timebase") == target and \
                        summary.get("revision") != before_summary.get("revision"):
                    return {"summary": summary, "project": project, "clip": clip}
                return None

            committed_state = self.wait_for(
                f"{label}: real timebase Pad dispatches a new clip.update revision",
                committed, timeout=25)
            after_summary, after_project, after_meta = self.snapshot(
                "audio-timebase-" + label + "-after")
            after_clip = clip_by_id(after_project, clip_id)
            require(after_clip is not None, f"{label}: clip missing after timebase toggle")
            after_interval = clip_interval(after_project, after_clip)
            require_same_frame_interval(before_interval, after_interval, label)
            require_source_range(after_clip, source_range, label)
            ui = assert_editor_state(target, after_project, after_clip,
                                     *source_range, label=label)
            result = {
                "target": target, "button_bounds": button.get("bounds"),
                "revision_before": before_summary.get("revision"),
                "revision_after": after_summary.get("revision"),
                "revision_locked_before": before_meta.get("revision"),
                "revision_after_snapshot": after_meta.get("revision"),
                "before_clip": before_clip, "after_clip": after_clip,
                "before_interval": before_interval, "after_interval": after_interval,
                "source_range": source_range, "displayed_selection": ui,
                "transaction": "one real Pad click; one committed clip.update revision",
            }
            self.record("gui_audio_timebase_switch_" + label, result)
            self.capture("audio-timebase-" + label)
            return {
                "before_summary": before_summary, "before_project": before_project,
                "before_clip": before_clip, "before_interval": before_interval,
                "after_summary": after_summary, "after_project": after_project,
                "after_clip": after_clip, "after_interval": after_interval,
                "source_range": source_range, "ui": ui,
            }

        initial_summary, initial_project, _ = self.snapshot("audio-timebase-new-project")
        require(int(initial_project.get("sample_rate", 0)) == 48_000,
                f"audio-timebase regression requires a 48k project: {initial_project.get('sample_rate')!r}")
        if abs(bpm_at(initial_project) - 120.0) > 1e-9:
            set_bpm(120.0, "fixture-setup-120")
        initial_project = self.read_project()
        require(abs(bpm_at(initial_project) - 120.0) < 1e-9,
                f"audio-timebase fixture requires the 120 BPM baseline: {initial_project.get('tempo_map')!r}")
        playhead = seek_playhead(4.0)
        imported = self.import_fixture("audio", label="timebase-audio")
        project, clip, track, asset = (imported["project"], imported["clip"],
                                       imported["track"], imported["asset"])
        require(fixture["sha256"] == str(asset.get("content_hash", "")).lower() and
                int(asset.get("sample_rate", 0)) == 44_100 and
                int(asset.get("frames", 0)) == self.fixture_frames and
                int(project.get("sample_rate", 0)) == 48_000 and track.get("kind") == "audio",
                f"audio-timebase fixture is not the expected ordinary 44.1k→48k clip: "
                f"fixture={fixture!r}, asset={asset!r}, track={track!r}, "
                f"sample_rate={project.get('sample_rate')!r}")
        clip_id = str(clip.get("id", ""))
        initial_interval = clip_interval(project, clip)
        require(clip.get("timebase") == "absolute" and
                int(clip.get("source_start_frame", -1)) == 0 and
                int(clip.get("source_end_frame", -1)) == self.fixture_frames and
                initial_interval["start_frame"] > 0 and
                abs(initial_interval["start_frame"] - frame_at_qn(project, 4.0)) <= 1,
                f"ordinary UI import did not create an absolute audio clip at nonzero QN 4: "
                f"clip={clip!r}, interval={initial_interval!r}, playhead={playhead!r}")
        self.record("audio_timebase_nonzero_absolute_import", {
            "fixture": fixture, "project_rate": project.get("sample_rate"),
            "source_rate": asset.get("sample_rate"), "asset_frames": asset.get("frames"),
            "track_id": track.get("id"), "track_kind": track.get("kind"),
            "clip_id": clip_id, "playhead": playhead,
            "clip": clip, "interval": initial_interval,
            "revision": imported.get("revision"),
        })
        open_audio_clip_ui(project, clip, "initial")
        assert_editor_state("absolute", project, clip, 0, self.fixture_frames,
                            "initial imported selection")

        trim = self.trim_audio_waveform(imported, undo_after=False, editor_open=True)
        require(trim is not None, "audio-timebase source trim fixture did not return its committed state")
        trimmed_project = trim["project_after_trim"]
        trimmed_clip = trim["clip_after_trim"]
        source_start = int(trimmed_clip.get("source_start_frame", 0))
        source_end = int(trimmed_clip.get("source_end_frame", 0))
        require(0 < source_start < source_end == self.fixture_frames,
                f"real waveform trim must retain a nonzero source cut and original end: {trimmed_clip!r}")
        source_range = (source_start, source_end)
        trimmed_interval = clip_interval(trimmed_project, trimmed_clip)
        expected_trim_duration = math.floor(
            (source_end - source_start) * 48_000 / 44_100 + 0.5)
        require(abs(trimmed_interval["duration_frames"] - expected_trim_duration) <= 1,
                f"absolute trim duration is not the source interval at native playback rate: "
                f"clip={trimmed_clip!r}, interval={trimmed_interval!r}, "
                f"expected_frames={expected_trim_duration}")
        trimmed_ui = assert_editor_state("absolute", trimmed_project, trimmed_clip,
                                         source_start, source_end, "committed waveform trim")
        self.record("audio_timebase_trimmed_source_selection", {
            "clip_id": clip_id, "source_range": source_range,
            "source_rate": 44_100, "project_rate": 48_000,
            "native_duration_seconds": (source_end - source_start) / 44_100,
            "absolute_duration_frames": trimmed_interval["duration_frames"],
            "displayed_selection": trimmed_ui,
            "trim_revision": trim["revision_after_trim"],
            "trim_drag": trim["drag"], "waveform_preview": trim["preview"],
        })
        self.capture("audio-timebase-01-absolute-trimmed")

        undo_before_summary, undo_before_project, _ = self.snapshot(
            "audio-timebase-single-undo-before")
        undo_before_clip = clip_by_id(undo_before_project, clip_id)
        require(undo_before_clip is not None and undo_before_clip.get("timebase") == "absolute",
                f"single-Undo probe must begin with the trimmed absolute clip: {undo_before_clip!r}")
        undo_before_digest = project_content_digest(undo_before_project)
        undo_probe = switch_mode("musical", "single-toggle-undo-probe")
        self.click("edit.undo")

        def undo_restored() -> dict[str, Any] | None:
            summary = self.sdk_summary(self.client, branch="main")
            current = self.read_project()
            current_clip = clip_by_id(current, clip_id)
            if current_clip and current_clip.get("timebase") == "absolute" and \
                    summary.get("revision") != undo_probe["after_summary"].get("revision") and \
                    project_content_digest(current) == undo_before_digest:
                return {"summary": summary, "project": current, "clip": current_clip}
            return None

        self.wait_for("one GUI Undo restores exactly the pre-toggle audio clip content",
                      undo_restored, timeout=25)
        undo_summary, undo_project, undo_meta = self.snapshot("audio-timebase-single-undo-after")
        undo_clip = clip_by_id(undo_project, clip_id)
        require(undo_clip is not None and undo_project.get("parent_revision_id") ==
                undo_probe["after_project"].get("revision_id") and
                undo_summary.get("revision") != undo_probe["after_summary"].get("revision") and
                project_content_digest(undo_project) == undo_before_digest,
                f"one Undo was not one append-only transaction restoring the pre-toggle content: "
                f"before={undo_before_summary!r}, toggled={undo_probe['after_project'].get('revision_id')!r}, "
                f"undo={undo_project.get('revision_id')!r}/{undo_project.get('parent_revision_id')!r}")
        require_source_range(undo_clip, source_range, "single toggle Undo")
        undo_ui = assert_editor_state("absolute", undo_project, undo_clip,
                                      *source_range, label="single toggle Undo")
        self.record("gui_audio_timebase_single_toggle_undo", {
            "revision_before_toggle": undo_before_summary.get("revision"),
            "revision_after_toggle": undo_probe["after_summary"].get("revision"),
            "revision_after_one_undo": undo_summary.get("revision"),
            "undo_parent_revision": undo_project.get("parent_revision_id"),
            "content_digest_before": undo_before_digest,
            "content_digest_after_undo": project_content_digest(undo_project),
            "one_undo_restored_exact_content": True,
            "source_range": source_range, "displayed_selection": undo_ui,
            "snapshot": undo_meta["snapshot"],
        })
        self.capture("audio-timebase-02-single-undo-restored")

        to_musical = switch_mode("musical", "absolute-to-musical")
        musical_project = to_musical["after_project"]
        musical_clip = to_musical["after_clip"]
        musical_start = qn(musical_clip.get("start"))
        musical_end = musical_start + qn(musical_clip.get("length"))
        musical_interval_at_120 = clip_interval(musical_project, musical_clip)
        require(abs(musical_start - 4.0) <= 1e-9 and
                abs(musical_interval_at_120["start_frame"] -
                    trimmed_interval["start_frame"]) <= 1 and
                abs(musical_interval_at_120["end_frame"] -
                    trimmed_interval["end_frame"]) <= 1,
                f"absolute→musical conversion failed to preserve the current QN/frame interval: "
                f"clip={musical_clip!r}, interval={musical_interval_at_120!r}")
        bpm_90 = set_bpm(90.0, "musical-lock")
        musical_90_project, musical_90_clip = bpm_90["project"], clip_by_id(
            bpm_90["project"], clip_id)
        require(musical_90_clip is not None and musical_90_clip.get("timebase") == "musical",
                f"BPM change changed the musical clip's mode: {musical_90_clip!r}")
        musical_interval_at_90 = clip_interval(musical_90_project, musical_90_clip)
        require(abs(qn(musical_90_clip.get("start")) - musical_start) <= 1e-9 and
                abs(qn(musical_90_clip.get("length")) - (musical_end - musical_start)) <= 1e-9 and
                abs(musical_interval_at_90["start_frame"] -
                    musical_interval_at_120["start_frame"]) > 1 and
                abs(musical_interval_at_90["end_frame"] -
                    musical_interval_at_120["end_frame"]) > 1,
                f"musical mode must preserve beat endpoints but move project frames with BPM: "
                f"120={musical_interval_at_120!r}, 90={musical_interval_at_90!r}, "
                f"clip={musical_90_clip!r}")
        require_source_range(musical_90_clip, source_range, "musical BPM change")
        musical_90_ui = assert_editor_state("musical", musical_90_project, musical_90_clip,
                                            *source_range, label="musical mode at 90 BPM")
        self.record("audio_timebase_musical_beats_locked_across_bpm", {
            "bpm_change": bpm_90, "beat_start_qn": musical_start,
            "beat_end_qn": musical_end,
            "interval_at_120": musical_interval_at_120,
            "interval_at_90": musical_interval_at_90,
            "source_range_preserved": source_range,
            "displayed_selection": musical_90_ui,
        })
        self.capture("audio-timebase-03-musical-90-bpm")

        to_absolute = switch_mode("absolute", "musical-to-absolute-at-90")
        absolute_90_project = to_absolute["after_project"]
        absolute_90_clip = to_absolute["after_clip"]
        absolute_90_interval = clip_interval(absolute_90_project, absolute_90_clip)
        require(abs(int(absolute_90_clip.get("absolute_frame_anchor", -1)) -
                    musical_interval_at_90["start_frame"]) <= 1 and
                abs(int(absolute_90_clip.get("absolute_frame_anchor", -1)) +
                    int(absolute_90_clip.get("absolute_duration_frames", 0)) -
                    musical_interval_at_90["end_frame"]) <= 1,
                f"musical→absolute conversion did not lock its current frame endpoints: "
                f"clip={absolute_90_clip!r}, interval={absolute_90_interval!r}")
        locked_anchor = int(absolute_90_clip["absolute_frame_anchor"])
        locked_duration = int(absolute_90_clip["absolute_duration_frames"])
        bpm_120 = set_bpm(120.0, "absolute-lock")
        absolute_120_project = bpm_120["project"]
        absolute_120_clip = clip_by_id(absolute_120_project, clip_id)
        require(absolute_120_clip is not None and
                absolute_120_clip.get("timebase") == "absolute" and
                int(absolute_120_clip.get("absolute_frame_anchor", -1)) == locked_anchor and
                int(absolute_120_clip.get("absolute_duration_frames", -1)) == locked_duration,
                f"absolute mode must retain exact project frame anchor/duration after BPM change: "
                f"before={absolute_90_clip!r}, after={absolute_120_clip!r}")
        absolute_120_interval = clip_interval(absolute_120_project, absolute_120_clip)
        require_same_frame_interval(absolute_90_interval, absolute_120_interval,
                                    "absolute mode BPM 90→120")
        require(abs(absolute_120_interval["start_qn"] -
                    absolute_90_interval["start_qn"]) > 1e-6,
                f"absolute frames remained locked but the displayed beat position did not move: "
                f"before={absolute_90_interval!r}, after={absolute_120_interval!r}")
        require_source_range(absolute_120_clip, source_range, "absolute BPM change")
        absolute_120_ui = assert_editor_state("absolute", absolute_120_project,
                                              absolute_120_clip, *source_range,
                                              label="absolute mode at 120 BPM")
        self.record("audio_timebase_project_frames_locked_across_bpm", {
            "bpm_change": bpm_120, "locked_anchor_frame": locked_anchor,
            "locked_duration_frames": locked_duration,
            "interval_at_90": absolute_90_interval,
            "interval_at_120": absolute_120_interval,
            "source_range_preserved": source_range,
            "displayed_selection": absolute_120_ui,
        })
        self.capture("audio-timebase-04-absolute-120-bpm")

        def session_identity() -> tuple[str, str]:
            client = self.client
            require(client is not None and client.client_id and client.session_id,
                    "project Save As/Open began without an authenticated old SDK session")
            return client.client_id, client.session_id

        def ui_project_ready(expected_revision: str | None = None, *,
                             require_engine_active: bool = True) -> dict[str, Any] | None:
            stats = self.dbg("stats")
            project_stats = stats.get("controller", {}).get("project", {})
            engine_stats = stats.get("engine", {})
            revision = str(project_stats.get("revisionId", ""))
            if project_stats.get("loading") is not False or not revision:
                return None
            if require_engine_active and engine_stats.get("active_revision") != revision:
                return None
            if expected_revision is not None and revision != expected_revision:
                return None
            return {
                "project": project_stats,
                "engine_active_revision": engine_stats.get("active_revision"),
            }


        target = self.saved_project_path
        require(not target.exists() or
                (target.is_dir() and not any(target.iterdir())),
                f"Save As target exists and is not an empty private directory: {target}")
        before_save_summary, before_save_project, before_save_meta = self.snapshot(
            "audio-timebase-before-save-as")
        save_old_client_id, save_old_session_id = session_identity()
        require(before_save_summary.get("id") == initial_summary.get("id") and
                before_save_summary.get("revision") == absolute_120_project.get("revision_id"),
                f"Save As fixture head changed before the UI path action: "
                f"before={before_save_summary!r}, project={absolute_120_project.get('revision_id')!r}")
        self.trigger_project_action("saveAs")
        self.wait_for("audio-timebase Save As path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed_save = self.read("source.path", "text")
        require(typed_save.get("text") == str(target),
                f"audio-timebase Save As used the wrong real path: {typed_save!r}")
        self.click("source.submit")
        self.capture("audio-timebase-save-as-submitted")
        latest_save_state: dict[str, Any] = {}

        def save_as_ready() -> dict[str, Any] | None:
            stats = self.dbg("stats")
            project_stats = stats.get("controller", {}).get("project", {})
            engine_stats = stats.get("engine", {})
            latest_save_state.clear()
            latest_save_state.update({
                "target_is_dir": target.is_dir(),
                "manifest_exists": (target / "project.json").is_file(),
                "asset_exists": (target / "assets" / fixture["sha256"]).is_file(),
                "project": project_stats,
                "engine_active_revision": engine_stats.get("active_revision"),
            })
            if not latest_save_state["target_is_dir"] or \
                    not latest_save_state["manifest_exists"] or \
                    not latest_save_state["asset_exists"]:
                return None
            return ui_project_ready(require_engine_active=False)

        try:
            save_ui_state = self.wait_for(
                "real Save As wrote the exact target and DebugBridge reports a loaded project",
                save_as_ready, timeout=45)
        except Exception as error:
            self.record("audio_timebase_save_as_wait_diagnostics", {
                "error": str(error), "typed_path": typed_save.get("text"),
                "target": str(target), "last_state": latest_save_state,
            })
            self.capture("audio-timebase-save-as-wait-failure")
            raise
        saved_ui_path = self.current_project_path_via_open_dialog()
        require(saved_ui_path == target.resolve(),
                f"Save As did not set the exact current GUI project path: {saved_ui_path!s} != {target.resolve()!s}")
        saved_manifest = json.loads((target / "project.json").read_text(encoding="utf-8"))
        saved_manifest_id = str(saved_manifest.get("projectId", ""))
        require(saved_manifest_id, f"Save As manifest omitted projectId: {saved_manifest!r}")

        self.record("gui_audio_timebase_save_as_path_committed", {
            "typed_path": typed_save.get("text"), "current_ui_path": str(saved_ui_path),
            "target_directory": str(target), "manifest_project_id": saved_manifest_id,
            "project": save_ui_state["project"],
            "engine_active_revision": save_ui_state["engine_active_revision"],
            "project_manifest": str(target / "project.json"),
            "copied_asset": str(target / "assets" / fixture["sha256"]),
        })
        self.capture("audio-timebase-05-save-as-path-committed")
        self.reconnect_gateway_after_project_replacement(
            action="save-as", previous_project_id=str(before_save_summary.get("id", "")),
            previous_revision=str(before_save_summary.get("revision", "")),
            old_client_id=save_old_client_id, old_session_id=save_old_session_id,
            expected_project_id=saved_manifest_id,
            expected_revision=str(save_ui_state["project"].get("revisionId", "")),
            require_project_id_change=False, project_stats=save_ui_state["project"])

        saved_summary, saved_project, saved_meta = self.snapshot("audio-timebase-save-as")
        saved_clip = clip_by_id(saved_project, clip_id)
        require(saved_clip is not None and saved_clip.get("timebase") == "absolute" and
                int(saved_project.get("sample_rate", 0)) == 48_000 and
                fixture["sha256"] in {
                    str(item.get("content_hash", "")).lower()
                    for item in saved_project.get("assets", [])},
                f"audio-timebase Save As did not preserve the target project/clip/asset: "
                f"project={saved_project!r}, clip={saved_clip!r}")
        require_source_range(saved_clip, source_range, "Save As clone")
        self.capture("audio-timebase-06-save-as-snapshot")

        # Open the saved clone from a different, clean GUI project so that the
        # subsequent Open is a real replacement, even when its head is identical.
        spacer_project = self.confirm_new_project(
            str(saved_project.get("id", "")), evidence_prefix="audio-timebase-spacer")
        spacer_summary = self.sdk_summary(self.client, branch="main")
        require(spacer_project.get("id") != saved_project.get("id") and
                spacer_summary.get("id") == spacer_project.get("id"),
                f"Open spacer is not a distinct fresh project: "
                f"spacer={spacer_project.get('id')!r}, saved={saved_project.get('id')!r}")
        open_old_client_id, open_old_session_id = session_identity()
        self.record("audio_timebase_clean_spacer_before_open", {
            "spacer_project_id": spacer_project.get("id"),
            "spacer_revision": spacer_summary.get("revision"),
            "saved_project_id": saved_project.get("id"),
            "saved_revision": saved_summary.get("revision"),
            "saved_path": str(target),
        })
        self.trigger_project_action("open")
        self.wait_for("audio-timebase Open Project path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed_open = self.read("source.path", "text")
        require(typed_open.get("text") == str(target),
                f"audio-timebase Open used a path other than the exact Save As target: {typed_open!r}")
        self.click("source.submit")
        open_ui_state = self.wait_for(
            "real Open loaded the exact Save As head in the fresh spacer context",
            lambda: ui_project_ready(str(saved_summary.get("revision", "")),
                                     require_engine_active=False), timeout=45)
        opened_ui_path = self.current_project_path_via_open_dialog()
        require(opened_ui_path == target.resolve(),
                f"Open did not load the exact Save As GUI path: {opened_ui_path!s} != {target.resolve()!s}")
        reopened_manifest = json.loads((target / "project.json").read_text(encoding="utf-8"))
        require(str(reopened_manifest.get("projectId", "")) == str(saved_project.get("id", "")),
                f"Open target manifest identity differs from saved project: "
                f"manifest={reopened_manifest!r}, summary={saved_project.get('id')!r}")

        self.record("gui_audio_timebase_open_exact_path", {
            "typed_path": typed_open.get("text"), "current_ui_path": str(opened_ui_path),
            "target_directory": str(target),
            "manifest_project_id": reopened_manifest.get("projectId"),
            "project": open_ui_state["project"],
            "engine_active_revision": open_ui_state["engine_active_revision"],
            "saved_revision": saved_summary.get("revision"),
            "spacer_project_id": spacer_project.get("id"),
        })

        self.reconnect_gateway_after_project_replacement(
            action="open-clone", previous_project_id=str(spacer_project.get("id", "")),
            previous_revision=str(spacer_summary.get("revision", "")),
            old_client_id=open_old_client_id, old_session_id=open_old_session_id,
            expected_project_id=str(saved_project.get("id", "")),
            expected_revision=str(saved_summary.get("revision", "")),
            require_project_id_change=True, project_stats=open_ui_state["project"])

        reopened_summary, reopened_project, reopened_meta = self.snapshot(
            "audio-timebase-reopened")
        reopened_clip = clip_by_id(reopened_project, clip_id)
        require(reopened_clip is not None and
                reopened_clip.get("timebase") == "absolute" and
                int(reopened_clip.get("absolute_frame_anchor", -1)) == locked_anchor and
                int(reopened_clip.get("absolute_duration_frames", -1)) == locked_duration and
                int(reopened_clip.get("source_start_frame", -1)) == source_start and
                int(reopened_clip.get("source_end_frame", -1)) == source_end and
                int(reopened_project.get("sample_rate", 0)) == 48_000 and
                abs(bpm_at(reopened_project) - 120.0) < 1e-9,
                f"Save As/reopen lost exact timebase/source/tempo fields: "
                f"clip={reopened_clip!r}, project_rate={reopened_project.get('sample_rate')!r}, "
                f"tempo={reopened_project.get('tempo_map')!r}")
        reopened_asset = next(item for item in reopened_project.get("assets", [])
                              if str(item.get("content_hash", "")).lower() == fixture["sha256"])
        require(int(reopened_asset.get("sample_rate", 0)) == 44_100 and
                int(reopened_asset.get("frames", 0)) == self.fixture_frames and
                project_content_digest(saved_project) == project_content_digest(reopened_project),
                f"Save As/reopen changed source metadata or project content: "
                f"asset={reopened_asset!r}, saved={project_content_digest(saved_project)}, "
                f"reopened={project_content_digest(reopened_project)}")
        open_audio_clip_ui(reopened_project, reopened_clip, "reopened")
        reopened_ui = assert_editor_state("absolute", reopened_project, reopened_clip,
                                          source_start, source_end,
                                          "exact saved project reopened")
        final_transport = self.transport()
        require(final_transport.get("playing") is False,
                f"audio-timebase regression must not start transport: {final_transport!r}")
        self.record("gui_audio_timebase_save_as_reopen_exact_positions", {
            "target_directory": str(target), "target_exists": target.is_dir(),
            "files": sorted(path.name for path in target.iterdir()),
            "save_as_path_typed_in_ui": typed_save.get("text"),
            "open_path_typed_in_ui": typed_open.get("text"),
            "project_id": reopened_project.get("id"),
            "clip_id": clip_id, "asset_hash": fixture["sha256"],
            "sample_rate_project": reopened_project.get("sample_rate"),
            "sample_rate_source": reopened_asset.get("sample_rate"),
            "timebase": reopened_clip.get("timebase"),
            "source_range": [source_start, source_end],
            "absolute_anchor_frame": locked_anchor,
            "absolute_duration_frames": locked_duration,
            "interval": clip_interval(reopened_project, reopened_clip),
            "displayed_selection": reopened_ui,
            "revision_before_save_as": before_save_meta.get("revision"),
            "revision_after_save_as": saved_meta.get("revision"),
            "revision_after_reopen": reopened_meta.get("revision"),
            "bpm_120_revision": bpm_120.get("after_bpm"),
            "transport": final_transport,
        })
        self.capture("audio-timebase-07-reopened-selection")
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

    def verify_take_switch_clean_stop(self, source_project: dict[str, Any],
                                      selected_input: dict[str, Any],
                                      record_start: dict[str, Any],
                                      start_time: float) -> tuple[dict[str, Any], dict[str, Any]]:
        """Prove the ordinary Record-stop path commits one valid take before the conflict probe."""
        require(self.client is not None, "Python SDK 未连接")
        before_summary = self.sdk_summary(self.client, branch="main")
        before_revision = str(before_summary.get("revision", ""))
        require(source_project.get("id") == before_summary.get("id") and
                source_project.get("revision_id") == before_revision,
                f"Clean-stop Take did not start from the current main head: "
                f"{source_project.get('id')!r}/{source_project.get('revision_id')!r} "
                f"!= {before_summary.get('id')!r}/{before_revision!r}")
        before_counts = project_counts(source_project)
        before_notes = sum(len(pattern.get("notes", [])) for pattern in source_project.get("patterns", []))
        before_pattern_ids = set(pattern_control_data(source_project))
        active_take = self.wait_for("first real Take captured notes and controllers before Stop", lambda: (
            take if (take := next((item for item in self.midi_take_states()
                                   if item.get("status") == "recording" and
                                   int(item.get("note_count", 0)) >= 4 and
                                   int(item.get("control_count", 0)) > 0), None)) else None), timeout=12)
        require(active_take.get("project_id") == before_summary.get("id") and
                active_take.get("base_revision") == before_revision,
                f"Clean-stop Take did not freeze its starting project identity/head: {active_take!r}")
        remaining = max(0.0, 5.2 - (time.monotonic() - start_time))
        if remaining:
            time.sleep(remaining)
        record_end = self.transport()
        require(record_end.get("playing") is True and record_end.get("loopEnabled") is True and
                float(record_end.get("playheadQuarterNotes", 0)) !=
                float(record_start.get("playheadQuarterNotes", 0)),
                f"Clean-stop Take did not span advancing loop playback: "
                f"start={record_start!r}, end={record_end!r}")
        active_at_stop = next((item for item in self.midi_take_states()
                               if item.get("id") == active_take.get("id")), None)
        require(active_at_stop is not None and active_at_stop.get("status") == "recording" and
                int(active_at_stop.get("note_count", 0)) >= 4 and
                int(active_at_stop.get("control_count", 0)) > 0,
                f"Clean-stop Take lost its real note/controller capture before Stop: {active_at_stop!r}")
        self.click("transport.record")
        self.wait_for("first real Record stop turned off the recording control", lambda: (
            value if (value := self.read("transport.record", "checked")).get("checked") is False else None))

        def committed() -> tuple[dict[str, Any], dict[str, Any]] | None:
            summary = self.sdk_summary(self.client, branch="main")
            revision = str(summary.get("revision", ""))
            if not revision or revision == before_revision:
                return None
            project = self.sdk_project(self.client, branch="main", revision=revision)
            counts = project_counts(project)
            notes = sum(len(pattern.get("notes", [])) for pattern in project.get("patterns", []))
            if counts["patterns"] != before_counts["patterns"] + 1 or notes <= before_notes:
                return None
            return summary, project

        accepted_summary, accepted_project = self.wait_for(
            "ordinary Record Stop auto-committed exactly one new Take Pattern",
            committed, timeout=20)
        def take_removed_after_commit() -> dict[str, Any] | None:
            states = self.midi_take_states()
            return {"states": states} if not any(item.get("id") == active_take.get("id")
                                                for item in states) else None

        settled_states = self.wait_for(
            "successful Stop removed the auto-committed Take plan", take_removed_after_commit, timeout=12)
        accepted_meta, _, accepted_snapshot = self.snapshot("take-switch-clean-stop-committed")
        require(accepted_summary.get("id") == before_summary.get("id") and
                accepted_meta.get("revision") == accepted_summary.get("revision") and
                accepted_project.get("revision_id") == accepted_summary.get("revision"),
                f"Clean Stop changed project identity or returned an inconsistent head: "
                f"{accepted_summary!r}, {accepted_meta!r}")
        after_counts = project_counts(accepted_project)
        require(after_counts["patterns"] == before_counts["patterns"] + 1 and
                after_counts["clips"] == before_counts["clips"] + 1 and
                all(after_counts[key] == before_counts[key]
                    for key in before_counts if key not in {"patterns", "clips"}),
                f"One ordinary Take Stop changed an unexpected number of project objects: "
                f"{before_counts!r} -> {after_counts!r}")
        new_patterns = [pattern for pattern in accepted_project.get("patterns", [])
                        if str(pattern.get("id", "")) not in before_pattern_ids]
        require(len(new_patterns) == 1, f"Clean Stop did not create exactly one new Pattern: {new_patterns!r}")
        pattern = new_patterns[0]
        notes = pattern.get("notes", [])
        require(isinstance(notes, list) and notes and
                all(isinstance(note, dict) and isinstance(note.get("id"), str) and note.get("id") and
                    type(note.get("pitch")) is int and 0 <= note["pitch"] <= 127 and
                    type(note.get("channel")) is int and 0 <= note["channel"] <= 15 and
                    type(note.get("velocity")) in (int, float) and math.isfinite(note["velocity"]) and
                    0.0 < note["velocity"] <= 1.0 and
                    point_time(note.get("start")) >= 0 and point_time(note.get("length")) > 0
                    for note in notes) and
                len({note["id"] for note in notes}) == len(notes),
                f"Clean-stop Pattern does not contain valid captured MIDI note data: {pattern!r}")
        new_clips = [clip for clip in accepted_project.get("clips", [])
                     if str(clip.get("id", "")) not in
                     {str(item.get("id", "")) for item in source_project.get("clips", [])}]
        require(len(new_clips) == 1 and new_clips[0].get("pattern_id") == pattern.get("id") and
                new_clips[0].get("track_id") == active_take.get("track_id"),
                f"Clean-stop Take Pattern is not linked by exactly one clip on its frozen track: "
                f"{new_clips!r}, {active_take!r}")
        control_observation = observe_recorded_midi_controls(source_project, accepted_project)
        require(control_observation["pattern_id"] == pattern.get("id") and
                control_observation["midi_control_count"] > 0 and
                int(active_take.get("control_count", 0)) > 0,
                f"Clean-stop Take did not preserve captured MIDI controller data: "
                f"{active_take!r}, {control_observation!r}")
        self.record("gui_take_switch_clean_stop_auto_commits_one_valid_pattern", {
            "take_id": active_take.get("id"), "take_state_before_stop": active_at_stop,
            "source_project_id": before_summary.get("id"),
            "source_revision": before_revision, "committed_revision": accepted_summary.get("revision"),
            "source_counts": before_counts, "committed_counts": after_counts,
            "new_pattern_id": pattern.get("id"), "new_pattern_note_count": len(notes),
            "new_clip": new_clips[0], "controller_data": control_observation,
            "settled_take_states": settled_states, "record_start_transport": record_start,
            "record_end_transport": record_end, "selected_private_input": selected_input,
            "committed_project_snapshot": accepted_snapshot,
        })
        self.capture("midi-switch-00-clean-stop-created-one-pattern")
        return accepted_summary, accepted_project

    def save_as_copy_via_gui(self, target: Path, *, previous_path: Path | None = None) -> dict[str, Any]:
        if target.exists():
            require(target.is_dir() and not any(target.iterdir()),
                    f"拒绝覆盖已有 Save As 目标：{target}")
        require(target.resolve().is_relative_to(self.private.resolve()),
                f"refusing to Save As outside this run's private tree: {target}")
        previous_ui_path = (previous_path.expanduser().resolve(strict=True) if previous_path is not None
                            else self.current_project_path_via_open_dialog())
        require(previous_ui_path.is_relative_to(self.private.resolve()) and
                (previous_ui_path / "project.json").is_file() and
                previous_ui_path != target.resolve(),
                f"Save As requires a distinct existing private source path: "
                f"source={previous_ui_path}, target={target.resolve()}")
        status_before_save = str(self.read("status.message", "text").get("text", ""))
        before_summary = self.sdk_summary(self.client, branch="main")
        before_revision = str(before_summary.get("revision", ""))
        old_client_id, old_session_id = self.client.client_id, self.client.session_id
        require(old_client_id and old_session_id,
                "Save As began without an authenticated pre-action SDK session")
        self.trigger_project_action("saveAs")
        self.wait_for("take-target Save As real path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed = self.read("source.path", "text")
        require(typed.get("text") == str(target), f"Take target Save As path input differs: {typed!r}")
        self.click("source.submit")

        def saved_files_ready() -> bool:
            return (target.is_dir() and (target / "project.json").is_file() and
                    any((target / "objects").glob("*.json")))

        self.wait_for("GUI Save As writes a complete private project bundle",
                      saved_files_ready, timeout=45)
        path_observations: list[dict[str, Any]] = []

        def read_save_as_root() -> tuple[Path, str]:
            ui_path = self.current_project_path_via_open_dialog()
            status = str(self.read("status.message", "text").get("text", ""))
            stats = self.dbg("stats")
            path_observations.append({
                "path": str(ui_path), "status_message": status, "frame": stats.get("frame"),
            })
            return ui_path, status

        def fail_save_as_root_presentation(reason: str, path: Path, status: str) -> None:
            stats = self.dbg("stats")
            self.record("gui_save_as_root_presentation_failure", {
                "reason": reason, "typed_target": typed.get("text"),
                "target_path": str(target.resolve()), "previous_path": str(previous_ui_path),
                "last_actual_path": str(path), "last_status_message": status,
                "status_before_save_as": status_before_save,
                "path_observations": path_observations,
                "target_bundle_complete": saved_files_ready(),
                "controller_project": stats.get("controller", {}).get("project", {}),
                "engine_active_branch": stats.get("engine", {}).get("active_branch"),
                "engine_active_revision": stats.get("engine", {}).get("active_revision"),
            })
            raise AssertionError(
                f"GUI Save As root presentation did not reach its exact target: {reason}; "
                f"typed={typed.get('text')!r}, previous={str(previous_ui_path)!r}, "
                f"last_path={str(path)!r}, status={status!r}")

        actual_ui_path, status_message = read_save_as_root()
        if actual_ui_path != target.resolve():
            if actual_ui_path != previous_ui_path:
                fail_save_as_root_presentation(
                    "Open dialog showed an unexpected project root", actual_ui_path, status_message)
            error_markers = ("另存为失败", "另存为已取消", "试听仍在淡出", "工程操作失败")
            if any(error in status_message for error in error_markers):
                fail_save_as_root_presentation(
                    "Studio reported a Save As error while the source root remained current",
                    actual_ui_path, status_message)
            last_path, last_status = actual_ui_path, status_message

            def target_root_presented() -> dict[str, Any] | None:
                nonlocal last_path, last_status
                last_path, last_status = read_save_as_root()
                if any(error in last_status for error in error_markers):
                    fail_save_as_root_presentation(
                        "Studio reported a Save As error before presenting the target root",
                        last_path, last_status)
                if last_path == target.resolve():
                    return {"path": last_path, "status": last_status}
                if last_path != previous_ui_path:
                    fail_save_as_root_presentation(
                        "Open dialog showed an unexpected project root while waiting for Save As",
                        last_path, last_status)
                return None

            try:
                presentation = self.wait_for(
                    "dismissed and reopened Open dialog presents the completed Save As target path",
                    target_root_presented, timeout=45)
            except TimeoutError as error:
                fail_save_as_root_presentation(
                    f"target path was not presented within the bounded Save As window: {error}",
                    last_path, last_status)
            actual_ui_path = presentation["path"]
            status_message = str(presentation["status"])
        manifest = json.loads((target / "project.json").read_text(encoding="utf-8"))
        expected_project_id = str(manifest.get("projectId", ""))
        require(expected_project_id, f"Save As target project manifest omitted projectId: {manifest!r}")
        ui_stats = self.dbg("stats")
        project_stats = ui_stats.get("controller", {}).get("project", {})
        summary = self.reconnect_gateway_after_project_replacement(
            action="save-as", previous_project_id=str(before_summary.get("id", "")),
            previous_revision=before_revision,
            old_client_id=old_client_id, old_session_id=old_session_id,
            expected_project_id=expected_project_id, expected_revision=None,
            require_project_id_change=False, project_stats=project_stats,
            previous_branch="main", expected_branch="main")
        require(summary.get("id") == expected_project_id,
                f"fresh Save As SDK session disagrees with the exact GUI-selected manifest identity: "
                f"manifest={manifest!r}, summary={summary!r}")
        self.record("gui_save_as_copy_path_and_fresh_session", {
            "typed_path": typed.get("text"), "current_ui_path": str(actual_ui_path),
            "previous_ui_path": str(previous_ui_path),
            "path_observations_after_save_as": path_observations,
            "save_as_status_message": status_message,
            "fresh_sdk_summary_branch": "main", "fresh_sdk_summary": summary,
            "target_project_id": expected_project_id, "saved_revision": summary.get("revision"),
            "manifest": manifest, "old_revision": before_revision,
        })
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
        copy_path = copy_path.resolve()
        require(original_path.is_dir() and (original_path / "project.json").is_file() and
                original_path.is_relative_to(self.private.resolve()),
                f"Refusing to reopen anything but this run's exact private original project: {original_path}")
        require(copy_path.is_dir() and (copy_path / "project.json").is_file() and
                copy_path.is_relative_to(self.private.resolve()) and copy_path != original_path,
                f"Take recovery requires the distinct exact private Save As clone: {copy_path}")
        current_ui_path = self.current_project_path_via_open_dialog()
        require(current_ui_path == copy_path,
                f"Before original-root reopen, GUI was not on the expected Save As clone: "
                f"expected={copy_path}, observed={current_ui_path}")
        old_client = self.client
        previous_summary = self.sdk_summary(old_client, branch="main")
        require(old_client.client_id and old_client.session_id and
                not getattr(old_client, "grant", None),
                "original-root reopen began without a fresh, no-grant Save As SDK session")
        old_client_id, old_session_id = old_client.client_id, old_client.session_id
        previous_project_id = str(previous_summary.get("id", ""))
        previous_revision = str(previous_summary.get("revision", ""))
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

        latest_open_state: dict[str, Any] = {}

        def original_head_active() -> dict[str, Any] | None:
            debug = self.dbg("stats")
            controller = debug.get("controller", {})
            host_project = controller.get("project", {})
            engine = debug.get("engine", {})
            latest_open_state.clear()
            latest_open_state.update({"controller": controller, "engine": engine})
            if (host_project.get("loading") is False and
                    engine.get("graph_compiling") is False and not engine.get("graph_error") and
                    engine.get("active_revision") == source_summary.get("revision") ==
                    host_project.get("revisionId") and
                    engine.get("active_branch") == host_project.get("branchName") == "main"):
                return {"controller": controller, "engine": engine}
            return None

        opened_state = self.wait_for("original path has loaded and adopted the Take's frozen main head",
                                     original_head_active, timeout=40)
        observed_original_path = None
        for _ in range(8):
            observed_original_path = self.current_project_path_via_open_dialog()
            if observed_original_path == original_path:
                break
            time.sleep(0.25)
        require(observed_original_path == original_path,
                f"GUI reopened a different project root: wanted {original_path}, got {observed_original_path}")
        self.reconnect_gateway_after_project_replacement(
            action="take-original-reopen", previous_project_id=previous_project_id,
            previous_revision=previous_revision, old_client_id=old_client_id,
            old_session_id=old_session_id, expected_project_id=str(source_summary.get("id", "")),
            expected_revision=str(source_summary.get("revision", "")),
            require_project_id_change=False,
            project_stats=opened_state["controller"].get("project", {}))
        opened_summary = self.sdk_summary(self.client, branch="main")
        reopened = {"summary": opened_summary, **opened_state}
        require(opened_summary.get("id") == source_summary.get("id") and
                opened_summary.get("revision") == source_summary.get("revision"),
                f"Exact original fresh session did not restore matching branch/head: "
                f"source={source_summary!r}, opened={opened_summary!r}")
        source_branch = str(source_summary.get("branch", source_summary.get("branch_name", "main")))
        opened_branch = str(opened_summary.get("branch", opened_summary.get("branch_name", "main")))
        require(source_branch == opened_branch == "main",
                f"Exact original reopen did not restore the main branch: "
                f"source={source_summary!r}, opened={opened_summary!r}")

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

    def perform_take_switch_public_gui_edit(self, source_project: dict[str, Any],
                                            source_summary: dict[str, Any],
                                            active_take: dict[str, Any]) -> tuple[dict[str, Any], dict[str, Any], dict[str, Any]]:
        """Use the real Synth parameter editor to advance main while a Take is recording."""
        require(self.client is not None, "Python SDK 未连接")
        base_revision = str(source_summary.get("revision", ""))
        require(base_revision and source_project.get("id") == source_summary.get("id") and
                source_project.get("revision_id") == base_revision,
                f"Concurrent GUI edit did not start from the Take's current source head: "
                f"{source_summary!r}, project={source_project.get('revision_id')!r}")
        require(active_take.get("status") == "recording" and
                active_take.get("project_id") == source_summary.get("id") and
                active_take.get("base_revision") == base_revision,
                f"Concurrent public edit requires an active Take frozen at the source head: {active_take!r}")
        synth = find_device(source_project, "synth")
        device_id = str(synth.get("id", ""))
        original_value = self.parameter_value(source_project, device_id, "osc1_level")
        new_value = 0.73 if not math.isclose(original_value, 0.73, abs_tol=1e-9) else 0.74
        entry = f"dialValue:{device_id}/osc1_level"
        entry_bounds = self.dbg("bounds", objectName=entry)
        performance_panel_before_edit = self.dbg("bounds", objectName="performance.panel")
        if entry_bounds.get("visible") is not True or entry_bounds.get("enabled") is not True:
            self.click("dock.rack")
            entry_bounds = self.wait_for("real Synth oscillator level editor visible during Take", lambda: (
                item if (item := self.dbg("bounds", objectName=entry)).get("visible") is True
                and item.get("enabled") is True else None), timeout=12)
        gui_click = self.click(entry)
        input_text = self.dbg("key", objectName=entry + ".input", text=f"{new_value:g}")
        input_submit = self.dbg("key", objectName=entry + ".input", key="Enter")
        after_summary = self.wait_for("real GUI Synth edit advanced main before Take Stop", lambda: (
            summary if (summary := self.sdk_summary(self.client, branch="main")).get("revision") !=
            base_revision else None), timeout=15)
        committed_revision = str(after_summary.get("revision", ""))
        after_project = self.sdk_project(self.client, branch="main", revision=committed_revision)
        require(after_summary.get("id") == source_summary.get("id") and
                after_project.get("id") == source_summary.get("id") and
                after_project.get("revision_id") == committed_revision and
                math.isclose(self.parameter_value(after_project, device_id, "osc1_level"),
                             new_value, abs_tol=1e-9) and
                project_digest(after_project) != project_digest(source_project),
                f"Independent public GUI edit did not persist its sole intended Synth value: "
                f"{after_summary!r}, {self.parameter_value(after_project, device_id, 'osc1_level')!r}")
        performance_panel = self.dbg("bounds", objectName="performance.panel")
        if performance_panel.get("visible") is not True:
            self.click("dock.performance")
            performance_panel = self.wait_for("PerformancePanel restored after GUI edit while Take is active",
                                               lambda: (item if (item := self.dbg(
                                                   "bounds", objectName="performance.panel")).get("visible") is True
                                                        else None), timeout=12)
        still_recording = next((item for item in self.midi_take_states()
                                if item.get("id") == active_take.get("id")), None)
        require(still_recording is not None and still_recording.get("status") == "recording" and
                still_recording.get("project_id") == source_summary.get("id") and
                still_recording.get("base_revision") == base_revision and
                int(still_recording.get("note_count", 0)) >= 4 and
                int(still_recording.get("control_count", 0)) > 0,
                f"Independent GUI edit changed or interrupted the Take frozen at its original head: "
                f"{still_recording!r}")
        result = {
            "edit_route": "real GUI dialValue click, text entry, and Enter on the public main project",
            "take_id": active_take.get("id"), "take_state_after_edit": still_recording,
            "project_id": source_summary.get("id"), "base_revision": base_revision,
            "concurrent_revision": committed_revision, "device_id": device_id,
            "parameter": "osc1_level", "value_before": original_value, "value_after": new_value,
            "control": entry, "control_bounds": entry_bounds,
            "performance_panel_before_edit": performance_panel_before_edit,
            "gui_click": gui_click, "text_entry": input_text, "enter_submit": input_submit,
            "performance_panel_after_edit": performance_panel,
            "project_digest_before": project_digest(source_project),
            "project_digest_after": project_digest(after_project),
        }
        self.record("gui_public_main_edit_committed_during_real_take", result)
        return after_summary, after_project, result

    def verify_take_target_switch(self, source_project: dict[str, Any], selected_input: dict[str, Any],
                                  record_start: dict[str, Any], start_time: float, *,
                                  disconnect_source_during_take: bool = False,
                                  original_project_path: Path | None = None) -> None:
        active_before = self.wait_for("real MIDI Take has captured notes before Save As", lambda: (
            next((item for item in self.midi_take_states()
                  if item.get("status") == "recording" and int(item.get("note_count", 0)) >= 4), None)),
            timeout=12)
        source_summary = self.sdk_summary(self.client, branch="main")
        require(source_project.get("id") == source_summary.get("id") and
                source_project.get("revision_id") == source_summary.get("revision"),
                f"MIDI take source project/head changed before Save As probe: "
                f"{source_project.get('id')!r}/{source_project.get('revision_id')!r} != "
                f"{source_summary.get('id')!r}/{source_summary.get('revision')!r}")
        if not disconnect_source_during_take:
            require(active_before.get("project_id") == source_summary.get("id") and
                    active_before.get("base_revision") == source_summary.get("revision"),
                    f"Second Take did not freeze the clean-stop source head: {active_before!r}, {source_summary!r}")
        source_digest = project_digest(self.read_project())
        require(source_digest == project_digest(source_project),
                "MIDI Take source project read differs from its captured main-head snapshot")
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
        concurrent_edit = None
        edited_summary = None
        edited_project = None
        if not disconnect_source_during_take:
            require(active_after_block is not None and active_after_block.get("status") == "recording",
                    f"Concurrent edit requires the second real Take still recording after blocked Save As: "
                    f"{active_after_block!r}")
            edited_summary, edited_project, concurrent_edit = self.perform_take_switch_public_gui_edit(
                source_project, source_summary, active_after_block)
            active_after_block = concurrent_edit["take_state_after_edit"]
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
        source_after_stop_summary = None
        source_after_stop_project = None
        if disconnect_source_during_take:
            require(retained is not None and is_disconnected_incomplete_take(retained) and
                    int(retained.get("note_count", 0)) >= 4,
                    f"私有 MIDI source 断开后必须留下实际非空 incomplete Take：{settled!r}")
        else:
            require(retained is not None and retained.get("status") in {"stale", "failed"} and
                    bool(retained.get("reason")) and
                    retained.get("submission_attempted") is True and
                    int(retained.get("attempts", 0)) >= 1 and
                    int(retained.get("note_count", 0)) >= 4 and
                    int(retained.get("control_count", 0)) > 0 and
                    retained.get("partial") is False and
                    retained.get("project_id") == source_summary.get("id") and
                    retained.get("branch") == "main" and
                    retained.get("base_revision") == source_summary.get("revision") and
                    retained.get("base_revision") != (edited_summary or {}).get("revision") and
                    isinstance(retained.get("operations"), list) and bool(retained.get("operations")),
                    f"Concurrent public edit did not leave a nonempty attempted frozen-head CAS failure: "
                    f"take={retained!r}, source={source_summary!r}, edited={edited_summary!r}")
            require(edited_summary is not None and edited_project is not None and concurrent_edit is not None,
                    "Take Switch has no recorded authorized public edit evidence")
            source_after_stop_summary = self.sdk_summary(self.client, branch="main")
            source_after_stop_project = self.sdk_project(
                self.client, branch="main", revision=str(source_after_stop_summary.get("revision", "")))
            require(source_after_stop_summary.get("id") == edited_summary.get("id") and
                    source_after_stop_summary.get("revision") == edited_summary.get("revision") and
                    project_digest(source_after_stop_project) == project_digest(edited_project) and
                    self.read("transport.record", "checked").get("checked") is False,
                    "CAS-rejected Stop changed main project data or Save As was reached before recording stopped")
            self.record("gui_take_switch_stop_retained_expected_head_cas_failure", {
                "take_id": retained.get("id"), "take_after_stop": retained,
                "frozen_project_id": retained.get("project_id"),
                "frozen_base_revision": retained.get("base_revision"),
                "source_head_before_edit": source_summary.get("revision"),
                "source_head_after_public_edit": edited_summary.get("revision"),
                "source_head_after_stop": source_after_stop_summary.get("revision"),
                "public_edit": concurrent_edit,
                "main_digest_after_public_edit": project_digest(edited_project),
                "main_digest_after_stop": project_digest(source_after_stop_project),
            })
        self.record("gui_take_stop_completed_before_copy", {
            "take_states_after_stop": settled,
            "transport_after_stop": self.transport(),
            "concurrent_public_edit": concurrent_edit,
            "retained_plan_after_stop": retained,
        })

        # The project clone is created only after the real second Take has stopped.
        require(self.read("transport.record", "checked").get("checked") is False and not target.exists(),
                "Save As clone must not begin while recording or before the stop has settled")
        saved_summary = self.save_as_copy_via_gui(target)
        require(saved_summary.get("id") == source_summary.get("id"),
                f"Save As copy did not preserve project identity: {source_summary!r} -> {saved_summary!r}")
        _, copy_baseline, copy_meta = self.snapshot("take-switch-copy-after-save-as")
        copy_digest = project_digest(copy_baseline)
        copy_bundle_before = self.project_bundle_fingerprint(target)
        expected_copy_revision = (source_after_stop_summary or source_summary).get("revision")
        require(saved_summary.get("revision") == expected_copy_revision and
                copy_meta.get("revision") == expected_copy_revision,
                f"Save As clone did not preserve the settled source head: "
                f"{expected_copy_revision!r} -> {saved_summary!r}/{copy_meta!r}")
        if not disconnect_source_during_take:
            require(source_after_stop_project is not None and
                    copy_digest == project_digest(source_after_stop_project),
                    "Save As clone data differs from the unchanged post-stop source project")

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
        else:
            require(still_retained.get("status") in {"stale", "failed"} and
                    still_retained.get("submission_attempted") is True and
                    bool(still_retained.get("reason")) and
                    still_retained.get("project_id") == retained.get("project_id") and
                    still_retained.get("base_revision") == retained.get("base_revision") and
                    int(still_retained.get("note_count", 0)) == int(retained.get("note_count", 0)) and
                    int(still_retained.get("control_count", 0)) == int(retained.get("control_count", 0)) and
                    still_retained.get("operations") == retained.get("operations"),
                    f"Save As clone did not preserve the nonempty stale CAS Take's frozen identity/plan: "
                    f"{retained!r} -> {still_retained!r}")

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
        def assert_frozen_stale_identity(current: dict[str, Any], previous: dict[str, Any],
                                         label: str) -> None:
            require(current.get("status") == "stale" and bool(current.get("reason")) and
                    current.get("submission_attempted") is True and
                    int(current.get("attempts", 0)) >= int(retained.get("attempts", 0)) and
                    int(current.get("attempts", 0)) <= int(previous.get("attempts", 0)) + 1 and
                    current.get("project_id") == retained.get("project_id") == source_summary.get("id") and
                    current.get("base_revision") == retained.get("base_revision") ==
                    active_before.get("base_revision") and current.get("branch") == "main" and
                    current.get("track_id") == retained.get("track_id") and
                    int(current.get("note_count", 0)) == int(retained.get("note_count", 0)) and
                    int(current.get("control_count", 0)) == int(retained.get("control_count", 0)) and
                    current.get("operations") == retained.get("operations"),
                    f"{label} did not reject while preserving the frozen project/head/Take plan: "
                    f"{retained!r} -> {current!r}")

        def stable_clone_retry_state(previous: dict[str, Any]) -> dict[str, Any]:
            stable = {"signature": None, "since": 0.0}

            def poll() -> dict[str, Any] | None:
                current = next((item for item in self.midi_take_states() if item.get("id") == take_id), None)
                if (not current or current.get("status") != "stale" or not current.get("reason") or
                        current.get("submission_attempted") is not True or
                        int(current.get("attempts", 0)) < int(previous.get("attempts", 0)) or
                        int(current.get("attempts", 0)) > int(previous.get("attempts", 0)) + 1 or
                        int(current.get("note_count", 0)) != int(retained.get("note_count", 0))):
                    stable["signature"] = None
                    return None
                signature = (current.get("status"), current.get("reason"), current.get("attempts"),
                             current.get("submission_attempted"), current.get("base_revision"),
                             current.get("project_id"), current.get("note_count"))
                now = time.monotonic()
                if signature != stable["signature"]:
                    stable["signature"], stable["since"] = signature, now
                    return None
                return current if now - stable["since"] >= 0.25 else None

            return self.wait_for("repeated explicit clone Retry remains stably rejected", poll, timeout=5)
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

        if disconnect_source_during_take:
            action = "retry" if still_retained.get("submission_attempted") else "accept"
            first_retry_bounds = None
        else:
            require(still_retained.get("status") in {"stale", "failed"} and
                    still_retained.get("submission_attempted") is True,
                    f"Expected-head CAS conflict did not expose a retained submitted plan for Retry: "
                    f"{still_retained!r}")
            action = "retry"
            retry_name = f"performance.take.retry.{take_id}"
            first_retry_bounds = self.wait_for(
                "Save As clone exposes the actual enabled Retry control after the retained CAS failure",
                lambda: (item if (item := self.dbg("bounds", objectName=retry_name)).get("visible") is True
                         and item.get("enabled") is True else None), timeout=12)
        attempted_before = int(still_retained.get("attempts", 0))
        clone_retry_clicks: list[dict[str, Any]] = []
        first_clone_retry_click = self.click(f"performance.take.{action}.{take_id}")
        if action == "retry" and not disconnect_source_during_take:
            clone_retry_clicks.append(first_clone_retry_click)
        if disconnect_source_during_take and still_retained.get("status") == "stale":
            after_accept = stable_stale_state(
                attempts=int(still_retained.get("attempts", 0)),
                submission_attempted=bool(still_retained.get("submission_attempted")))
        else:
            after_accept = self.wait_for(f"retained Take {action} rejected against the Save As root", lambda: (
                state if (state := attempt_state(attempted_before, still_retained)) is not None else None), timeout=20)
        if not disconnect_source_during_take:
            assert_frozen_stale_identity(after_accept, still_retained, "first clone Retry")
        first_snapshot_label = ("take-switch-copy-after-clone-retry-1"
                                if action == "retry" else "take-switch-copy-after-accept-attempt")
        _, after_accept_project, after_accept_meta = self.snapshot(first_snapshot_label)
        digest_after_accept = project_digest(after_accept_project)
        require(digest_after_accept == copy_digest and after_accept_meta.get("revision") == copy_meta.get("revision"),
                "Accept/retry of a retained source Take changed the Save As clone")
        clone_bundle_after_first = self.project_bundle_fingerprint(target)
        require(clone_bundle_after_first["sha256"] == copy_bundle_before["sha256"],
                "First clone Accept/Retry changed the Save As bundle")
        if disconnect_source_during_take:
            require(after_accept.get("status") == "stale",
                    f"Clone 上的 Accept/Retry 未将冻结 Take 明确拒绝为 stale：{after_accept!r}")
        self.record("gui_retained_take_rejected_after_save_as", {
            "take_id": take_id, "take_state_after_attempt": after_accept,
            "attempt": action, "actual_clone_retry_click": first_clone_retry_click,
            "actual_retry_control_before_click": first_retry_bounds,
            "copy_revision_before": copy_meta.get("revision"),
            "copy_revision_after": after_accept_meta.get("revision"),
            "copy_digest_before": copy_digest, "copy_digest_after": digest_after_accept,
            "clone_bundle_before": copy_bundle_before,
            "clone_bundle_after_first_attempt": clone_bundle_after_first,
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
        elif action == "retry":
            clone_followup_action = "retry"
            followup_name = f"performance.take.retry.{take_id}"
            followup_bounds = self.wait_for(
                "clone still exposes the actual enabled Retry control for a second click", lambda: (
                    item if (item := self.dbg("bounds", objectName=followup_name)).get("visible") is True
                    and item.get("enabled") is True else None), timeout=12)
            second_clone_retry_click = self.click(followup_name)
            clone_retry_clicks.append(second_clone_retry_click)
            after_retry = stable_clone_retry_state(after_accept)
            assert_frozen_stale_identity(after_retry, after_accept, "second clone Retry")
            clone_followup_state = after_retry
            _, after_repeat_project, after_repeat_meta = self.snapshot(
                "take-switch-copy-after-clone-retry-2")
            digest_after_retry = project_digest(after_repeat_project)
            require(digest_after_retry == copy_digest and
                    after_repeat_meta.get("revision") == copy_meta.get("revision"),
                    "Second explicit Retry changed the Save As clone project data or revision")
            clone_bundle_after_repeat = self.project_bundle_fingerprint(target)
            require(clone_bundle_after_repeat["sha256"] == copy_bundle_before["sha256"] and
                    clone_bundle_after_repeat["sha256"] == clone_bundle_after_first["sha256"],
                    "Second explicit Retry changed the Save As bundle after the first Retry was already rejected")
            retry_bounds = followup_bounds
            after_retry_meta = after_repeat_meta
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
        if not disconnect_source_during_take:
            require(len(clone_retry_clicks) == 2 and clone_followup_action == "retry" and
                    after_retry is not None and after_retry.get("status") == "stale" and
                    after_retry.get("submission_attempted") is True,
                    f"Take Switch did not execute and retain both actual clone Retry rejections: "
                    f"clicks={len(clone_retry_clicks)}, state={after_retry!r}")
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
            "concurrent_public_edit": concurrent_edit,
            "source_head_after_edit": edited_summary.get("revision") if edited_summary else None,
            "source_head_after_stop": source_after_stop_summary.get("revision")
            if source_after_stop_summary else source_summary.get("revision"),
            "take_base_revision": retained.get("base_revision"),
            "actual_clone_retry_clicks": clone_retry_clicks,
            "actual_clone_retry_click_count": len(clone_retry_clicks),
            "clone_bundle_after_first_attempt": clone_bundle_after_first,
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
            if disconnect_source_during_take:
                self.verify_take_target_switch(
                    project, selected, record_start, start_time,
                    disconnect_source_during_take=True,
                    original_project_path=original_project_path)
            else:
                clean_summary, clean_project = self.verify_take_switch_clean_stop(
                    project, selected, record_start, start_time)
                continued_transport = self.wait_for(
                    "transport continues after clean Take Stop", lambda: (
                        value if (value := self.transport()).get("playing") is True and
                        value.get("loopEnabled") is True else None), timeout=8)
                self.click("transport.record")
                self.wait_for("second real Take started after the successful clean Stop", lambda: (
                    value if (value := self.read("transport.record", "checked")).get("checked") is True else None))
                second_record_start = self.transport()
                second_start_time = time.monotonic()
                self.wait_for("second Take froze the clean-stop revision", lambda: (
                    take if (take := next((item for item in self.midi_take_states()
                                           if item.get("status") == "recording" and
                                           item.get("project_id") == clean_summary.get("id") and
                                           item.get("base_revision") == clean_summary.get("revision")), None))
                    else None), timeout=12)
                self.record("gui_take_switch_second_real_take_started", {
                    "clean_stop_revision": clean_summary.get("revision"),
                    "clean_stop_project_id": clean_summary.get("id"),
                    "second_record_start_transport": second_record_start,
                    "transport_after_first_stop": continued_transport,
                    "selected_private_input": selected,
                })
                self.verify_take_target_switch(
                    clean_project, selected, second_record_start, second_start_time,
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
        original_pattern_control_data = pattern_control_data(project)

        def accepted() -> bool:
            current = self.read_project()
            return sum(len(pattern.get("notes", [])) for pattern in current.get("patterns", [])) > before_notes

        if not accept_controls:
            self.wait_for("GUI Record stop auto-committed its ready PipeWire MIDI Take", accepted, timeout=20)
            _, accepted_project, accepted_meta = self.snapshot("midi-take-auto-committed")
            accepted_notes = sum(len(pattern.get("notes", [])) for pattern in accepted_project.get("patterns", []))
            control_observation = observe_recorded_midi_controls(project, accepted_project)
            self.capture("midi-03-take-auto-committed")
            self.click("edit.undo")

            def auto_commit_undone() -> bool:
                current = self.read_project()
                return sum(len(pattern.get("notes", [])) for pattern in current.get("patterns", [])) == before_notes

            self.wait_for("GUI Undo reversed the automatically committed MIDI Take", auto_commit_undone, timeout=20)
            _, undone_project, undone_meta = self.snapshot("midi-take-auto-commit-undo")
            undone_control_data = pattern_control_data(undone_project)
            require(undone_control_data == original_pattern_control_data,
                    "GUI Undo did not restore the original patterns' exact MIDI control data")
            self.record("gui_pipewire_midi_take_auto_commit_and_undo", {
                "take_id": None, "source_node": MIDI_NODE,
                "record_duration_seconds": round(time.monotonic() - start_time, 3),
                "record_start_transport": record_start, "record_end_transport": record_end,
                "pattern_note_count_before": before_notes,
                "pattern_note_count_after_auto_commit": accepted_notes,
                "committed_pattern_midi_controls": control_observation,
                "pattern_note_count_after_undo": sum(len(p.get("notes", [])) for p in undone_project.get("patterns", [])),
                "original_pattern_control_data_restored_after_undo": True,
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
        control_observation = observe_recorded_midi_controls(project, accepted_project)
        require(accepted_notes > before_notes,
                f"Take accept did not produce audible instrument-pattern note data: {before_notes} -> {accepted_notes}")
        self.capture("midi-03-take-accepted")
        self.click("edit.undo")

        def undone() -> bool:
            current = self.read_project()
            return sum(len(pattern.get("notes", [])) for pattern in current.get("patterns", [])) == before_notes

        self.wait_for("GUI Undo reversed the single accepted MIDI Take transaction", undone, timeout=20)
        _, undone_project, undone_meta = self.snapshot("midi-take-undo")
        undone_control_data = pattern_control_data(undone_project)
        require(undone_control_data == original_pattern_control_data,
                "GUI Undo did not restore the original patterns' exact MIDI control data")
        self.record("gui_pipewire_midi_take_accept_and_undo", {
            "take_id": take_id, "source_node": MIDI_NODE,
            "record_duration_seconds": round(time.monotonic() - start_time, 3),
            "record_start_transport": record_start, "record_end_transport": record_end,
            "pattern_note_count_before_accept": before_notes,
            "committed_pattern_midi_controls": control_observation,
            "pattern_note_count_after_accept": accepted_notes,
            "original_pattern_control_data_restored_after_undo": True,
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

    def live_branch_state(self, branch: str, revision: str) -> dict[str, Any] | None:
        stats = self.dbg("stats")
        project = stats.get("controller", {}).get("project", {})
        engine = stats.get("engine", {})
        if (project.get("loading") is False and
                project.get("branchName") == branch and project.get("revisionId") == revision and
                engine.get("active_branch") == branch and engine.get("active_revision") == revision and
                engine.get("graph_compiling") is False and not engine.get("graph_error")):
            return {"project": project, "engine": engine}
        return None

    def cli_branch_snapshot(self, project_path: Path, branch: str, *, label: str,
                            expected_revision: str | None = None) -> dict[str, Any]:
        root = project_path.expanduser()
        require(not root.is_symlink(),
                f"refusing standalone CLI access through a symlinked project root: {root}")
        root = root.resolve(strict=True)
        require(root.is_dir() and (root / "project.json").is_file() and
                root.is_relative_to(self.private.resolve()),
                f"refusing standalone CLI snapshot outside this run's private project root: {root}")
        cli_value = os.environ.get("DIVISI_WORKFLOW_CLI_BINARY", "")
        cli = Path(cli_value).expanduser() if cli_value else BINARY.with_name("divisi-cli")
        require(not cli_value or Path(cli_value).expanduser().is_absolute(),
                "DIVISI_WORKFLOW_CLI_BINARY must be an absolute path")
        cli = cli.resolve()
        require(cli.is_file() and os.access(cli, os.X_OK),
                f"standalone divisi-cli is unavailable for immutable branch evidence: {cli}")
        env = os.environ.copy()
        private_removals = {
            "GIT_PAT", "GIT_CREDENTIALS", "GIT_CREDENTIALS_FILE", "CREDENTIALS",
            "CREDENTIALS_FILE", "GITHUB_TOKEN", "GH_TOKEN", "GITLAB_TOKEN",
            "AZURE_DEVOPS_EXT_PAT", "GIT_ASKPASS", "SSH_ASKPASS", "GIT_CONFIG_COUNT",
            "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_GLOBAL", "GIT_CONFIG_SYSTEM",
        }
        for key in tuple(env):
            if key in private_removals or key.startswith(("GIT_CONFIG_KEY_", "GIT_CONFIG_VALUE_")):
                env.pop(key, None)
        env.update({
            "HOME": str(self.private / "home"), "TMPDIR": str(self.private),
            "XDG_CONFIG_HOME": str(self.private / "xdg" / "config"),
            "XDG_DATA_HOME": str(self.private / "xdg" / "data"),
            "XDG_CACHE_HOME": str(self.private / "xdg" / "cache"),
            "XDG_STATE_HOME": str(self.private / "xdg" / "state"),
        })
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS",
                    "PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR",
                    "PIPEWIRE_CONFIG_PREFIX", "PIPEWIRE_CONFIG_NAME", "DIVISI_SOCKET",
                    "DIVISI_PRIVATE_BUS", "DIVISI_PRIVATE_ROOT", "DIVISI_PRIVATE_PIPEWIRE",
                    "DIVISI_PRIVATE_MIDI"):
            env.pop(key, None)
        command = [str(cli), "snapshot", "--project", str(root), "--branch", branch]
        completed = subprocess.run(command, cwd=ROOT, env=env, text=True, encoding="utf-8",
                                   capture_output=True, timeout=120, check=False)
        require(completed.returncode == 0,
                f"read-only divisi-cli snapshot failed for {branch!r} in {root}: "
                f"exit={completed.returncode}, stderr={completed.stderr[-2000:]!r}")
        try:
            project = json.loads(completed.stdout)
        except json.JSONDecodeError as error:
            raise AssertionError(
                f"read-only divisi-cli snapshot was not one JSON document: {error}") from error
        require(isinstance(project, dict) and isinstance(project.get("revision_id"), str) and
                project.get("revision_id"),
                f"read-only divisi-cli snapshot omitted revision_id: {project!r}")
        if expected_revision is not None:
            require(project.get("revision_id") == expected_revision,
                    f"read-only CLI branch head changed: expected={expected_revision!r}, "
                    f"observed={project.get('revision_id')!r}")
        safe_label = "".join(char if char.isalnum() or char in "_-" else "_"
                             for char in label)
        artifact = self.write_json("inspect-cli-" + safe_label + ".json", project)
        self.record("standalone_cli_private_branch_snapshot:" + label, {
            "project_root": str(root), "branch": branch,
            "revision": project.get("revision_id"), "project_id": project.get("id"),
            "artifact": artifact, "command": command,
            "read_only": True, "credential_environment_removed": True,
        })
        return project

    def assert_private_branch_unavailable(self, branch: str, *, label: str) -> None:
        require(self.client is not None and not getattr(self.client, "grant", None),
                f"{label}: fresh no-grant anonymous SDK session is unavailable")
        from divisi.sdk import DivisiError

        branch_rows = self.client.branches().get("branches", [])
        visible = next((item for item in branch_rows if item.get("name") == branch), None)
        require(visible is None,
                f"{label}: fresh anonymous SDK unexpectedly lists the old private branch: {visible!r}")
        try:
            self.client.inspect(branch=branch, object="summary")
        except DivisiError as error:
            require(error.code == "PERMISSION_DENIED",
                    f"{label}: private branch should be denied, not {error.code!r}: {error.as_dict()!r}")
            denied = error.as_dict()
        else:
            raise AssertionError(f"{label}: fresh anonymous SDK read the private branch {branch!r}")
        self.record("fresh_anonymous_session_private_branch_denied:" + label, {
            "branch": branch, "visible_branch_entry": visible,
            "listed_branches": [item.get("name") for item in branch_rows],
            "denial": denied, "grant_reused": False,
        })

    def delivery_branch_context(self, branch: str, revision: str, project_path: Path,
                                screenshot_name: str) -> dict[str, Any]:
        self.click("dock.delivery")
        panel = self.wait_for("DeliveryPanel visibly mounted for the active Studio branch", lambda: (
            item if (item := self.dbg("bounds", objectName="delivery.panel")).get("visible") is True
            and item.get("width", 0) > 0 and item.get("height", 0) > 0 else None), timeout=15)
        active = self.wait_for("delivery context uses the live branch/head", lambda: (
            state if (state := self.live_branch_state(branch, revision)) is not None else None), timeout=30)
        state = self.read("delivery.panel", "visible", "sampleRate", "rangeMode", "exportName", "packScope")
        branch_snapshot = self.cli_branch_snapshot(
            project_path, branch, label=screenshot_name, expected_revision=revision)
        require(state.get("visible") is True,
                f"DeliveryPanel did not remain visible for branch context: {state!r}")
        screenshot = self.capture(screenshot_name)
        result = {
            "branch": branch, "revision": revision,
            "standalone_cli_branch_snapshot": {
                "project_id": branch_snapshot.get("id"),
                "revision": branch_snapshot.get("revision_id"),
                "parameter_cutoff": next((item.get("parameters", {}).get("cutoff")
                                          for item in branch_snapshot.get("devices", [])
                                          if item.get("id") == "demo.chord_bus.filter"), None),
            },
            "panel": state, "panel_bounds": panel.get("bounds"), "studio": active["project"],
            "active_graph": {"branch": active["engine"].get("active_branch"),
                             "revision": active["engine"].get("active_revision")},
            "header_visual_evidence": screenshot,
            "header_machine_readback": False,
            "header_note": "DeliveryPanel's branch/revision Ink has no objectName; retained real GUI screenshot, no OCR; active Studio branch/head and read-only CLI branch snapshot were checked.",
        }
        self.record("delivery_panel_visible_for_active_branch", result)
        return result

    def run_gui_branch_delivery_export(self, project_path: Path, branch: str, revision: str,
                                       project_id: str, project_sample_rate: int) -> dict[str, Any]:
        require(not project_path.is_symlink(),
                f"refusing GUI branch export through a symlinked project path: {project_path}")
        root = project_path.resolve(strict=True)
        require(root.is_relative_to(self.private.resolve()) and (root / "project.json").is_file(),
                f"refusing GUI branch export evidence outside the exact private project: {root}")
        live_before = self.live_branch_state(branch, revision)
        require(live_before is not None,
                f"GUI export must begin on the exact reopened Live branch/head: {branch!r}/{revision!r}")
        panel_bounds = self.wait_for("DeliveryPanel controls visible for a bounded branch export", lambda: (
            item if (item := self.dbg("bounds", objectName="delivery.panel")).get("visible") is True
            and item.get("width", 0) > 0 and item.get("height", 0) > 0 else None), timeout=15)
        panel = self.read("delivery.panel", "sampleRate", "endFrameText", "rangeMode")

        panel_rect = panel_bounds.get("bounds")
        require(isinstance(panel_rect, dict) and
                all(key in panel_rect for key in ("x", "y", "width", "height")),
                f"DeliveryPanel bounds did not provide a viewport for real export controls: "
                f"{panel_bounds!r}")

        def control_in_panel(name: str) -> dict[str, Any] | None:
            item = self.dbg("bounds", objectName=name)
            rect = item.get("bounds")
            if item.get("visible") is not True or not isinstance(rect, dict):
                return None
            try:
                inside = (
                    float(rect["x"]) >= float(panel_rect["x"]) and
                    float(rect["y"]) >= float(panel_rect["y"]) and
                    float(rect["x"]) + float(rect["width"]) <=
                    float(panel_rect["x"]) + float(panel_rect["width"]) and
                    float(rect["y"]) + float(rect["height"]) <=
                    float(panel_rect["y"]) + float(panel_rect["height"]))
            except (KeyError, TypeError, ValueError):
                return None
            return item if inside else None

        def record_export_unavailable(control: str) -> dict[str, Any]:
            cli_snapshot = self.cli_branch_snapshot(
                root, branch, label="gui-export-control-unavailable-" + control,
                expected_revision=revision)
            screenshot = self.capture("working-branch-08-delivery-export-unavailable")
            evidence = {
                "status": "not_practical",
                "reason": "named real export control is not fully visible inside the DeliveryPanel viewport; "
                          "DebugBridge has no mouse-wheel operation, so no off-screen control was activated",
                "control": control, "delivery_panel_bounds": panel_rect,
                "active_graph": live_before,
                "standalone_cli_private_branch_snapshot": {
                    "project_id": cli_snapshot.get("id"),
                    "revision": cli_snapshot.get("revision_id"),
                    "parameter_cutoff": self.parameter_value(
                        cli_snapshot, "demo.chord_bus.filter", "cutoff"),
                },
                "screenshot": screenshot, "fallback": "read-only local divisi-cli --branch snapshot",
            }
            self.record("saved_working_branch_gui_export_not_practical", evidence)
            return evidence

        if control_in_panel("delivery.range.frames") is None:
            return record_export_unavailable("delivery.range.frames")
        sample_rate = int(panel.get("sampleRate", 0))
        project_end = int(str(panel.get("endFrameText", "0")))
        require(8000 <= sample_rate <= 384000 and sample_rate == project_sample_rate and
                project_end > 0,
                f"DeliveryPanel has no bounded project-rate range for a small export: "
                f"expected_rate={project_sample_rate}, panel={panel!r}")
        end_frame = min(project_end, sample_rate * 4)
        require(end_frame > 0, f"invalid small export end frame: {end_frame}")

        output_parent = self.private / "home" / "Documents" / "workflow-branch-delivery"
        output_parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        output_name = "working-branch-" + self.run_id
        destination = output_parent / output_name
        require(not destination.exists(),
                f"refusing to overwrite existing private delivery export: {destination}")

        self.click("delivery.range.frames")
        for control in ("delivery.startFrame", "delivery.endFrame",
                        "delivery.outputParent", "delivery.outputName"):
            if control_in_panel(control) is None:
                return record_export_unavailable(control)
        self.edit_entry("delivery.startFrame", "0")
        self.edit_entry("delivery.endFrame", str(end_frame))
        self.edit_entry("delivery.outputParent", str(output_parent))
        self.edit_entry("delivery.outputName", output_name)
        configured = self.read("delivery.panel", "rangeMode", "startFrameText",
                               "endFrameText", "sampleRate", "validRange",
                               "exportMasterMix", "outputParent", "exportName")
        require(configured.get("rangeMode") == "frames" and
                str(configured.get("startFrameText")) == "0" and
                str(configured.get("endFrameText")) == str(end_frame) and
                configured.get("sampleRate") == sample_rate and
                configured.get("validRange") is True and
                configured.get("exportMasterMix") is True and
                configured.get("outputParent") == str(output_parent) and
                configured.get("exportName") == output_name,
                f"real DeliveryPanel settings did not read back as requested: {configured!r}")
        start_button = control_in_panel("delivery.startExport")
        if start_button is None:
            return record_export_unavailable("delivery.startExport")
        require(start_button.get("enabled") is True,
                f"real DeliveryPanel export button is visible but disabled for validated settings: "
                f"{self.dbg('bounds', objectName='delivery.startExport')!r}, "
                f"settings={configured!r}")
        self.click("delivery.startExport")

        def export_finished() -> dict[str, Any] | None:
            status = self.read("delivery.status", "text")
            error = self.read("delivery.error", "text")
            status_text = str(status.get("text", ""))
            error_text = str(error.get("text", ""))
            manifest_path = destination / "manifest.json"
            if error_text or status_text == "导出完成。":
                return {"status": status_text, "error": error_text,
                        "manifest_exists": manifest_path.is_file()}
            return None

        completed = self.wait_for("actual private GUI export finishes", export_finished,
                                  timeout=180)
        require(completed["status"] == "导出完成。" and not completed["error"] and
                completed["manifest_exists"] and destination.is_dir(),
                f"GUI branch export did not complete successfully: {completed!r}, "
                f"destination={destination}")
        manifest_path = destination / "manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        require(manifest.get("project_id") == project_id and
                manifest.get("revision_id") == revision and
                manifest.get("start_frame") == 0 and
                manifest.get("end_frame") == end_frame and
                manifest.get("sample_rate") == sample_rate,
                f"GUI export manifest is not pinned to the reopened branch/head and requested range: "
                f"manifest={manifest!r}, branch={branch!r}, revision={revision!r}")
        mix = next((item for item in manifest.get("artifacts", [])
                    if item.get("kind") == "stereo_mix"), None)
        require(isinstance(mix, dict) and float(mix.get("peak", 0)) > 0 and
                float(mix.get("rms", 0)) > 0,
                f"GUI export omitted a nonzero stereo master mix: {manifest.get('artifacts')!r}")
        mix_name = Path(str(mix.get("file_name", "")))
        require(mix_name.name == str(mix.get("file_name", "")) and mix_name.name,
                f"GUI export mix file name is not a safe child path: {mix!r}")
        mix_path = destination / mix_name
        require(mix_path.is_file() and mix_path.stat().st_size > 44,
                f"GUI export stereo mix artifact is missing or empty: {mix!r}")
        wav_bytes = mix_path.read_bytes()
        require(wav_bytes[:4] == b"RIFF" and wav_bytes[8:12] == b"WAVE",
                f"GUI export mix is not a RIFF/WAVE file: {mix_path}")
        format_chunk: bytes | None = None
        audio_chunk: bytes | None = None
        offset = 12
        while offset + 8 <= len(wav_bytes):
            chunk_id = wav_bytes[offset:offset + 4]
            chunk_size = struct.unpack_from("<I", wav_bytes, offset + 4)[0]
            start, end = offset + 8, offset + 8 + chunk_size
            require(end <= len(wav_bytes),
                    f"GUI export WAV has a truncated {chunk_id!r} chunk: {mix_path}")
            if chunk_id == b"fmt ":
                format_chunk = wav_bytes[start:end]
            elif chunk_id == b"data":
                audio_chunk = wav_bytes[start:end]
            offset = end + (chunk_size & 1)
        require(format_chunk is not None and len(format_chunk) >= 16 and audio_chunk is not None,
                f"GUI export WAV omitted its format or audio data chunk: {mix_path}")
        format_code, channels, wav_rate, _, block_align, bits = struct.unpack_from(
            "<HHIIHH", format_chunk, 0)
        if format_code == 0xFFFE and len(format_chunk) >= 40:
            format_code = struct.unpack_from("<I", format_chunk, 24)[0]
        require(block_align > 0 and len(audio_chunk) % block_align == 0,
                f"GUI export WAV block alignment is invalid: "
                f"format={format_code}/{bits}, block_align={block_align}")
        if format_code == 3 and bits == 32:
            nonzero_samples = any(
                math.isfinite(sample[0]) and sample[0] != 0.0
                for sample in struct.iter_unpack("<f", audio_chunk))
        elif format_code == 1 and bits == 8:
            nonzero_samples = any(sample != 0x80 for sample in audio_chunk)
        elif format_code == 1 and bits == 16:
            nonzero_samples = any(sample[0] != 0
                                  for sample in struct.iter_unpack("<h", audio_chunk))
        elif format_code == 1 and bits == 24:
            nonzero_samples = any(audio_chunk)
        elif format_code == 1 and bits == 32:
            nonzero_samples = any(sample[0] != 0
                                  for sample in struct.iter_unpack("<i", audio_chunk))
        else:
            raise AssertionError(
                f"GUI export WAV uses an unsupported encoding for sample verification: "
                f"format={format_code}, bits={bits}, manifest={manifest.get('wavEncoding')!r}")
        wave_state = {
            "format_code": format_code, "channels": channels, "sample_rate": wav_rate,
            "bits_per_sample": bits, "frames": len(audio_chunk) // block_align,
            "nonzero_samples": nonzero_samples,
        }
        require(wave_state["channels"] == 2 and
                wave_state["sample_rate"] == sample_rate and
                wave_state["frames"] == end_frame and wave_state["nonzero_samples"],
                f"GUI export's stereo mix WAV did not contain nonzero rendered samples: "
                f"manifest_artifact={mix!r}, wav={wave_state!r}")
        screenshot = self.capture("working-branch-08-delivery-export")
        status_bounds = self.dbg("bounds", objectName="status.message")
        status_message_state = self.read("status.message", "text")
        status_message = str(status_message_state.get("text", ""))
        require(status_bounds.get("visible") is True and status_bounds.get("width", 0) > 0 and
                "client cannot read the requested branch or revision" not in status_message,
                f"anonymous private-branch denial leaked into the visible Studio status.message after GUI export: "
                f"bounds={status_bounds!r}, text={status_message!r}")
        result = {
            "branch": branch, "revision": revision, "project_id": project_id,
            "project_root": str(root), "active_graph_before_export": live_before,
            "project_sample_rate": project_sample_rate, "delivery_sample_rate": sample_rate,
            "delivery_panel_bounds": panel_bounds.get("bounds"),
            "start_button_bounds": start_button.get("bounds"),
            "output_directory": str(destination), "manifest_path": str(manifest_path),
            "manifest": manifest, "stereo_mix_artifact": mix,
            "wav": wave_state, "screenshot": screenshot,
            "human_status_message": status_message,
            "human_status_bounds": status_bounds.get("bounds"),
            "anonymous_branch_denial_not_echoed": True,
            "export_status": completed["status"],
            "command": "real DeliveryPanel GUI export; no CLI mutation or synthetic UI state",
        }
        self.record("saved_working_branch_gui_export_nonzero_mix", result)
        return result

    def saved_working_branch(self) -> None:
        require(self.client is not None, "Python SDK 未连接")
        client = self.client
        main_summary = self.sdk_summary(client, branch="main")
        main_revision = str(main_summary.get("revision", ""))
        main_project = self.sdk_project(client, branch="main", revision=main_revision)
        require(main_revision and main_project.get("id") == main_summary.get("id"),
                f"addressed SDK did not read the demo main head: {main_summary!r}")
        source_path = self.current_project_path_via_open_dialog()
        source_manifest_path = source_path / "project.json"
        source_manifest_before = source_manifest_path.read_bytes()
        source_manifest = json.loads(source_manifest_before)
        require(str(source_manifest.get("projectId", "")) == str(main_summary.get("id", "")),
                f"GUI source root and addressed SDK main project identities differ: "
                f"path={source_path}, manifest={source_manifest!r}, summary={main_summary!r}")
        source_manifest_sha = hashlib.sha256(source_manifest_before).hexdigest()
        main_digest = project_digest(main_project)
        branch_name = "workflow-working-" + str(self.evidence.get("run_id", "run")).replace("-", "")[-12:]
        addressed_identity = str(client.client_identity)
        require(addressed_identity, "addressed SDK client identity is empty")
        branch_result = client.branch(
            branch_name, from_revision=main_revision, private=True,
            idempotency_key="workflow-working-branch-" + str(self.evidence.get("run_id", "run")))
        require(str(branch_result.get("head_revision", "")) == main_revision,
                f"private working branch was not created at the exact main head: {branch_result!r}")
        initial_branch_project = self.sdk_project(client, branch=branch_name)
        require(project_digest(initial_branch_project) == main_digest,
                "private working branch initial snapshot differs from demo main")
        branch_rows = client.branches().get("branches", [])
        branch_row = next((item for item in branch_rows if item.get("name") == branch_name), None)
        require(branch_row is not None and branch_row.get("head_revision") == main_revision,
                f"addressed SDK branch list does not contain the private base branch: {branch_rows!r}")
        device_id = "demo.chord_bus.filter"
        device = next((item for item in main_project.get("devices", [])
                       if item.get("id") == device_id), None)
        require(device is not None, f"demo main project lacks the addressed cutoff device {device_id!r}")
        track = find_owner(main_project, device_id)
        original_cutoff = self.parameter_value(main_project, device_id, "cutoff")
        edited_cutoff = original_cutoff + 1000.0 if original_cutoff <= 19000.0 else original_cutoff - 1000.0
        require(edited_cutoff != original_cutoff and 0.0 < edited_cutoff <= 20000.0,
                f"demo cutoff does not admit a safe private branch edit: {original_cutoff!r}")
        self.record("sdk_private_working_branch_created_from_demo_main", {
            "sdk_client_identity": addressed_identity,
            "sdk_client_id": client.client_id, "sdk_session_id": client.session_id,
            "sdk_scope": client.scope, "source_path": str(source_path),
            "source_project_id": main_summary.get("id"), "main_revision": main_revision,
            "main_project_digest": main_digest, "branch": branch_name,
            "branch_response": branch_result, "branch_list_entry": branch_row,
            "branch_initial_digest": project_digest(initial_branch_project),
            "source_manifest_sha256": source_manifest_sha,
            "device_id": device_id, "track_id": track.get("id"),
            "cutoff_before": original_cutoff, "cutoff_target": edited_cutoff,
        })

        self.click("sidebar.collaboration")
        self.wait_for("Collaboration branch refresh control visible", lambda: (
            item if (item := self.dbg("bounds", objectName="branch.refresh")).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        self.click("branch.refresh")
        switch_name = "branch.switch:" + branch_name
        switch_bounds = self.wait_for("private SDK branch appears in Studio's visible branch list", lambda: (
            item if (item := self.dbg("bounds", objectName=switch_name)).get("visible") is True
            and item.get("enabled") is True else None), timeout=20)
        self.capture("working-branch-01-private-branch-visible")
        self.click(switch_name)
        selected = self.wait_for("Studio adopted the private working branch at its base head", lambda: (
            state if (state := self.live_branch_state(branch_name, main_revision)) is not None else None),
            timeout=40)
        self.record("gui_studio_selected_private_working_branch", {
            "branch": branch_name, "base_revision": main_revision,
            "switch_control": switch_bounds.get("bounds"), "adopted": selected,
        })
        if self.read("sidebar.collaboration", "checked").get("checked") is True:
            self.click("sidebar.collaboration")

        self.click("workspace.arrange")
        track_name = "track:" + str(track.get("id", ""))
        row = self.wait_for("demo chord bus row visible for a real Studio parameter edit", lambda: (
            item if (item := self.dbg("bounds", objectName=track_name)).get("visible") is True
            and item.get("width", 0) > 0 and item.get("height", 0) > 0 else None), timeout=15)
        self.click(track_name, x=min(19.0, float(row.get("width", 0)) * 0.06),
                   y=float(row.get("height", 0)) / 2)
        selected_track = self.wait_for("working branch owner track selected by real row click", lambda: (
            value if (value := self.read(track_name, "current")).get("current") is True else None))
        self.click("workspace.rack")
        chain_name = "chain.device:" + device_id
        self.wait_for("working branch filter is selectable in Rack", lambda: (
            item if (item := self.dbg("bounds", objectName=chain_name)).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        self.click(chain_name)
        cutoff_entry = "dialValue:" + device_id + "/cutoff"
        self.wait_for("working branch filter Cutoff entry is visible", lambda: (
            item if (item := self.dbg("bounds", objectName=cutoff_entry)).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        self.capture("working-branch-02-before-gui-edit")
        self.edit_entry(cutoff_entry, str(edited_cutoff))

        def edited_branch_live() -> dict[str, Any] | None:
            summary = self.sdk_summary(client, branch=branch_name)
            revision = str(summary.get("revision", ""))
            if not revision or revision == main_revision:
                return None
            project = self.sdk_project(client, branch=branch_name, revision=revision)
            if not math.isclose(self.parameter_value(project, device_id, "cutoff"),
                                edited_cutoff, abs_tol=1e-9):
                return None
            live = self.live_branch_state(branch_name, revision)
            return {"summary": summary, "project": project, "live": live} if live else None

        edited = self.wait_for("real Studio Cutoff edit commits and becomes the active branch graph",
                               edited_branch_live, timeout=35)
        working_head = str(edited["summary"].get("revision", ""))
        main_after_edit = self.sdk_summary(client, branch="main")
        main_project_after_edit = self.sdk_project(client, branch="main",
                                                    revision=str(main_after_edit.get("revision", "")))
        require(main_after_edit.get("revision") == main_revision and
                project_digest(main_project_after_edit) == main_digest,
                f"Studio branch edit changed or promoted the source main head: "
                f"before={main_summary!r}, after={main_after_edit!r}")
        edited_rows = client.branches().get("branches", [])
        edited_branch_row = next((item for item in edited_rows if item.get("name") == branch_name), None)
        require(edited_branch_row is not None and edited_branch_row.get("head_revision") == working_head,
                f"working branch list head differs from the actual committed UI edit: {edited_branch_row!r}")
        self.record("gui_working_branch_edit_isolated_from_main", {
            "branch": branch_name, "base_revision": main_revision, "working_revision": working_head,
            "device_id": device_id, "track_selection": selected_track,
            "cutoff_before": original_cutoff, "cutoff_after": self.parameter_value(
                edited["project"], device_id, "cutoff"),
            "main_revision_after_edit": main_after_edit.get("revision"),
            "main_project_digest_before": main_digest,
            "main_project_digest_after": project_digest(main_project_after_edit),
            "active_graph": edited["live"], "branch_list_entry": edited_branch_row,
        })
        self.capture("working-branch-03-ui-edit-committed")
        source_cli_branch = self.cli_branch_snapshot(
            source_path, branch_name, label="source-branch-after-ui-edit",
            expected_revision=working_head)
        source_cli_main = self.cli_branch_snapshot(
            source_path, "main", label="source-main-before-save-as",
            expected_revision=main_revision)
        require(source_cli_branch.get("id") == main_summary.get("id") and
                source_cli_main.get("id") == main_summary.get("id") and
                self.parameter_value(source_cli_branch, device_id, "cutoff") == edited_cutoff,
                f"read-only source CLI branch/main identity or GUI-committed cutoff differs: "
                f"branch={source_cli_branch!r}, main={source_cli_main!r}")
        delivery_before_save = self.delivery_branch_context(
            branch_name, working_head, source_path,
            "working-branch-04-delivery-before-save-as")

        target = self.private / "home" / "Documents" / "workflow-working-branch.divisi"
        require(not target.exists(), f"refusing to overwrite the working-branch Save As target: {target}")
        saved_summary = self.save_as_copy_via_gui(target, previous_path=source_path)
        require(saved_summary.get("id") == main_summary.get("id") and
                saved_summary.get("revision") == main_revision,
                f"Save As did not retain the exact project identity/main head on the fresh main-only SDK session: "
                f"expected={main_summary.get('id')!r}/{main_revision!r}, got={saved_summary!r}")
        saved_state = self.wait_for("Save As keeps the working branch and head adopted by Live", lambda: (
            state if (state := self.live_branch_state(branch_name, working_head)) is not None else None),
            timeout=30)
        saved_main_summary = self.sdk_summary(self.client, branch="main")
        saved_main_project = self.sdk_project(self.client, branch="main", revision=main_revision)
        saved_manifest = json.loads((target / "project.json").read_text(encoding="utf-8"))
        saved_cli_branch = self.cli_branch_snapshot(
            target, branch_name, label="clone-private-branch-after-save-as",
            expected_revision=working_head)
        saved_cli_main = self.cli_branch_snapshot(
            target, "main", label="clone-main-after-save-as", expected_revision=main_revision)
        saved_cutoff = self.parameter_value(saved_cli_branch, device_id, "cutoff")
        require(saved_cli_branch.get("id") == saved_summary.get("id") and
                saved_cli_main.get("id") == saved_summary.get("id") and
                saved_cutoff == edited_cutoff and
                saved_manifest.get("projectId") == saved_summary.get("id") and
                saved_main_summary.get("revision") == main_revision and
                project_digest(saved_main_project) == main_digest and
                project_content_digest(saved_cli_main) == project_content_digest(source_cli_main) and
                project_content_digest(saved_cli_branch) == project_content_digest(source_cli_branch) and
                source_manifest_path.read_bytes() == source_manifest_before and
                source_path != target.resolve(),
                f"GUI Save As did not preserve the exact source/main and private branch while leaving source untouched: "
                f"saved={saved_summary!r}, main={saved_main_summary!r}, "
                f"source={source_path}, target={target}, manifest={saved_manifest!r}, "
                f"source_cli_branch={source_cli_branch!r}, saved_cli_branch={saved_cli_branch!r}")
        branch_after_save = {
            "name": branch_name, "head_revision": saved_cli_branch.get("revision_id"),
            "project_id": saved_cli_branch.get("id"), "cutoff": saved_cutoff,
        }
        self.assert_private_branch_unavailable(branch_name, label="after-save-as")
        delivery_after_save = self.delivery_branch_context(
            branch_name, working_head, target,
            "working-branch-05-delivery-after-save-as")

        spacer = self.confirm_new_project(
            str(saved_summary.get("id", "")), previous_branch=branch_name,
            previous_summary_branch="main", require_previous_summary_revision=False,
            evidence_prefix="working-branch-spacer")
        spacer_summary = self.sdk_summary(self.client, branch="main")
        require(spacer_summary.get("id") == spacer.get("id") and
                spacer_summary.get("id") != saved_summary.get("id"),
                f"working-branch Open spacer is not a distinct New root: "
                f"spacer={spacer_summary!r}, saved={saved_summary!r}")
        old_client = self.client
        require(old_client is not None and old_client.client_id and old_client.session_id and
                not getattr(old_client, "grant", None),
                "working-branch Open began without a fresh, no-grant New-project session")
        old_client_id, old_session_id = old_client.client_id, old_client.session_id
        self.trigger_project_action("open")
        self.wait_for("working-branch Open path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed_open = self.read("source.path", "text")
        require(typed_open.get("text") == str(target),
                f"working-branch Open did not type the exact private clone path: {typed_open!r}")
        self.click("source.submit")
        opened_state = self.wait_for("Open restores the exact saved working branch and active Live graph", lambda: (
            state if (state := self.live_branch_state(branch_name, working_head)) is not None else None),
            timeout=45)
        actual_open_path = self.current_project_path_via_open_dialog()
        require(actual_open_path == target.resolve(),
                f"working-branch Open selected a different GUI project path: "
                f"typed={typed_open.get('text')!r}, current={str(actual_open_path)!r}")
        self.reconnect_gateway_after_project_replacement(
            action="open-working-branch-clone",
            previous_project_id=str(spacer_summary.get("id", "")),
            previous_revision=str(spacer_summary.get("revision", "")),
            old_client_id=old_client_id, old_session_id=old_session_id,
            expected_project_id=str(saved_manifest.get("projectId", "")),
            expected_revision=main_revision, require_project_id_change=True,
            project_stats=opened_state["project"],
            previous_branch="main", expected_branch="main")
        opened_summary = self.sdk_summary(self.client, branch="main")
        opened_main_project = self.sdk_project(self.client, branch="main", revision=main_revision)
        opened_cli_branch = self.cli_branch_snapshot(
            target, branch_name, label="clone-private-branch-after-open",
            expected_revision=working_head)
        opened_cli_main = self.cli_branch_snapshot(
            target, "main", label="clone-main-after-open", expected_revision=main_revision)
        opened_cutoff = self.parameter_value(opened_cli_branch, device_id, "cutoff")
        require(opened_summary.get("id") == saved_summary.get("id") and
                opened_summary.get("revision") == main_revision and
                opened_cli_main.get("id") == saved_summary.get("id") and
                opened_cli_branch.get("id") == saved_summary.get("id") and
                opened_cli_branch.get("revision_id") == working_head and
                opened_cutoff == edited_cutoff and
                project_content_digest(opened_cli_branch) == project_content_digest(source_cli_branch) and
                opened_cli_main.get("revision_id") == main_revision and
                project_content_digest(opened_cli_main) == project_content_digest(source_cli_main) and
                project_digest(opened_main_project) == main_digest and
                source_manifest_path.read_bytes() == source_manifest_before,
                f"New/Open clone did not restore the exact saved working branch without promoting or "
                f"overwriting main: sdk_main={opened_summary!r}, cli_branch={opened_cli_branch!r}, "
                f"cli_main={opened_cli_main!r}, source={source_path}")
        self.assert_private_branch_unavailable(branch_name, label="after-open")
        reopened_snapshot = self.write_json("inspect-working-branch-reopened.json", opened_cli_branch)
        delivery_after_open = self.delivery_branch_context(
            branch_name, working_head, target, "working-branch-06-delivery-after-open")
        gui_delivery_export = self.run_gui_branch_delivery_export(
            target, branch_name, working_head, str(saved_summary.get("id", "")),
            int(opened_cli_branch.get("sample_rate", 0)))
        post_export_state = self.wait_for("GUI export leaves the reopened working branch/head active", lambda: (
            state if (state := self.live_branch_state(branch_name, working_head)) is not None else None),
            timeout=30)
        self.record("saved_working_branch_new_open_restores_branch_and_active_graph", {
            "source_path": str(source_path), "saved_clone_path": str(actual_open_path),
            "source_manifest_sha256_before": source_manifest_sha,
            "source_manifest_unchanged": True,
            "branch": branch_name, "branch_base_revision": main_revision,
            "branch_head_after_ui_edit": working_head,
            "branch_head_after_save_as": branch_after_save.get("head_revision"),
            "branch_head_after_open": opened_cli_branch.get("revision_id"),
            "project_id": opened_summary.get("id"), "main_revision_stable": main_revision,
            "working_cutoff": opened_cutoff,
            "active_graph_after_open": opened_state,
            "active_graph_after_save_as": saved_state,
            "active_graph_after_export": post_export_state,
            "fresh_sdk_main_summary": opened_summary,
            "source_cli_branch_revision": source_cli_branch.get("revision_id"),
            "saved_cli_branch_revision": saved_cli_branch.get("revision_id"),
            "reopened_cli_branch_revision": opened_cli_branch.get("revision_id"),
            "cli_branch_content_digest_matches_source": True,
            "reopened_branch_snapshot": reopened_snapshot,
            "delivery_before_save_as": delivery_before_save,
            "delivery_after_save_as": delivery_after_save,
            "delivery_after_open": delivery_after_open,
            "gui_delivery_export": gui_delivery_export,
            "typed_open_path": typed_open.get("text"),
            "current_ui_path_after_open": str(actual_open_path),
        })
        self.capture("working-branch-07-new-open-restored-branch")

    def analysis_audition_handoff(self) -> None:
        require(self.client is not None, "Python SDK 未连接")
        before_summary = self.sdk_summary(self.client, branch="main")
        before_project = self.sdk_project(self.client, branch="main",
                                          revision=str(before_summary.get("revision", "")))
        before_id = str(before_summary.get("id", ""))
        before_revision = str(before_summary.get("revision", ""))
        before_project_digest = project_digest(before_project)
        require(before_id and before_revision,
                f"analysis audition did not start from an addressed demo main head: {before_summary!r}")
        initial_debug = self.dbg("stats")
        initial_controller_project = initial_debug.get("controller", {}).get("project", {})
        initial_engine = initial_debug.get("engine", {})
        require(initial_controller_project.get("branchName") == "main" and
                initial_controller_project.get("revisionId") == before_revision and
                initial_controller_project.get("loading") is False and
                initial_engine.get("active_branch") == "main" and
                initial_engine.get("active_revision") == before_revision,
                f"analysis must start on the addressed, adopted main head: "
                f"controller={initial_controller_project!r}, engine={initial_engine!r}")
        self.click("workspace.analyze")
        self.wait_for("master AnalysisPanel mounted", lambda: (
            item if (item := self.dbg("bounds", objectName="analysis.panel")).get("visible") is True
            and item.get("width", 0) > 0 and item.get("height", 0) > 0 else None), timeout=20)
        if self.transport().get("playing") is True:
            self.click("transport.play")
            self.wait_for("pause demo timeline before offline analysis", lambda: (
                state if (state := self.transport()).get("playing") is False else None), timeout=10)
        transport_before = self.transport()
        master_source = self.read("analysis.panel", "signalKind", "signalPoint", "context",
                                  "complete", "busy", "problem")
        require(master_source.get("signalKind") == "master" and
                master_source.get("signalPoint") == "master" and
                master_source.get("context") == "mix" and
                master_source.get("complete") is False and master_source.get("busy") is False and
                not master_source.get("problem"),
                f"AnalysisPanel did not start on a ready master mix source: {master_source!r}")
        self.record("analysis_audition_master_source_ready", {
            "source": master_source, "branch": "main", "revision": before_revision,
            "project_digest": before_project_digest,
            "transport_before": transport_before,
        })
        self.click("analysis.run")

        def analysis_state() -> dict[str, Any]:
            panel = self.read("analysis.panel", "complete", "busy", "problem", "hasAudio",
                              "stale", "changed", "signalKind", "signalPoint", "context")
            status = self.read("analysis.status", "text")
            return {"panel": panel, "status": str(status.get("text", ""))}

        def analysis_complete() -> dict[str, Any] | None:
            state = analysis_state()
            panel = state["panel"]
            return state if panel.get("complete") is True and panel.get("busy") is False else None

        observation = self.wait_for("master stereo offline analysis has a complete audio result",
                                   analysis_complete, timeout=180)
        observation_panel = observation["panel"]
        analysis_status = str(observation["status"])
        completed_debug = self.dbg("stats")
        completed_controller_project = completed_debug.get("controller", {}).get("project", {})
        completed_engine = completed_debug.get("engine", {})
        require(observation_panel.get("hasAudio") is True and
                observation_panel.get("stale") is False and
                observation_panel.get("changed") is False and
                not observation_panel.get("problem") and
                observation_panel.get("signalKind") == "master" and
                observation_panel.get("signalPoint") == "master" and
                observation_panel.get("context") == "mix" and
                "已完成" in analysis_status and "master" in analysis_status and
                "stereo" in analysis_status and
                completed_controller_project.get("branchName") == "main" and
                completed_controller_project.get("revisionId") == before_revision and
                completed_controller_project.get("loading") is False and
                completed_engine.get("active_branch") == "main" and
                completed_engine.get("active_revision") == before_revision,
                f"completed AnalysisPanel is not the current master/stereo observation at the fixed main head: "
                f"panel={observation_panel!r}, status={analysis_status!r}, "
                f"controller={completed_controller_project!r}, engine={completed_engine!r}")

        readouts_button = self.wait_for("analysis readouts control visible for scalar measurements", lambda: (
            item if (item := self.dbg("bounds", objectName="analysis.readouts")).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        if self.read("analysis.readouts", "checked").get("checked") is not True:
            self.click("analysis.readouts")
        self.wait_for("analysis scalar measurement tab is mounted", lambda: (
            item if (item := self.dbg("bounds", objectName="analysis.measurements")).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        if self.read("analysis.measurements", "checked").get("checked") is not True:
            self.click("analysis.measurements")
        self.wait_for("master Analysis loudness and true-peak scalar readouts visible", lambda: (
            item if (item := self.dbg("bounds", objectName="analysis.loudness")).get("visible") is True
            and item.get("width", 0) > 0 and
            (peak := self.dbg("bounds", objectName="analysis.truePeak")).get("visible") is True
            and peak.get("width", 0) > 0 else None), timeout=15)
        loudness_reading = str(self.read("analysis.loudness", "reading").get("reading", ""))
        true_peak_reading = str(self.read("analysis.truePeak", "reading").get("reading", ""))
        try:
            loudness_value = float(loudness_reading.replace("−", "-"))
            true_peak_value = float(true_peak_reading.replace("−", "-"))
        except (TypeError, ValueError) as error:
            raise AssertionError(
                f"master Analysis did not expose numeric loudness/true-peak scalar readouts: "
                f"LUFS={loudness_reading!r}, dBTP={true_peak_reading!r}") from error
        require(math.isfinite(loudness_value) and math.isfinite(true_peak_value),
                f"master Analysis scalar readouts are not finite: "
                f"LUFS={loudness_reading!r}, dBTP={true_peak_reading!r}")

        self.click("analysis.provenance")

        def observation_id_reading() -> dict[str, Any] | None:
            item = self.dbg("bounds", objectName="analysis.observationId")
            if item.get("visible") is not True or item.get("width", 0) <= 0:
                return None
            reading = self.read("analysis.observationId", "reading")
            value = str(reading.get("reading", "")).strip()
            return reading if value and value != "—" else None

        observation_readout = self.wait_for(
            "Analysis provenance tab exposes its real scalar observation ID",
            observation_id_reading, timeout=15)
        observation_id = str(observation_readout.get("reading", "")).strip()
        final_analysis_state = analysis_state()
        require(observation_id and final_analysis_state["panel"].get("complete") is True and
                final_analysis_state["panel"].get("hasAudio") is True and
                final_analysis_state["panel"].get("stale") is False and
                final_analysis_state["panel"].get("changed") is False and
                self.transport().get("playing") is False and
                self.transport().get("playheadQuarterNotes") ==
                transport_before.get("playheadQuarterNotes"),
                f"master stereo analysis provenance/audio/current-head or paused timeline check failed: "
                f"observation_id={observation_id!r}, analysis={final_analysis_state!r}, "
                f"transport={self.transport()!r}")
        self.record("analysis_audition_master_stereo_observation_complete", {
            "branch": "main", "revision": before_revision, "observation_id": observation_id,
            "signal_point": observation_panel.get("signalPoint"), "channel": "stereo",
            "audio_available": observation_panel.get("hasAudio"),
            "analysis_status": analysis_status,
            "loudness_lufs_reading": loudness_reading, "true_peak_dbtp_reading": true_peak_reading,
            "loudness_lufs": loudness_value, "true_peak_dbtp": true_peak_value,
            "controller_project_before": initial_controller_project,
            "engine_before": {"branch": initial_engine.get("active_branch"),
                              "revision": initial_engine.get("active_revision")},
            "controller_project_after": completed_controller_project,
            "engine_after": {"branch": completed_engine.get("active_branch"),
                             "revision": completed_engine.get("active_revision")},
            "project_digest": before_project_digest,
            "transport_before": transport_before, "transport_after_analysis": self.transport(),
            "panel": observation_panel, "final_panel": final_analysis_state["panel"],
            "readouts_button_bounds": readouts_button.get("bounds"),
            "provenance_reading": observation_readout,
        })
        self.capture("analysis-audition-01-complete-master-stereo")

        self.wait_for("analysis audition action is visible and enabled", lambda: (
            item if (item := self.dbg("bounds", objectName="analysis.audition")).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        self.click("analysis.audition")
        self.wait_for("analysis audition exit control appears with timeline Play gated", lambda: (
            state if (state := self.read("monitor.exit", "visible")).get("visible") is True and
            self.read("transport.play", "enabled").get("enabled") is False else None), timeout=30)
        self.click("workspace.studio")
        self.wait_for("ComparePanel mounted for a real workspace transition while audition stays active", lambda: (
            item if (item := self.dbg("bounds", objectName="compare.panel")).get("visible") is True
            and item.get("width", 0) > 0 else None), timeout=20)
        expected_monitor_member = "main  " + before_revision[:10]
        last_monitor_snapshot: dict[str, Any] = {}

        def monitor_snapshot() -> dict[str, Any] | None:
            status = self.read("monitor.status", "text", "revision", "member")
            exit_state = self.read("monitor.exit", "visible")
            play_state = self.read("transport.play", "enabled")
            stats = self.dbg("stats")
            controller = stats.get("controller", {})
            project = controller.get("project", {})
            meters = controller.get("meters", {})
            engine = stats.get("engine", {})
            try:
                peak_left = float(meters["masterPeakLeft"])
                peak_right = float(meters["masterPeakRight"])
            except (KeyError, TypeError, ValueError):
                last_monitor_snapshot.clear()
                last_monitor_snapshot.update({
                    "status": status, "exit": exit_state, "play": play_state,
                    "controller_project": project, "raw_meter_values": meters,
                    "engine_active_branch": engine.get("active_branch"),
                    "engine_active_revision": engine.get("active_revision"),
                    "transport": self.transport(),
                    "meter_error": "DebugBridge stats omitted finite masterPeakLeft/masterPeakRight",
                })
                return None
            snapshot = {
                "status": status, "exit": exit_state, "play": play_state,
                "controller_project": project,
                "meters": {"masterPeakLeft": peak_left, "masterPeakRight": peak_right},
                "engine_active_branch": engine.get("active_branch"),
                "engine_active_revision": engine.get("active_revision"),
                "transport": self.transport(),
            }
            last_monitor_snapshot.clear()
            last_monitor_snapshot.update(snapshot)
            return snapshot

        def audible_monitor_state() -> dict[str, Any] | None:
            snapshot = monitor_snapshot()
            if snapshot is None:
                return None
            status = snapshot["status"]
            text = str(status.get("text", ""))
            project = snapshot["controller_project"]
            meters = snapshot["meters"]
            transport = snapshot["transport"]
            if (status.get("revision") == before_revision and
                    status.get("member") == expected_monitor_member and
                    expected_monitor_member in text and text.startswith("试听") and
                    "等待输出" not in text and "切换中" not in text and
                    snapshot["exit"].get("visible") is True and
                    snapshot["play"].get("enabled") is False and
                    project.get("branchName") == "main" and
                    project.get("revisionId") == before_revision and
                    project.get("loading") is False and
                    snapshot.get("engine_active_branch") == "main" and
                    snapshot.get("engine_active_revision") == before_revision and
                    transport.get("playing") is False and
                    transport.get("playheadQuarterNotes") ==
                    transport_before.get("playheadQuarterNotes") and
                    max(meters["masterPeakLeft"], meters["masterPeakRight"]) > 0.0):
                return snapshot
            return None

        def wait_for_stable_audible_monitor(label: str) -> dict[str, Any]:
            samples: list[dict[str, Any]] = []

            def stable() -> dict[str, Any] | None:
                current = audible_monitor_state()
                if current is None:
                    samples.clear()
                    return None
                samples.append(current)
                if len(samples) >= 2:
                    return {"samples": samples[-2:], "latest": current,
                            "branch": "main", "revision": before_revision,
                            "expected_member": expected_monitor_member}
                return None

            try:
                return self.wait_for(label, stable, timeout=30)
            except Exception as error:
                self.record("analysis_monitor_audible_wait_failure", {
                    "error": str(error), "last_observation": last_monitor_snapshot,
                    "expected_member": expected_monitor_member,
                    "fixed_head": before_revision,
                })
                raise

        active_audition = wait_for_stable_audible_monitor(
            "analysis monitor has a stable pinned status and nonzero master meter while timeline stays stopped")
        play_gated = self.read("transport.play", "enabled")
        require(play_gated.get("enabled") is False and self.transport().get("playing") is False and
                self.transport().get("playheadQuarterNotes") == transport_before.get("playheadQuarterNotes"),
                f"analysis audition must be independent and gate timeline Play: "
                f"monitor={active_audition!r}, play={play_gated!r}, transport={self.transport()!r}")
        self.click("workspace.analyze")
        self.wait_for("AnalysisPanel remains active after a real Compare → Analysis view change", lambda: (
            item if (item := self.dbg("bounds", objectName="analysis.panel")).get("visible") is True else None),
            timeout=15)
        require(self.read("monitor.exit", "visible").get("visible") is True and
                self.read("analysis.audition", "checked").get("checked") is True,
                "analysis audition did not survive the Analysis → Compare → Analysis view change")
        self.record("analysis_audition_independent_output_nonzero_and_play_gated", {
            "active_monitor": active_audition,
            "audible_monitor_status": active_audition["latest"]["status"],
            "expected_monitor_member": expected_monitor_member,
            "raw_meter_snapshot": active_audition["latest"]["meters"],
            "controller_project": active_audition["latest"]["controller_project"],
            "transport_play": play_gated, "transport": self.transport(),
            "view_change": ["analysis", "compare", "analysis"], "monitor_exit_visible": True,
        })
        self.capture("analysis-audition-02-independent-output-active")

        self.click("monitor.exit")

        zero_meter_samples: list[dict[str, Any]] = []

        def audition_stopped() -> dict[str, Any] | None:
            snapshot = monitor_snapshot()
            if snapshot is None:
                zero_meter_samples.clear()
                return None
            status_text = str(snapshot["status"].get("text", ""))
            transport = snapshot["transport"]
            meters = snapshot["meters"]
            silent = max(abs(meters["masterPeakLeft"]), abs(meters["masterPeakRight"])) <= 1e-6
            if (snapshot["exit"].get("visible") is False and
                    snapshot["play"].get("enabled") is True and
                    self.read("analysis.audition", "checked").get("checked") is False and
                    not status_text.startswith("试听") and silent and
                    snapshot["controller_project"].get("branchName") == "main" and
                    snapshot["controller_project"].get("revisionId") == before_revision and
                    snapshot.get("engine_active_branch") == "main" and
                    snapshot.get("engine_active_revision") == before_revision and
                    transport.get("playing") is False and
                    transport.get("playheadQuarterNotes") ==
                    transport_before.get("playheadQuarterNotes")):
                zero_meter_samples.append(snapshot)
                if len(zero_meter_samples) >= 2:
                    return {"zero_meter_samples": zero_meter_samples[-2:],
                            "latest": snapshot, "status_text": status_text}
            else:
                zero_meter_samples.clear()
            return None

        stopped_monitor = self.wait_for(
            "explicit Exit stops independent output, returns master meters to zero, and re-enables Play",
            audition_stopped, timeout=30)
        require(self.read("analysis.audition", "checked").get("checked") is False,
                f"AnalysisPanel audition button stayed checked after explicit stop: "
                f"{self.read('analysis.audition', 'checked')!r}")
        self.record("analysis_audition_explicit_stop_silences_output_and_allows_play", stopped_monitor)
        self.capture("analysis-audition-03-explicit-exit-silent")

        self.click("analysis.audition")
        self.wait_for("analysis audition restarted from its saved observation", lambda: (
            state if (state := self.read("monitor.exit", "visible")).get("visible") is True else None),
            timeout=30)
        self.click("workspace.studio")
        self.wait_for("ComparePanel visible again for restarted monitor status and meter", lambda: (
            item if (item := self.dbg("bounds", objectName="compare.panel")).get("visible") is True
            and item.get("width", 0) > 0 else None), timeout=20)
        restarted = wait_for_stable_audible_monitor(
            "restarted analysis audition has a stable pinned status and nonzero master meter")
        restarted_monitor_status = restarted["latest"]["status"]
        self.click("workspace.analyze")
        self.wait_for("Analysis workspace restored while audition remains active", lambda: (
            item if (item := self.dbg("bounds", objectName="analysis.panel")).get("visible") is True else None),
            timeout=15)
        require(self.read("monitor.exit", "visible").get("visible") is True and
                self.read("analysis.audition", "checked").get("checked") is True and
                self.transport().get("playing") is False,
                "analysis audition was not still active immediately before GUI New")
        pre_new_audible = wait_for_stable_audible_monitor(
            "restarted audition remains pinned and audible immediately before GUI New")
        self.capture("analysis-audition-04-active-before-new")
        pre_new_summary = self.sdk_summary(self.client, branch="main")
        pre_new_project = self.sdk_project(
            self.client, branch="main", revision=str(pre_new_summary.get("revision", "")))
        require(pre_new_summary.get("id") == before_id and
                pre_new_summary.get("revision") == before_revision and
                project_digest(pre_new_project) == before_project_digest,
                f"analysis observation/audition changed the demo project before New: "
                f"before={before_summary!r}, pre-New={pre_new_summary!r}")
        previous_summary = pre_new_summary
        new_project = self.confirm_new_project(str(previous_summary.get("id", "")),
                                              previous_branch="main",
                                              evidence_prefix="analysis-audition-new")
        new_summary = self.sdk_summary(self.client, branch="main")
        new_live = self.wait_for("new master-only root remains the active Live graph", lambda: (
            state if (state := self.live_branch_state(
                "main", str(new_summary.get("revision", "")))) is not None else None), timeout=30)
        monitor_exit_after_new = self.read("monitor.exit", "visible", "enabled")
        play_after_new = self.read("transport.play", "visible", "enabled")
        analysis_after_new = self.read("analysis.panel", "busy", "hasAudio", "complete")
        require(new_project.get("id") == new_summary.get("id") and
                new_summary.get("id") != previous_summary.get("id") and
                monitor_exit_after_new.get("visible") is False and
                play_after_new.get("visible") is True and play_after_new.get("enabled") is True and
                self.transport().get("playing") is False,
                f"GUI New left a sticky monitor exit or gated Play: "
                f"new={new_summary!r}, monitor={monitor_exit_after_new!r}, "
                f"play={play_after_new!r}, transport={self.transport()!r}")
        self.click("transport.play")
        play_started = self.wait_for("new master-only project can start its real Live transport", lambda: (
            state if (state := self.transport()).get("playing") is True else None), timeout=15)
        time.sleep(0.2)
        play_progress = self.transport()
        require(play_progress.get("playing") is True and
                float(play_progress.get("playheadQuarterNotes", 0)) >
                float(play_started.get("playheadQuarterNotes", 0)) and
                new_live["engine"].get("active_revision") == new_summary.get("revision"),
                f"new project did not actually play on its adopted graph: "
                f"start={play_started!r}, progress={play_progress!r}, active={new_live!r}")
        self.click("transport.play")
        self.wait_for("pause new project after proving the restored Play control", lambda: (
            state if (state := self.transport()).get("playing") is False else None), timeout=10)
        self.record("analysis_audition_new_clears_monitor_and_new_root_plays", {
            "previous_project_id": previous_summary.get("id"),
            "new_project_id": new_summary.get("id"), "new_revision": new_summary.get("revision"),
            "new_master_only_project": project_counts(new_project), "active_graph": new_live,
            "project_digest_before_analysis": before_project_digest,
            "project_digest_pre_new": project_digest(pre_new_project),
            "project_unchanged_before_new": True,
            "restarted_audition_before_new": restarted,
            "restarted_monitor_status": restarted_monitor_status,
            "expected_monitor_member": expected_monitor_member,
            "pre_new_audible_monitor": pre_new_audible,
            "monitor_exit_after_new": monitor_exit_after_new, "play_after_new": play_after_new,
            "analysis_panel_after_new": analysis_after_new,
            "play_started": play_started, "play_progress": play_progress,
        })
        self.capture("analysis-audition-05-new-project-play-proved")

    def close_lifecycle_desktop_gracefully(self) -> None:
        from no_agent import app_process_for, request_native_window_close

        require(self.proc is not None and self.proc.poll() is None,
                "lifecycle phase cannot request native close after the desktop already exited")
        apps = app_process_for(BINARY, self.debug_socket)
        require(len(apps) == 1,
                f"expected exactly this run's desktop process for native close, found {apps!r}")
        app_pid = int(apps[0]["pid"])
        request = request_native_window_close(app_pid)
        try:
            exit_code = self.proc.wait(timeout=15)
        except subprocess.TimeoutExpired as error:
            raise TimeoutError(
                f"native window close did not exit the isolated desktop within 15s; see {self.log_path}") from error
        require(exit_code == 0,
                f"native window close of lifecycle phase returned {exit_code}, not 0; see {self.log_path}")
        deadline = time.monotonic() + 5
        while self.debug_socket.exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        require(not self.debug_socket.exists(),
                f"DebugBridge socket remained after bounded native window close: {self.debug_socket}")
        self.record("lifecycle_phase_native_window_close_exit_zero", {
            "app_pid": app_pid, "close_request": request, "process_exit_code": exit_code,
            "debug_socket_removed": True, "gateway_socket_exists_after_close": self.gateway_socket.exists(),
        })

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

        saved_summary = self.save_as_copy_via_gui(target)
        saved_summary, saved_project, saved_meta = self.snapshot("save-as-copy")
        hashes_saved = sorted(str(asset.get("content_hash", "")).lower()
                              for asset in saved_project.get("assets", []))
        require(self.fixture_hash in hashes_saved and
                any(track.get("kind") == "reference" for track in saved_project.get("tracks", [])),
                f"GUI Save As 副本缺少引用轨道或 44.1kHz WAV：{project_counts(saved_project)!r}")
        require(hashes_saved == hashes_before,
                f"Save As 后素材 hash 集合改变：before={hashes_before!r}, saved={hashes_saved!r}")
        self.capture("save-01-save-as-copy")

        spacer_project = self.confirm_new_project(str(saved_project.get("id", "")),
                                                 evidence_prefix="save-spacer")
        spacer_summary = self.sdk_summary(self.client, branch="main")
        require(spacer_summary.get("id") == spacer_project.get("id") and
                spacer_summary.get("id") != saved_project.get("id"),
                f"Open saved copy 的 New spacer identity 不成立："
                f"spacer={spacer_summary!r}, saved={saved_summary!r}")
        old_client = self.client
        require(old_client is not None and old_client.client_id and old_client.session_id and
                not getattr(old_client, "grant", None),
                "Open saved copy began without a fresh, no-grant spacer SDK session")
        old_client_id, old_session_id = old_client.client_id, old_client.session_id
        self.trigger_project_action("open")
        self.wait_for("Open Project path field visible", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed_open = self.read("source.path", "text")
        require(typed_open.get("text") == str(target), f"Open GUI 路径输入错误：{typed_open!r}")
        self.click("source.submit")

        latest_open_state: dict[str, Any] = {}

        def reopened_debugbridge() -> dict[str, Any] | None:
            stats = self.dbg("stats")
            project_stats = stats.get("controller", {}).get("project", {})
            engine_stats = stats.get("engine", {})
            latest_open_state.clear()
            latest_open_state.update({"project": project_stats, "engine": engine_stats})
            revision = str(project_stats.get("revisionId", ""))
            if (project_stats.get("loading") is False and
                    revision == saved_summary.get("revision") and
                    engine_stats.get("active_revision") == revision and
                    engine_stats.get("graph_compiling") is False and
                    not engine_stats.get("graph_error")):
                return {"project": project_stats, "engine": engine_stats}
            return None

        opened = self.wait_for("Open loads and adopts the exact saved project head",
                               reopened_debugbridge, timeout=45)
        actual_ui_path = self.current_project_path_via_open_dialog()
        require(actual_ui_path == target.resolve(),
                f"Open did not load the exact saved path: typed={typed_open.get('text')!r}, "
                f"current_ui_path={str(actual_ui_path)!r}")
        self.reconnect_gateway_after_project_replacement(
            action="open-saved-copy", previous_project_id=str(spacer_summary.get("id", "")),
            previous_revision=str(spacer_summary.get("revision", "")),
            old_client_id=old_client_id, old_session_id=old_session_id,
            expected_project_id=str(saved_project.get("id", "")),
            expected_revision=str(saved_summary.get("revision", "")),
            require_project_id_change=True, project_stats=opened["project"])
        summary, reopened_project, reopened_meta = self.snapshot("reopened-project")
        hashes_after = sorted(str(asset.get("content_hash", "")).lower()
                              for asset in reopened_project.get("assets", []))
        require(hashes_after == hashes_before,
                f"Save As/open 后素材 hash 集合改变：before={hashes_before!r}, after={hashes_after!r}")
        require(project_counts(reopened_project) == project_counts(saved_project),
                f"Save As/open 后工程对象数量改变：saved={project_counts(saved_project)!r}, reopened={project_counts(reopened_project)!r}")
        require(reopened_project.get("id") == saved_project.get("id") and
                summary.get("revision") == saved_summary.get("revision"),
                f"Open 后工程 identity/head 与 saved copy 不同："
                f"saved={saved_summary!r}, reopened={summary!r}")
        self.record("gui_save_as_and_reopen_assets_verified", {
            "target_directory": str(target), "typed_open_path": typed_open.get("text"),
            "current_ui_path_after_open": str(actual_ui_path), "target_exists": target.is_dir(),
            "files": sorted(path.name for path in target.iterdir()),
            "project_id": reopened_project.get("id"), "project_revision": summary.get("revision"),
            "revision_before_save_as": before_meta.get("revision"),
            "revision_after_save_as": saved_meta.get("revision"),
            "revision_after_reopen": reopened_meta.get("revision"),
            "asset_hashes_before": hashes_before, "asset_hashes_after": hashes_after,
            "counts_after_reopen": project_counts(reopened_project),
            "reference_track_ids": [t.get("id") for t in reopened_project.get("tracks", [])
                                    if t.get("kind") == "reference"],
            "saved_copy_path_verified": True,
            "fresh_epoch_session_after_open": True,
            "debugbridge_open_state": opened,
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
                elif phase == "audio-timebase":
                    self.audio_timebase()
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
                elif phase == "saved-working-branch":
                    self.saved_working_branch()
                elif phase == "analysis-audition-handoff":
                    self.analysis_audition_handoff()
                else:
                    raise AssertionError(f"unknown internal phase {phase}")
                self.record("phase_pass", {"phase": phase})
            except Exception as error:
                self.record("phase_failure", {"phase": phase, "error": str(error),
                                               "traceback": traceback.format_exc()})
                self.gap("phase:" + phase, error)
                raise
        if self.evidence.get("requested_phase") in {
                "saved-working-branch", "analysis-audition-handoff"}:
            self.close_lifecycle_desktop_gracefully()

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
        description="在 QHD Xvfb + 私有 PipeWire 中对已构建的集成桌面与 Python SDK 运行真实 UI 验收；先运行 cmake --build --preset desktop-dev，再在隔离桌面执行。",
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
