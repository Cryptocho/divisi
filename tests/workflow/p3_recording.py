#!/usr/bin/env python3
"""QHD end-to-end audio recording acceptance through the real Studio UI.

Run only after an explicit private-audio opt-in and inside tests/pipewire/run-private.sh.
The private PipeWire sender is started by this workflow only after the UI has proved
that no source is selected and no capture stream exists.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import signal
import struct
import subprocess
import sys
import time
import traceback
import wave
from io import BytesIO
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(ROOT / "tests" / "workflow") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests" / "workflow"))

# Do not forward repository credentials to the desktop, PipeWire clients, or evidence.
os.environ.pop("GIT_PAT", None)

from production import (  # noqa: E402
    BINARY, PRIVATE_DESKTOP, ProductionHarness, project_content_digest, project_digest, require,
)

SENDER_NODE = "divisi-test-audio-source"
SENDER_DESCRIPTION = "Divisi private deterministic stereo test source"
QHD = "2560x1440x24"
SAMPLE_RATE = 48_000
RECORD_START_QN = 4
RECORD_END_QN = 12
PUNCH_START_QN = 6
PUNCH_END_QN = 10
INPUT_TONES = (220, 440)
PUNCH_TONES = (330, 660)


def _frame_at_constant_tempo(project: dict[str, Any], qn: int) -> int:
    """Independent exact oracle for the fixture's one-segment TimelineClock map."""
    rate = int(project.get("sample_rate", 0))
    tempo_map = project.get("tempo_map", [])
    require(rate == SAMPLE_RATE, f"测试工程采样率应为 {SAMPLE_RATE}，实际 {rate}")
    require(len(tempo_map) == 1 and
            tempo_map[0].get("at") == {"numerator": 0, "denominator": 1} and
            float(tempo_map[0].get("bpm", 0)) == 120.0,
            f"QHD 录音 fixture 必须是单段 120 BPM TimelineClock：{tempo_map!r}")
    # The public UI clock computes this same map through musicTime.frameAtQuarterNotes.
    exact = qn * rate * 60 / float(tempo_map[0]["bpm"])
    require(exact.is_integer(), f"QN {qn} 在测试时钟上不是整帧：{exact}")
    return int(exact)


def _pw_props(item: dict[str, Any]) -> dict[str, Any]:
    info = item.get("info", {})
    if isinstance(info, dict) and isinstance(info.get("props"), dict):
        return info["props"]
    props = item.get("props", {})
    return props if isinstance(props, dict) else {}


def _is_capture_stream(props: dict[str, Any]) -> bool:
    media_class = str(props.get("media.class", "")).lower()
    if media_class in {"audio/source", "audio/sink"}:
        return False
    category = str(props.get("media.category", "")).lower()
    return ("stream" in media_class and "input" in media_class and "audio" in media_class) or \
        (category == "capture" and "audio" in str(props.get("media.type", "")).lower())


def _sanitize_state(state: Any, location: str = "audioRecording") -> None:
    """Assert the path/PCM/auth-free state contract before writing evidence."""
    if isinstance(state, dict):
        for key, value in state.items():
            name = str(key).lower()
            require(name not in {"path", "filesystem_path", "pcm", "pcm_data", "token", "secret",
                                 "credential", "authorization"},
                    f"{location} 违反 path/PCM/auth 隔离约定，字段 {key!r}")
            _sanitize_state(value, location + "." + str(key))
    elif isinstance(state, list):
        for index, value in enumerate(state):
            _sanitize_state(value, f"{location}[{index}]")


def _tone_amplitude(samples: list[int], sample_rate: int, frequency: int,
                    offset: int, count: int) -> float:
    require(offset >= 0 and count > 0 and offset + count <= len(samples),
            f"频率分析窗口越界：offset={offset} count={count} len={len(samples)}")
    cosine = 0.0
    sine = 0.0
    angular_step = 2.0 * math.pi * frequency / sample_rate
    for index, value in enumerate(samples[offset:offset + count]):
        normalized = value / 32768.0
        angle = angular_step * index
        cosine += normalized * math.cos(angle)
        sine += normalized * math.sin(angle)
    return 2.0 * math.hypot(cosine, sine) / count


class RecordingHarness(ProductionHarness):
    def __init__(self, audio_sender: Path):
        super().__init__(phase="midi", midi_sender=audio_sender, midi_duration_ms=0)
        self.xvfb_screen = QHD
        self.evidence["harness"] = "tests/workflow/p3_recording.py"
        self.evidence["suite"] = "QHD black-box real GUI + private PipeWire audio recording"
        self.evidence["requested_phase"] = "p3-recording"
        self.evidence["phases"] = ["private_graph_preflight", "record_review_accept",
                                    "undo_redo", "punch_exclusive_range", "disconnect_gap",
                                    "restart_recovery_and_manual_reselect"]
        self.evidence.pop("midi_source", None)
        self.audio_sender = audio_sender.resolve(strict=True)
        self.sender: subprocess.Popen[bytes] | None = None
        self.audio_sender_run = 0
        self.sender_log = self.out / "audio-sender.log"
        self.sender_log.touch(mode=0o600)
        self.sender_log.chmod(0o600)
        self.project_root = self.private / "home" / "Documents" / "p3-recording-root.divisi"
        self.project_id = ""
        self.pre_take_revision = ""
        self.pre_take_digest = ""
        self.recording_track_ids: list[str] = []
        self._primary_ranges_before_recovery: dict[str, list[tuple[int, int]]] = {}
        self.recovery_track_ids: list[str] = []
        self.expected_incomplete_id = ""
        self.incomplete_take: dict[str, Any] = {}
        self.incomplete_valid_intervals: dict[str, list[tuple[int, int]]] = {}
        self.incomplete_session_identity = ""
        self.incomplete_session_epoch = ""
        self.pre_restart_context: dict[str, Any] = {}
        self.pre_restart_gateway_session_id = ""
        self.desktop_pid_before_restart: int | None = None
        self.graph_evidence: dict[str, Any] = {}
        self.evidence["audio_source"] = {
            "binary": str(self.audio_sender),
            "node_name": SENDER_NODE,
            "source_class": "Audio/Source",
            "signal": "tones",
            "record_tones_hz": list(INPUT_TONES),
            "punch_tones_hz": list(PUNCH_TONES),
            "sample_rate": SAMPLE_RATE,
            "runtime": "the workflow process inherits the same fresh tests/pipewire/run-private.sh graph",
            "opt_in": "--private-audio-opt-in",
        }
        self.evidence["isolation"]["pipewire"] = (
            "single fresh tests/pipewire/run-private.sh graph shared by workflow, desktop and sender; "
            "no-udev/no-pulse private null sink; no system source or physical device")
        self.flush()

    def start_desktop(self) -> None:
        require(BINARY.is_file() and os.access(BINARY, os.X_OK),
                f"集成桌面尚未就绪：{BINARY}（须在 Main relink 后运行）")
        require(self.proc is None or self.proc.poll() is not None,
                "不能在上一隔离桌面仍运行时重复启动")
        for path in (self.debug_socket, self.gateway_socket):
            if path.exists():
                info = path.lstat()
                require(path.is_socket() and info.st_uid == os.getuid(),
                        f"拒绝替换非本次运行的 socket：{path}")
                path.unlink()
        home = self.private / "home"
        xdg = self.private / "xdg"
        self.gateway_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        for directory in (home, xdg, xdg / "config", xdg / "data", xdg / "cache",
                          xdg / "state", self.gateway_dir,
                          home / "Documents"):
            directory.mkdir(mode=0o700, parents=True, exist_ok=True)
            directory.chmod(0o700)
        self.project_root.parent.chmod(0o700)
        if self.project_root.exists():
            require(self.project_root.is_dir() and not any(self.project_root.iterdir()),
                    f"拒绝覆盖非空私有录音工程目录：{self.project_root}")
        env = os.environ.copy()
        env.update({
            "HOME": str(home),
            "XDG_CONFIG_HOME": str(xdg / "config"),
            "XDG_DATA_HOME": str(xdg / "data"),
            "XDG_CACHE_HOME": str(xdg / "cache"),
            "XDG_STATE_HOME": str(xdg / "state"),
            "QT_QPA_PLATFORM": "xcb",
            "QSG_RHI_BACKEND": "opengl",
            "LIBGL_ALWAYS_SOFTWARE": "1",
            "QT_SCALE_FACTOR": "1",
            "DIVISI_DEV_BRIDGE": "1",
            "DIVISI_PRIVATE_AUDIO_SENDER": str(self.audio_sender),
            "PYTHONPATH": str(ROOT / "python"),
            "PYTHONDONTWRITEBYTECODE": "1",
        })
        for key in ("GIT_PAT", "QT_QUICK_BACKEND", "DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY"):
            env.pop(key, None)
        command = ["xvfb-run", "-a", "-s", f"-screen 0 {QHD}", str(BINARY),
                   "--demo", "--socket", str(self.gateway_dir),
                   "--debug-socket", str(self.debug_socket)]
        self.evidence["launch"] = {
            "command": command,
            "home": str(home),
            "xdg_root": str(xdg),
            "display": QHD,
            "pipewire_graph": "inherited current tests/pipewire/run-private.sh runtime (not nested/replaced)",
        }
        self.flush()
        self.proc = subprocess.Popen(command, cwd=ROOT, env=env, stdout=self.log_file,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.bridge = self.connect_bridge(timeout=45)
        from divisi.sdk import DivisiClient, DivisiError
        self.client = DivisiClient(str(self.gateway_socket),
                                   client_identity="workflow-p3-recording",
                                   capabilities={"audio": True, "image": True}, timeout=90)
        started = time.monotonic()
        deadline = started + 45
        last_error: BaseException | None = None
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"桌面在 Gateway 就绪前退出 ({self.proc.returncode}); 请查看 {self.log_path}")
            try:
                self.client.connect()
                break
            except (OSError, DivisiError) as error:
                last_error = error
                time.sleep(0.1)
        else:
            raise TimeoutError(f"Gateway 未就绪：{last_error}")
        summary: dict[str, Any] = {}
        deadline = time.monotonic() + 45
        last_summary_error = ""
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"桌面退出 ({self.proc.returncode}); 请查看 {self.log_path}")
            try:
                summary = self.sdk_summary(self.client, branch="main")
                if summary.get("id"):
                    break
            except Exception as error:
                last_summary_error = str(error)
                time.sleep(0.2)
        else:
            raise TimeoutError(f"示例工程未能通过 Gateway inspect：{last_summary_error}")

        def ready() -> bool:
            stats = self.stats().get("project", {})
            if stats.get("loading") is not False or stats.get("projectName") != summary.get("name"):
                return False
            return all((item := self.dbg("bounds", objectName=name)).get("visible") is True
                       and item.get("enabled") is True
                       for name in ("transport.play", "transport.loop", "track:demo.chord_bus"))

        self.wait_for("QHD demo 与真实传输控件可用", ready, timeout=45)
        self.record("private_qhd_desktop_ready", {
            "pid": self.proc.pid, "project_summary": summary,
            "gateway_connected_ms": round((time.monotonic() - started) * 1000),
            "display": QHD,
        })

    def pw_snapshot(self, label: str) -> dict[str, Any]:
        require(re.fullmatch(r"[a-z0-9-]+", label) is not None, f"不安全的 PipeWire 快照标签：{label!r}")
        result = subprocess.run(["pw-dump"], cwd=ROOT, env=os.environ.copy(),
                                check=False, capture_output=True, text=True, timeout=8)
        require(result.returncode == 0, f"私有图 pw-dump 失败 ({result.returncode})：{result.stderr[-1000:]}")
        try:
            objects = json.loads(result.stdout)
        except json.JSONDecodeError as error:
            raise AssertionError(f"私有 PipeWire 图不是 JSON：{error}") from None
        require(isinstance(objects, list), f"pw-dump 返回非列表：{type(objects).__name__}")
        nodes: list[dict[str, Any]] = []
        links: list[dict[str, Any]] = []
        for item in objects:
            if not isinstance(item, dict):
                continue
            props = _pw_props(item)
            kind = str(item.get("type", ""))
            if kind.endswith(":Node"):
                nodes.append({
                    "id": str(item.get("id", "")),
                    "name": str(props.get("node.name", "")),
                    "description": str(props.get("node.description", "")),
                    "media_class": str(props.get("media.class", "")),
                    "media_category": str(props.get("media.category", "")),
                    "application_name": str(props.get("application.name", "")),
                    "props": {key: props.get(key) for key in
                              ("media.class", "media.category", "media.type")},
                })
            elif kind.endswith(":Link"):
                links.append({
                    "id": str(item.get("id", "")),
                    "output_node": str(props.get("link.output.node", "")),
                    "input_node": str(props.get("link.input.node", "")),
                    "output_port": str(props.get("link.output.port", "")),
                    "input_port": str(props.get("link.input.port", "")),
                    "state": str(item.get("info", {}).get("state", "")),
                })
        graph = {"label": label, "nodes": nodes, "links": links}
        self.graph_evidence[label] = graph
        path = self.out / f"pipewire-{label}.json"
        path.write_text(json.dumps(graph, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        path.chmod(0o600)
        return graph

    @staticmethod
    def capture_streams(graph: dict[str, Any]) -> list[dict[str, Any]]:
        return [node for node in graph["nodes"] if _is_capture_stream(node["props"])]

    @staticmethod
    def sender_nodes(graph: dict[str, Any]) -> list[dict[str, Any]]:
        return [node for node in graph["nodes"]
                if node["name"] == SENDER_NODE or node["description"] == SENDER_NODE]

    def require_no_capture_stream(self, graph: dict[str, Any], label: str) -> None:
        inputs = self.capture_streams(graph)
        sender_ids = {node["id"] for node in self.sender_nodes(graph)}
        capture_ids = {node["id"] for node in inputs}
        private_sink_ids = {node["id"] for node in graph["nodes"]
                            if node["name"] == "divisi-test-sink" and
                            node["media_class"] == "Audio/Sink"}
        sender_links = [link for link in graph["links"] if link["output_node"] in sender_ids]
        capture_links = [link for link in sender_links if link["input_node"] in capture_ids]
        unapproved_links = [link for link in sender_links
                            if link["input_node"] not in private_sink_ids and
                            link["input_node"] not in capture_ids]
        require(not inputs and not capture_links and not unapproved_links,
                f"{label} 不得打开 capture/监控/其他 crossmix；只允许 source autoconnect 到私有 null sink："
                f"capture={inputs!r}, capture_links={capture_links!r}, "
                f"unapproved_links={unapproved_links!r}, private_sink_links="
                f"{[link for link in sender_links if link['input_node'] in private_sink_ids]!r}")

    def start_audio_sender(self, left_hz: int, right_hz: int) -> None:
        require(self.sender is None or self.sender.poll() is not None,
                "同一私有图中已有音频 sender，拒绝覆盖/重复打开")
        require((left_hz, right_hz) in {INPUT_TONES, PUNCH_TONES},
                f"sender 频率不是本工作流的显式测试信号：{left_hz}/{right_hz}")
        env = os.environ.copy()
        for key in ("GIT_PAT", "DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY"):
            env.pop(key, None)
        env["DIVISI_PRIVATE_AUDIO_SENDER"] = str(self.audio_sender)
        self.audio_sender_run += 1
        self.sender_log = self.out / f"audio-sender-{left_hz}-{right_hz}-{self.audio_sender_run}.log"
        with self.sender_log.open("wb") as log_file:
            os.chmod(self.sender_log, 0o600)
            command = [str(self.audio_sender), "--node-name", SENDER_NODE,
                       "--signal", "tones", "--left-hz", str(left_hz),
                       "--right-hz", str(right_hz), "--duration-ms", "0"]
            self.sender = subprocess.Popen(command, cwd=ROOT, env=env,
                                           stdout=log_file, stderr=subprocess.STDOUT,
                                           start_new_session=True)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                if self.sender.poll() is not None:
                    log = self.sender_log.read_text(encoding="utf-8", errors="replace")
                    raise RuntimeError(f"私有 Audio/Source sender 提前退出 {self.sender.returncode}: {log}")
                log_file.flush()
                log = self.sender_log.read_text(encoding="utf-8", errors="replace")
                if f"private audio source '{SENDER_NODE}' ready" in log:
                    break
                time.sleep(0.05)
            else:
                self.stop_audio_sender()
                raise TimeoutError("私有 PipeWire Audio/Source 未在 10 秒内就绪")
        self.record("private_audio_source_started", {
            "command": command, "pid": self.sender.pid,
            "left_hz": left_hz, "right_hz": right_hz,
            "graph_root_is_private": True,
        })

    def stop_audio_sender(self) -> dict[str, Any] | None:
        if self.sender is None:
            return None
        process = self.sender
        sent_signal = False
        if process.poll() is None:
            process.send_signal(signal.SIGTERM)
            sent_signal = True
        try:
            returncode = process.wait(timeout=8)
        except subprocess.TimeoutExpired as error:
            raise TimeoutError("SIGTERM 后的私有 Audio/Source sender 未退出") from error
        log = self.sender_log.read_text(encoding="utf-8", errors="replace") if self.sender_log.exists() else ""
        result = {"pid": process.pid, "sigterm_sent": sent_signal,
                  "waitpid_returncode": returncode,
                  "stop_log": next((line.strip() for line in log.splitlines()
                                    if "stopped after" in line), "")}
        require(returncode == 0 and "stopped after" in result["stop_log"],
                f"私有 sender 必须 SIGTERM 后成功 wait(0) 并报告停止帧数：{result!r}; {log}")
        self.sender = None
        self.record("private_audio_source_stopped_and_reaped", result)
        return result

    def state(self) -> dict[str, Any]:
        stats = self.dbg("stats", audioWorkspace=True)
        workspace = stats.get("audioWorkspace", {})
        state = workspace.get("audioRecording") if isinstance(workspace, dict) else None
        require(isinstance(state, dict),
                f"DebugBridge stats.audioWorkspace.audioRecording 未返回 QJsonObject：{stats!r}")
        _sanitize_state(state)
        return state

    def panel_values(self) -> dict[str, Any]:
        values = self.read("audioRecordPanel", "active", "phase", "armed",
                           "selectedSourceSerial", "selectedSourceChannels",
                           "mode", "startInput", "endInput")
        require(isinstance(values, dict) and "armed" in values,
                f"录音面板的公开 DebugBridge 状态缺失：{values!r}")
        return values

    def click_required(self, object_name: str) -> dict[str, Any]:
        return self.click(object_name)

    def show_record_panel(self) -> None:
        self.click_required("dock.recording")
        panel = self.wait_for("实际 AudioRecordPanel 可见", lambda: (
            item if (item := self.dbg("bounds", objectName="audioRecordPanel")).get("visible") is True
            and item.get("width", 0) >= 300 else None), timeout=20)
        require(self.xvfb_screen == QHD, f"工作流不是 QHD 屏幕：{self.xvfb_screen}")
        self.record("record_panel_visible_at_qhd", {"panel": panel, "screen": QHD})

    def start_desktop(self) -> None:
        """Start only the private X11 desktop; inherit, never nest, the caller's fresh PW graph."""
        require(BINARY.is_file() and os.access(BINARY, os.X_OK),
                f"集成桌面尚未就绪：{BINARY}（须在 Main relink 后运行）")
        self.private.mkdir(mode=0o700, parents=True, exist_ok=True)
        home = self.private / "home"
        xdg = self.private / "xdg"
        for directory in (home, xdg, xdg / "config", xdg / "data", xdg / "cache",
                          xdg / "state", self.gateway_dir):
            directory.mkdir(mode=0o700, parents=True, exist_ok=True)
            directory.chmod(0o700)
        self.project_root.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.project_root.parent.chmod(0o700)
        self.midi_sender_log.touch(mode=0o600, exist_ok=True)
        self.midi_sender_log.chmod(0o600)
        for flag in (self.midi_start_flag, self.midi_stop_flag,
                     self.midi_stop_ack_flag, self.xvfb_focus_info_file):
            if flag.exists():
                flag.unlink()

        env = os.environ.copy()
        env.update({
            "HOME": str(home),
            "XDG_CONFIG_HOME": str(xdg / "config"),
            "XDG_DATA_HOME": str(xdg / "data"),
            "XDG_CACHE_HOME": str(xdg / "cache"),
            "XDG_STATE_HOME": str(xdg / "state"),
            "QT_QPA_PLATFORM": "xcb",
            "QSG_RHI_BACKEND": "opengl",
            "LIBGL_ALWAYS_SOFTWARE": "1",
            "QT_SCALE_FACTOR": "1",
            "DIVISI_DEV_BRIDGE": "1",
            "PYTHONPATH": str(ROOT / "python"),
        })
        for key in ("GIT_PAT", "WAYLAND_DISPLAY"):
            env.pop(key, None)
        command = [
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
            "pipewire": "inherit existing run-private.sh socket; no nested runner",
            "audio_sender_starts_only_after_private_graph_preflight": True,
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

    def select_audio_source_manually(self, *, expected_serial: str | None = None) -> dict[str, Any]:
        state = self.state()
        sources = state.get("sources", [])
        require(isinstance(sources, list) and len(sources) == 1,
                f"手动刷新后的 fresh private graph 只能有唯一 Audio/Source、不得 fallback：{sources!r}")
        source = next((item for item in sources
                       if isinstance(item, dict) and
                       item.get("name") in {SENDER_NODE, SENDER_DESCRIPTION}), None)
        require(source is not None and source.get("serial") and
                int(source.get("channels", 0)) == 2,
                f"私有 Audio/Source {SENDER_NODE} 的 serial/2 物理声道未出现在手动枚举结果：{sources!r}")
        if expected_serial:
            require(str(source.get("serial")) == expected_serial,
                    f"重新连接后来源必须由操作者重新选定而非自动沿用旧 serial：{source!r}")
        combo = "audioRecord.sourceSelector"
        before = self.read(combo, "currentIndex", "currentText", "displayText", "count")
        require(int(before.get("currentIndex", -1)) == 0,
                f"刷新设备后应没有任何自动选中/回退来源：{before!r}")
        self.click_required(combo)
        self.dbg("key", objectName=combo, key="Home")
        self.dbg("key", objectName=combo, key="Down")
        self.dbg("key", objectName=combo, key="Enter")
        selected = self.panel_values()
        require(str(selected.get("selectedSourceSerial", "")) == str(source.get("serial", "")) and
                int(selected.get("selectedSourceChannels", 0)) == 2,
                f"真实 ComboBox 用户输入没有选择所需私有源：selected={selected!r}, source={source!r}")
        after = self.read(combo, "currentIndex", "currentText", "displayText", "count")
        current_text = str(after.get("currentText", after.get("displayText", "")))
        source_name = str(source.get("name", ""))
        require(int(after.get("currentIndex", -1)) == 1 and
                source_name in current_text and "2 声道" in current_text,
                f"PipeWire 源选择器没有明确展示唯一的 2 声道 private source：{after!r}")
        self.record("manual_audio_source_selection", {
            "source": {"serial": source.get("serial"), "name": source.get("name"),
                       "channels": source.get("channels")},
            "selector_before": before, "selector_after": after,
            "selected_state": selected,
        })
        return source

    def route_tracks(self, track_ids: list[str]) -> None:
        require(len(track_ids) >= 2 and len(set(track_ids)) == len(track_ids),
                f"录音至少需要两条不同音频轨：{track_ids!r}")
        for index, track_id in enumerate(track_ids):
            prefix = f"audioRecord.route.{track_id}"
            include = prefix + ".include"
            require(self.dbg("bounds", objectName=prefix).get("visible") is True,
                    f"真实轨道路由卡不可见：{prefix}")
            include_values = self.read(include, "checked", "enabled")
            require(include_values.get("enabled") is True,
                    f"来源选择后轨道路由复选框未启用：{include_values!r}")
            if include_values.get("checked") is not True:
                self.click_required(include)
            require(self.read(include, "checked").get("checked") is True,
                    f"真实 UI 没有勾选录入轨道：{track_id}")
            mode_name = prefix + ".mode"
            mode_before = self.read(mode_name, "currentIndex", "currentText", "displayText")
            require(int(mode_before.get("currentIndex", -1)) == 0 and
                    "单声道" in str(mode_before.get("currentText", mode_before.get("displayText", ""))),
                    f"物理输入必须显式路由为单声道：{mode_before!r}")
            left = prefix + ".left"
            before = self.read(left, "currentIndex", "currentText", "displayText", "count")
            require(int(before.get("currentIndex", -2)) == -1 and
                    int(before.get("count", 0)) == 2,
                    f"路由应先无预选输入且只显示两个实际硬件声道：{before!r}")
            self.click_required(left)
            self.dbg("key", objectName=left, key="Home")
            for _ in range(index):
                self.dbg("key", objectName=left, key="Down")
            self.dbg("key", objectName=left, key="Enter")
            after = self.read(left, "currentIndex", "currentText", "displayText", "count")
            label = str(after.get("currentText", after.get("displayText", "")))
            require(int(after.get("currentIndex", -1)) == index and
                    f"硬件索引 {index}" in label,
                    f"必须明确将轨道 {track_id} 路由至物理硬件索引 {index}：{after!r}")
            mode_select = self.read(mode_name, "currentIndex", "currentText", "displayText")
            self.record("explicit_physical_channel_route", {
                "track_id": track_id, "route_card": prefix,
                "included": True, "mode": mode_select,
                "physical_channel_index": index, "left_input": after,
                "right_route": "absent for mono capture",
            })
    def set_route_inclusion(self, track_ids: list[str], include: bool) -> None:
        for track_id in track_ids:
            name = f"audioRecord.route.{track_id}.include"
            values = self.read(name, "checked", "enabled")
            require(values.get("enabled") is True,
                    f"轨道 {track_id} 的真实路由开关不可操作：{values!r}")
            if values.get("checked") is not include:
                self.click_required(name)
            require(self.read(name, "checked").get("checked") is include,
                    f"真实 UI 未设置轨道 {track_id} include={include}")

    def create_recovery_audio_tracks(self) -> None:
        before_ids = {str(track.get("id")) for track in self.read_project().get("tracks", [])
                      if track.get("kind") == "audio"}
        for expected_count in (1, 2):
            self.click_required("audioRecord.track.add")
            self.wait_for(f"真实 GUI 创建 recovery 音频轨 {expected_count}", lambda: (
                rows if len(rows := [track for track in self.read_project().get("tracks", [])
                                     if track.get("kind") == "audio" and
                                     str(track.get("id")) not in before_ids]) == expected_count
                else None), timeout=20)
            self.wait_private_clock_ready(before=f"recovery audio track {expected_count} created")
        project = self.read_project()
        tracks = sorted((track for track in project.get("tracks", [])
                         if track.get("kind") == "audio" and
                         str(track.get("id")) not in before_ids),
                        key=lambda item: int(item.get("order", 0)))
        require(len(tracks) == 2, f"global-stop/disconnect take 要求两条独立空白 recovery track：{tracks!r}")
        self.recovery_track_ids = [str(track["id"]) for track in tracks]
        self.set_route_inclusion(self.recording_track_ids, False)
        self.route_tracks(self.recovery_track_ids)
        self.record("two_recovery_tracks_created_and_only_them_armed_for_test_routes", {
            "recovery_tracks": tracks,
            "primary_tracks_excluded": self.recording_track_ids,
            "recovery_track_ids": self.recovery_track_ids,
            "source_still_selected": self.panel_values().get("selectedSourceSerial"),
            "transport": self.transport(),
        })
        self.capture("recording-recovery-00-empty-target-tracks-and-routes")

    def set_mode(self, mode: str) -> None:
        require(mode in {"record", "punch"}, f"未知录音模式：{mode}")
        self.click_required(f"audioRecord.mode.{mode}")
        updated = self.panel_values()
        require(updated.get("mode") == mode, f"真实 UI 没有选择 {mode} 模式：{updated!r}")

    def set_range(self, start_qn: int, end_qn: int,
                  project: dict[str, Any]) -> tuple[int, int]:
        start_frame = _frame_at_constant_tempo(project, start_qn)
        end_frame = _frame_at_constant_tempo(project, end_qn)
        for name, text in (("audioRecord.range.start.input", str(start_qn)),
                           ("audioRecord.range.end.input", str(end_qn))):
            item = self.dbg("bounds", objectName=name)
            require(item.get("visible") is True and item.get("enabled") is True,
                    f"QN range input 不可见或不可输入：{name}: {item!r}")
            self.dbg("key", objectName=name, key="A", modifiers=["ctrl"])
            self.dbg("key", objectName=name, text=text)
            self.dbg("key", objectName=name, key="Enter")
            observed = self.read(name, "text").get("text")
            require(str(observed) == text,
                    f"真实 QN 输入没有保持准确的范围值 {text}: {name}={observed!r}")
        panel = self.panel_values()
        require(str(panel.get("startInput")) == str(start_qn) and
                str(panel.get("endInput")) == str(end_qn),
                f"AudioRecordPanel 没有采用两个明确 QN 界限：{panel!r}")
        frame_label = str(self.read("audioRecord.range.frames", "text").get("text", ""))
        require(frame_label and str(start_frame) in frame_label and str(end_frame) in frame_label,
                f"面板必须通过 studio.musicTime 显示精确 [S,E) TimelineClock 帧边界；"
                f"expected={start_frame}/{end_frame}, readback={frame_label!r}")
        self.record("timeline_clock_half_open_range_readback", {
            "qn_start": start_qn, "qn_end": end_qn,
            "expected_start_frame": start_frame, "expected_end_frame": end_frame,
            "length_frames": end_frame - start_frame,
            "ui_frame_readback": frame_label,
            "timeline_clock": "studio.musicTime.frameAtQuarterNotes via AudioRecordPanel",
        })
        return start_frame, end_frame
    def set_stopped_timeline_bar(self, bar: float, expected_qn: float,
                                 project: dict[str, Any], *, label: str) -> dict[str, Any]:
        transport = self.transport()
        require(transport.get("playing") is False and transport.get("loopEnabled") is False,
                f"定位必须在已停止且未循环的全局时间线上执行：{transport!r}")
        meter_map = project.get("time_signature_map", [])
        require(len(meter_map) == 1 and
                meter_map[0].get("at") == {"numerator": 0, "denominator": 1} and
                meter_map[0].get("numerator") == 4 and
                meter_map[0].get("denominator") == 4,
                f"非零 bar seek fixture 应为单段 4/4 TimelineClock：{meter_map!r}")
        clock_qn = (bar - 1.0) * 4.0
        require(abs(clock_qn - expected_qn) < 1e-9 and bar > 1,
                f"非零停播定位 bar/QN oracle 不匹配：bar={bar}, qn={expected_qn}")
        self.dbg("doubleClick", objectName="transport.position")
        input_name = "transport.position.input"
        field = self.dbg("bounds", objectName=input_name)
        require(field.get("visible") is True and field.get("enabled") is True,
                f"真实 Transport position entry 不可用：{field!r}")
        text = str(bar)
        self.dbg("key", objectName=input_name, key="A", modifiers=["ctrl"])
        self.dbg("key", objectName=input_name, text=text)
        self.dbg("key", objectName=input_name, key="Enter")
        entered = self.read(input_name, "text").get("text")
        require(str(entered) == text, f"Transport bar entry 未采用非零时钟定位：{entered!r}")
        def position_is_set() -> dict[str, Any] | None:
            state = self.transport()
            return state if state.get("playing") is False and \
                abs(float(state.get("playheadQuarterNotes", -1)) - expected_qn) < 1e-9 else None
        positioned = self.wait_for(
            f"{label} 真实停播 playhead 定位到 {expected_qn} QN",
            position_is_set, timeout=45)
        self.record("real_qhd_transport_seek_while_stopped", {
            "bar_entry": text, "expected_qn": expected_qn,
            "transport": positioned, "sample_rate": project.get("sample_rate"),
            "input_method": "actual DebugBridge QtTest keystrokes into Transport Entry",
        })
        return positioned

    def arm_configuration(self, *, mode: str, start_qn: int, end_qn: int,
                          project: dict[str, Any], pre_label: str) -> tuple[int, int]:
        start_frame, end_frame = self.set_range(start_qn, end_qn, project)
        self.set_mode(mode)
        self.wait_private_clock_ready(before=f"{pre_label} before arm/start")
        transport = self.transport()
        require(transport.get("loopEnabled") is False,
                f"有限录音不能在播放循环中开始：{transport!r}")
        require(transport.get("playing") is False,
                f"必须从真实停止的时间线显式布防：{transport!r}")
        arm_button = self.dbg("bounds", objectName="audioRecord.action.arm")
        require(arm_button.get("visible") is True and arm_button.get("enabled") is True,
                f"完整源/路由/范围配置后真实布防按钮仍不可用：{arm_button!r}")
        self.capture(f"recording-{pre_label}-before-arm")
        self.click_required("audioRecord.action.arm")
        arm_state = self.panel_values()
        state = self.state()
        require(arm_state.get("armed") is True and state.get("active") is False and
                state.get("phase") in {"idle", "review"},
                f"布防必须只锁定配置，不得打开输入/开始录制：panel={arm_state!r}, state={state!r}")
        graph = self.pw_snapshot(pre_label + "-armed")
        self.require_no_capture_stream(graph, "布防但尚未明确开始")
        self.record("explicit_arm_does_not_open_input", {
            "panel": arm_state, "audioRecording": state,
            "pipewire": graph,
        })
        return start_frame, end_frame

    def start_from_armed(self, *, mode: str, pre_label: str) -> dict[str, Any]:
        panel_before = self.panel_values()
        state_before = self.state()
        start_control = self.dbg("bounds", objectName="audioRecord.action.start")
        require(panel_before.get("armed") is True and state_before.get("active") is False and
                start_control.get("visible") is True and start_control.get("enabled") is True,
                f"布防后的真实 Start control 必须可见且启用："
                f"panel={panel_before!r}, state={state_before!r}, start={start_control!r}")
        transport_before_click = self.transport()
        try:
            target_start_qn = float(panel_before.get("startInput", ""))
            playhead_before_click = float(transport_before_click.get("playheadQuarterNotes"))
            seek_required = not math.isclose(
                playhead_before_click, target_start_qn, rel_tol=0.0, abs_tol=1e-9)
        except (TypeError, ValueError):
            target_start_qn = None
            playhead_before_click = None
            seek_required = True
        notice_before = self.read("audioRecordPanel", "notice").get("notice")
        status_before = self.read("status.message", "text").get("text")
        click = self.click_required("audioRecord.action.start")
        require(click.get("sent") == "click",
                f"布防后 Start 必须通过 DebugBridge 真实 QtTest click 发送：{click!r}")
        notice_after = self.read("audioRecordPanel", "notice").get("notice")
        status_after = self.read("status.message", "text").get("text")
        host_after = self.dbg("stats", audioWorkspace=True)
        self.record("explicit_start_sent_from_armed_control", {
            "mode": mode, "panel_before": panel_before, "state_before": state_before,
            "start_control": start_control, "click": click,
            "request_notice_before": notice_before, "request_notice_after": notice_after,
            "studio_status_message_before": status_before, "studio_status_message_after": status_after,
            "transport_before_click": transport_before_click,
            "target_start_qn": target_start_qn, "pending_seek_required": seek_required,
            "host_stats_after_click": host_after,
        })
        if mode == "record":
            require("已请求录音" in str(notice_after),
                    f"GUI Start 必须将录音请求交给宿主；notice 未变为请求状态："
                    f"before={notice_before!r}, after={notice_after!r}")
        if mode == "punch":
            confirm = self.wait_for("真实 Punch acknowledgment 可见并启用", lambda: (
                item if (item := self.dbg("bounds", objectName="audioRecord.punch.confirm")).get("visible") is True
                and item.get("enabled") is True else None), timeout=10)
            self.capture(f"recording-{pre_label}-punch-confirm")
            self.record("explicit_punch_acknowledgement", {"confirm": confirm})
            checkbox_click = self.click_required("audioRecord.punch.confirm")
            checkbox_state = self.read("audioRecord.punch.confirm", "checked").get("checked")
            require(checkbox_click.get("sent") == "click" and checkbox_state is True,
                    f"必须通过真实 QML checkbox 明确确认补录范围："
                    f"click={checkbox_click!r}, checked={checkbox_state!r}")
            self.capture(f"recording-{pre_label}-punch-confirm-checked")
            dialog_ok = self.click_standard_dialog_ok(
                label=pre_label + "-punch-confirm",
                dialog_name="audioRecord.punch.dialog",
                acknowledgement_name="audioRecord.punch.confirm")
            request_notice = self.read("audioRecordPanel", "notice").get("notice")
            self.record("punch_start_request_notice_after_user_ack", {
                "notice": request_notice, "expected_text": "已请求补录",
                "checkbox_click": checkbox_click, "checkbox_checked": checkbox_state,
                "dialog_ok": dialog_ok,
            })
            require("已请求补录" in str(request_notice),
                    f"确认 Punch checkbox + standard Ok 后必须向宿主发送补录请求："
                    f"notice={request_notice!r}, dialog_ok={dialog_ok!r}")
        request_sent_at = time.monotonic()
        deadline = request_sent_at + 45.0
        last: dict[str, Any] = state_before
        while time.monotonic() < deadline:
            last = self.state()
            phase = str(last.get("phase", ""))
            elapsed = time.monotonic() - request_sent_at
            if last.get("active") is True and phase in {"preparing", "priming", "recording"}:
                transport_after = self.transport()
                if phase == "preparing" and seek_required:
                    graph = self.pw_snapshot(pre_label + "-seek-pending")
                    self.require_no_capture_stream(
                        graph, "confirmed nonzero pending seek must precede source open")
                    evidence = {
                        "state": last, "initial_state_before_click": state_before,
                        "target_start_qn": target_start_qn,
                        "playhead_before_click_qn": playhead_before_click,
                        "pending_seek_required": seek_required,
                        "elapsed_seconds": elapsed, "transport_after_click": transport_after,
                        "pipewire": graph,
                    }
                    self.evidence.setdefault("pending_seek_events", []).append(evidence)
                    self.record("active_pending_seek_before_input_open", evidence)
                else:
                    graph = self.pw_snapshot(pre_label + "-authorized-start")
                    self.record("active_start_acknowledged_after_user_click", {
                        "state": last, "initial_state_before_click": state_before,
                        "target_start_qn": target_start_qn,
                        "playhead_before_click_qn": playhead_before_click,
                        "pending_seek_required": seek_required, "phase": phase,
                        "elapsed_seconds": elapsed, "transport_after_click": transport_after,
                        "pipewire_after_authorized_start": graph,
                        "capture_streams_after_authorized_start": self.capture_streams(graph),
                    })
                return last
            if last != state_before and phase in {"error", "review"}:
                break
            time.sleep(0.05)
        elapsed = time.monotonic() - request_sent_at
        self.record("start_request_did_not_reach_active_phase", {
            "initial_state_before_click": state_before, "last_state": last,
            "target_start_qn": target_start_qn,
            "playhead_before_click_qn": playhead_before_click,
            "pending_seek_required": seek_required,
            "transport_before_click": transport_before_click,
            "elapsed_seconds": elapsed, "request_notice": notice_after,
        })
        raise AssertionError(
            f"明确开始后必须真实进入 active preparing/priming/recording，"
            f"elapsed={elapsed:.3f}s baseline={state_before!r} last={last!r}")

    def arm_then_start(self, *, mode: str, start_qn: int, end_qn: int,
                       project: dict[str, Any], pre_label: str) -> tuple[int, int]:
        start_frame, end_frame = self.arm_configuration(
            mode=mode, start_qn=start_qn, end_qn=end_qn,
            project=project, pre_label=pre_label)
        self.start_from_armed(mode=mode, pre_label=pre_label)
        return start_frame, end_frame

    def wait_recording_progress(self, *, minimum_frames: int,
                                label: str, timeout: float = 45) -> dict[str, Any]:
        def progressing() -> dict[str, Any] | None:
            state = self.state()
            if state.get("active") is True and state.get("phase") == "recording" and \
                    int(state.get("captured_frames", 0)) >= minimum_frames:
                return state
            if state.get("phase") == "error":
                raise AssertionError(f"{label} failed while preparing/recording: {state!r}")
            return None
        state = self.wait_for(label, progressing, timeout=timeout)
        require(int(state.get("dropped_frames", 0)) == 0,
                f"{label} has dropped input frames: {state!r}")
        return state

    def wait_review(self, *, expected_start: int, expected_end: int,
                    label: str, timeout: float = 20) -> tuple[dict[str, Any], dict[str, Any]]:
        def reviewed() -> tuple[dict[str, Any], dict[str, Any]] | None:
            state = self.state()
            take = next((item for item in state.get("takes", [])
                         if isinstance(item, dict) and
                         str(item.get("start_frame", "")) == str(expected_start) and
                         str(item.get("end_frame", "")) == str(expected_end)), None)
            if state.get("phase") == "review" and state.get("active") is False and take:
                return state, take
            if state.get("phase") == "error":
                raise AssertionError(f"{label} 结束时进入 error，而不是明确 review：{state!r}")
            return None
        state, take = self.wait_for(label, reviewed, timeout=timeout)
        require(str(state.get("start_frame")) == str(expected_start) and
                str(state.get("end_frame")) == str(expected_end),
                f"Review 状态的目标帧端点漂移：{state!r}")
        status_line = str(self.read("audioRecord.status", "text").get("text", ""))
        require("待检查" in status_line or "录音" in status_line,
                f"有限录制后应在可见 UI 中进入 review/待检查：{status_line!r}")
        self.record("finite_take_wait_review", {"state": state, "take": take,
                                                 "visible_status": status_line})
        self.capture(f"recording-{label}-review")
        return state, take

    def take_card_text(self, take_id: str) -> str:
        card = self.dbg("bounds", objectName=f"audioRecord.take.{take_id}")
        require(card.get("visible") is True and card.get("width", 0) > 0,
                f"真实录音 take residual 卡片不可见：{take_id}: {card!r}")
        values = self.read(f"audioRecord.take.{take_id}.status", "text")
        text = values.get("text")
        require(isinstance(text, str) and text,
                f"真实录音 take 卡片没有可读 target 状态：{take_id}: {values!r}")
        return text

    def reveal_take_action(self, take_id: str) -> dict[str, Any]:
        button_name = f"audioRecord.take.{take_id}.accept"
        panel = self.dbg("bounds", objectName="audioRecordPanel")
        before = self.dbg("bounds", objectName=button_name)
        panel_box = panel.get("bounds", {})
        panel_y = float(panel_box.get("y", 0))
        panel_height = float(panel_box.get("height", 0))
        viewport_top = panel_y + 88
        viewport_bottom = panel_y + panel_height - 12

        def is_revealed() -> dict[str, Any] | None:
            current = self.dbg("bounds", objectName=button_name)
            box = current.get("bounds", {})
            y = float(box.get("y", 0))
            bottom = y + float(box.get("height", 0))
            return current if y >= viewport_top and bottom <= viewport_bottom else None

        before_box = before.get("bounds", {})
        before_y = float(before_box.get("y", 0))
        before_bottom = before_y + float(before_box.get("height", 0))
        scroll_action: dict[str, Any] | None = None
        tree_record: dict[str, Any] | None = None
        if before_y < viewport_top or before_bottom > viewport_bottom:
            tree = self.read_tree(
                name=f"recording-{take_id}-scrollbar-tree.json",
                root="audioRecordPanel", max_depth=32)
            nodes: list[dict[str, Any]] = []

            def visit(node: Any) -> None:
                if not isinstance(node, dict):
                    return
                nodes.append(node)
                for child in node.get("children", []):
                    visit(child)

            visit(tree.get("tree", {}))
            bars = []
            for node in nodes:
                box = node.get("bounds", {})
                width = float(box.get("width", 0))
                height = float(box.get("height", 0))
                y = float(box.get("y", 0))
                if ("ScrollBar" in str(node.get("type", "")) and
                        node.get("visible") is True and node.get("enabled") is True and
                        width <= 24 and height >= 80 and
                        panel_y + 70 <= y and y + height <= panel_y + panel_height):
                    bars.append({"type": node.get("type"), "bounds": box})
            require(bars,
                    f"{button_name} 超出可视区，但可测量 ScrollBar 不存在："
                    f"panel={panel!r}, button={before!r}, tree={tree!r}")
            scrollbar = max(bars, key=lambda item: float(item["bounds"].get("y", 0)))
            bar_box = scrollbar["bounds"]
            click_x = float(bar_box["x"]) + float(bar_box["width"]) / 2
            click_y = float(bar_box["y"]) + float(bar_box["height"]) * 0.95
            scroll_action = self.click_window(
                click_x, click_y, evidence=f"take-scrollbar-{take_id}")
            try:
                after = self.wait_for(
                    f"真实 measured ScrollBar click 将 {button_name} 带入可见录音面板",
                    is_revealed, timeout=6)
            except TimeoutError as error:
                after = self.dbg("bounds", objectName=button_name)
                tree_record = {"scrollbars": bars, "tree_file": tree.get("file"),
                               "truncated": tree.get("truncated")}
                self.record("measured_take_scrollbar_did_not_reveal_accept_action", {
                    "take_id": take_id, "panel": panel, "button_before": before,
                    "scrollbar_click": scroll_action, "button_after": after,
                    "scrollbars": bars, "tree_file": tree.get("file"),
                    "truncated": tree.get("truncated"),
                })
                self.capture(f"recording-{take_id}-scrollbar-still-clipped")
                raise AssertionError(
                    f"{button_name} 仍未通过实际 ScrollBar 操作进入可视区："
                    f"{after!r}; bars={bars!r}"
                ) from error
            tree_record = {"scrollbars": bars, "tree_file": tree.get("file"),
                           "truncated": tree.get("truncated")}
        else:
            after = before
        self.record("real_scrollbar_gesture_reveals_take_action", {
            "take_id": take_id, "panel_bounds": panel_box,
            "viewport_global_y": [viewport_top, viewport_bottom],
            "button_before": before, "scrollbar_tree": tree_record,
            "scroll_action": scroll_action, "button_after": after,
        })
        return after
    def reveal_source_refresh(self) -> dict[str, Any]:
        """Use a measured visible ScrollBar gesture before clicking clipped source controls."""
        name = "audioRecord.sourceRefresh"
        panel = self.dbg("bounds", objectName="audioRecordPanel")
        panel_box = panel.get("bounds", {})
        panel_y = float(panel_box.get("y", 0))
        panel_height = float(panel_box.get("height", 0))
        viewport_top = panel_y + 88
        viewport_bottom = panel_y + panel_height - 12

        def visible_control() -> dict[str, Any] | None:
            item = self.dbg("bounds", objectName=name)
            box = item.get("bounds", {})
            y = float(box.get("y", 0))
            bottom = y + float(box.get("height", 0))
            return item if y >= viewport_top and bottom <= viewport_bottom else None

        before = self.dbg("bounds", objectName=name)
        if visible_control() is None:
            tree = self.read_tree(
                name="recording-source-refresh-scrollbar-tree.json",
                root="audioRecordPanel", max_depth=32)
            nodes: list[dict[str, Any]] = []

            def visit(node: Any) -> None:
                if not isinstance(node, dict):
                    return
                nodes.append(node)
                for child in node.get("children", []):
                    visit(child)

            visit(tree.get("tree", {}))
            bars = []
            for node in nodes:
                box = node.get("bounds", {})
                width = float(box.get("width", 0))
                height = float(box.get("height", 0))
                y = float(box.get("y", 0))
                if ("ScrollBar" in str(node.get("type", "")) and
                        node.get("visible") is True and node.get("enabled") is True and
                        width <= 24 and height >= 80 and
                        panel_y + 70 <= y and y + height <= panel_y + panel_height):
                    bars.append({"type": node.get("type"), "bounds": box})
            require(bars,
                    f"{name} 被 ScrollView 裁切且没有可测量的真实 ScrollBar："
                    f"panel={panel!r}, button={before!r}, tree={tree!r}")
            bar_box = max(bars, key=lambda item: float(item["bounds"].get("y", 0)))["bounds"]
            scroll_actions: list[dict[str, Any]] = []
            current = before
            for attempt in range(6):
                box = current.get("bounds", {})
                y = float(box.get("y", 0))
                bottom = y + float(box.get("height", 0))
                if y >= viewport_top and bottom <= viewport_bottom:
                    break
                fraction = 0.05 if y < viewport_top else 0.95
                x = float(bar_box["x"]) + float(bar_box["width"]) / 2
                click_y = float(bar_box["y"]) + float(bar_box["height"]) * fraction
                scroll_actions.append(self.click_window(
                    x, click_y, evidence=f"source-refresh-scrollbar-{attempt + 1}"))
                try:
                    current = self.wait_for(
                        f"真实 measured ScrollBar click 将 {name} 带入可视录音面板",
                        visible_control, timeout=2)
                except TimeoutError:
                    current = self.dbg("bounds", objectName=name)
            self.record("measured_scrollbar_reveals_source_refresh", {
                "panel_bounds": panel_box,
                "viewport_global_y": [viewport_top, viewport_bottom],
                "button_before": before, "button_after": current,
                "scrollbars": bars, "tree_file": tree.get("file"),
                "scroll_actions": scroll_actions,
            })
            before = current
        box = before.get("bounds", {})
        y = float(box.get("y", 0))
        bottom = y + float(box.get("height", 0))
        require(before.get("visible") is True and before.get("enabled") is True and
                y >= viewport_top and bottom <= viewport_bottom,
                f"{name} 必须通过真实滚动完全进入 AudioRecordPanel 可视区后才能点击："
                f"panel={panel!r}, control={before!r}, viewport={[viewport_top, viewport_bottom]!r}")
        return before
    @staticmethod
    def valid_take_intervals(take: dict[str, Any],
                             track_ids: list[str]) -> dict[str, list[tuple[int, int]]]:
        start = int(take.get("start_frame", -1))
        end = int(take.get("end_frame", -1))
        require(start >= 0 and end > start, f"take 不是合法的有限 requested [S,E)：{take!r}")
        result: dict[str, list[tuple[int, int]]] = {}
        for track_id in track_ids:
            holes = []
            for gap in take.get("gaps", []):
                gap_tracks = set(str(item) for item in gap.get("tracks", []))
                if track_id not in gap_tracks:
                    continue
                hole_start = int(gap.get("start_frame", -1))
                hole_end = int(gap.get("end_frame", -1))
                require(gap.get("exact") is True and start <= hole_start < hole_end <= end,
                        f"只接受可精确定位且位于请求范围内的 gap：{gap!r}")
                holes.append((hole_start, hole_end))
            holes.sort()
            cursor = start
            valid: list[tuple[int, int]] = []
            for hole_start, hole_end in holes:
                require(hole_start >= cursor,
                        f"同一轨道的记录 gap 重叠或逆序：track={track_id} holes={holes!r}")
                if cursor < hole_start:
                    valid.append((cursor, hole_start))
                cursor = hole_end
            if cursor < end:
                valid.append((cursor, end))
            require(valid, f"take 没有任何可验证有效的轨道数据：track={track_id}, gaps={holes!r}")
            result[track_id] = valid
        return result


    def accept_take(self, take: dict[str, Any], *, label: str) -> dict[str, Any]:
        take_id = str(take.get("id", ""))
        require(take_id, f"Review take 没有稳定 ID：{take!r}")
        button = self.reveal_take_action(take_id)
        status_text = self.take_card_text(take_id)
        require(button.get("visible") is True and button.get("enabled") is True,
                f"完整 take 应等待用户显式 accept：{button!r}")
        self.record("visible_take_review_before_accept", {
            "take_id": take_id, "take": take, "status_text": status_text,
            "accept_button": button,
        })
        self.click_required(f"audioRecord.take.{take_id}.accept")
        return {"take_id": take_id, "status_text": status_text, "button": button}
    def click_standard_dialog_ok(self, *, label: str, dialog_name: str,
                                 acknowledgement_name: str) -> dict[str, Any]:
        tree = self.dbg("tree", maxDepth=16)
        tree_file = self.write_json(f"recording-{label}-dialog-tree.json", tree)
        flattened: list[dict[str, Any]] = []

        def visit(node: Any) -> None:
            if not isinstance(node, dict):
                return
            flattened.append(node)
            for child in node.get("children", []):
                visit(child)

        visit(tree.get("tree", {}))
        screen_w, screen_h = (int(part) for part in QHD.split("x")[:2])
        dialog_item: dict[str, Any] | None = None
        try:
            measured = self.dbg("bounds", objectName=dialog_name)
            if measured.get("visible") is True:
                dialog_item = {"bounds": measured.get("bounds", {}),
                               "objectName": dialog_name,
                               "type": measured.get("type", "")}
        except RuntimeError:
            dialog_item = None
        if dialog_item is None:
            popup_candidates = []
            for node in flattened:
                box = node.get("bounds", {})
                width = float(box.get("width", 0))
                height = float(box.get("height", 0))
                center_x = float(box.get("x", 0)) + width / 2
                center_y = float(box.get("y", 0)) + height / 2
                if (node.get("visible") is True and "PopupItem" in str(node.get("type", "")) and
                        250 <= width <= 700 and 120 <= height <= 500 and
                        abs(center_x - screen_w / 2) < screen_w * 0.15 and
                        abs(center_y - screen_h / 2) < screen_h * 0.2):
                    popup_candidates.append(node)
            require(len(popup_candidates) == 1,
                    f"{dialog_name} 没有唯一可测量的居中 PopupItem："
                    f"{popup_candidates!r}; tree={tree_file!r}")
            dialog_item = popup_candidates[0]
        popup = dialog_item.get("bounds", {})
        px = float(popup.get("x", 0))
        py = float(popup.get("y", 0))
        pw = float(popup.get("width", 0))
        ph = float(popup.get("height", 0))
        require(pw >= 250 and ph >= 120,
                f"{dialog_name} 的实际 dialog bounds 无效：{dialog_item!r}")
        measured_buttons: dict[tuple[float, float, float, float], list[dict[str, Any]]] = {}
        for node in flattened:
            if node.get("visible") is not True or node.get("enabled") is not True:
                continue
            if "Button" not in str(node.get("type", "")):
                continue
            if node.get("objectName") == acknowledgement_name:
                continue
            box = node.get("bounds", {})
            x, y = float(box.get("x", 0)), float(box.get("y", 0))
            width, height = float(box.get("width", 0)), float(box.get("height", 0))
            center_x, center_y = x + width / 2, y + height / 2
            if (34 <= width <= 180 and 20 <= height <= 64 and
                    px <= center_x <= px + pw and py <= center_y <= py + ph and
                    center_y >= py + ph * 0.55):
                key = (round(x, 3), round(y, 3), round(width, 3), round(height, 3))
                measured_buttons.setdefault(key, []).append(node)
        require(len(measured_buttons) == 2,
                f"{dialog_name} 必须有两个实际可测量 standard buttons (Ok/Cancel)："
                f"{measured_buttons!r}; dialog={dialog_item!r}; tree={tree_file!r}")
        ok_bounds, ok_nodes = min(measured_buttons.items(), key=lambda item: item[0][0])
        x = ok_bounds[0] + ok_bounds[2] / 2
        y = ok_bounds[1] + ok_bounds[3] / 2
        button = {"standard_button_role": "Ok (leftmost measured QDialogButtonBox control)",
                  "bounds": {"x": ok_bounds[0], "y": ok_bounds[1],
                             "width": ok_bounds[2], "height": ok_bounds[3]},
                  "tree_items": ok_nodes}
        click = self.click_window(x, y, evidence=label + "-dialog-ok")
        require(click.get("sent") == "click",
                f"{dialog_name} 已勾选后必须从真实测量 standard Ok 坐标发送 QtTest click：{click!r}")
        result = {"dialog": dialog_item, "dialog_object_name": dialog_name,
                  "acknowledgement_object_name": acknowledgement_name,
                  "measured_ok_candidate": button,
                  "window_point": {"x": x, "y": y}, "click": click,
                  "tree_file": tree_file,
                  "action_acknowledgement": "caller awaits actual host/session state transition"}
        self.record("dialog_measured_standard_ok_click_sent", result)
        return result

    def click_recovery_dialog_ok(self, *, label: str) -> dict[str, Any]:
        result = self.click_standard_dialog_ok(
            label=label, dialog_name="audioRecord.recovery.dialog",
            acknowledgement_name="audioRecord.recovery.confirm")
        self.record("recovery_confirmation_measured_ok_click_sent", result)
        return result

    def confirm_recovery_accept(self, take: dict[str, Any], *, label: str) -> dict[str, Any]:
        take_id = str(take.get("id", ""))
        require(take_id and (take.get("partial") is True or take.get("recovered") is True),
                f"只对真实 partial/recovered take 启动 recovery confirmation：{take!r}")
        require(self.client is not None, "恢复确认前 SDK 未连接")
        old_head = str(self.sdk_summary(self.client, branch="main").get("revision", ""))
        accepted_button = self.reveal_take_action(take_id)
        card_status = self.take_card_text(take_id)
        if accepted_button.get("enabled") is not True:
            ui_readiness = self.read("audioRecordPanel", "serviceReady", "active", "phase",
                                     "armed", "sourceReady", "outputReady", "rangeReady", "armReady")
            status_line = self.read("audioRecord.status", "text").get("text", "")
            self.record("take_accept_disabled_before_confirmation_diagnostics", {
                "take": take, "take_card_status": card_status,
                "current_project_id": self.project_id,
                "current_branch": "main", "current_head": old_head,
                "take_expected_head": take.get("expected_head"),
                "panel": self.panel_values(), "ui_readiness": ui_readiness,
                "visible_status_line": status_line, "accept_button": accepted_button,
            })
            self.capture(f"recording-{label}-accept-disabled")
        require(accepted_button.get("visible") is True and accepted_button.get("enabled") is True,
                f"有效 partial/recovered take 应只提供显式 accept，不得自动提交："
                f"take={take!r}, card_status={card_status!r}, current_head={old_head!r}, "
                f"button={accepted_button!r}")
        self.click_required(f"audioRecord.take.{take_id}.accept")
        checkbox = self.dbg("bounds", objectName="audioRecord.recovery.confirm")
        checkbox_state = self.read("audioRecord.recovery.confirm", "checked", "text", "enabled")
        require(checkbox.get("visible") is True and checkbox.get("enabled") is True and
                checkbox_state.get("checked") is False and
                "仅提交实际捕获" in str(checkbox_state.get("text", "")),
                f"接受 partial/recovered 前必须由人明确勾选“只提交实际数据”："
                f"bounds={checkbox!r}, state={checkbox_state!r}")
        self.capture(f"recording-{label}-recovery-confirm-before-ack")
        self.click_required("audioRecord.recovery.confirm")
        checked = self.read("audioRecord.recovery.confirm", "checked")
        require(checked.get("checked") is True,
                f"恢复确认 checkbox 未由真实点击勾选：{checked!r}")
        dialog = self.click_recovery_dialog_ok(label=label)
        self.record("explicit_recovery_partial_accept_acknowledged", {
            "take": take, "head_before": old_head, "accept_button_before": accepted_button,
            "checkbox": checkbox_state, "checked_after_real_click": checked, "dialog_ok": dialog,
        })
        return {"take_id": take_id, "head_before": old_head,
                "accept_button": accepted_button, "dialog_ok": dialog}

    def _copy_track_audio_media(self, result: dict[str, Any], name: str) -> dict[str, Any]:
        """Copy only the SDK-issued WAV artifact inside this synthetic recording root."""
        require(self.client is not None and
                self.client.negotiated_capabilities.get("local_file_refs") is True,
                "SDK track audio media requires negotiated provider local_file_refs")
        media = result.get("media", {})
        require(isinstance(media, dict) and media.get("mime_type") == "audio/wav",
                f"SDK track audio must expose an audio/wav media reference: {media!r}")
        source_path = media.get("path")
        require(isinstance(source_path, str) and source_path,
                f"SDK track audio media has no provider-authorized local path: {media!r}")
        cache_root = (self.project_root / ".observation-cache").resolve(strict=True)
        source = Path(source_path)
        require(source.is_absolute(), f"SDK track media reference must be absolute: {source}")
        resolved_source = source.resolve(strict=True)
        require(resolved_source.is_relative_to(cache_root) and resolved_source.is_file(),
                f"SDK track media path must resolve only inside this root's observation cache: "
                f"{resolved_source} (cache={cache_root})")
        reported_bytes = media.get("bytes")
        require(isinstance(reported_bytes, int) and not isinstance(reported_bytes, bool) and
                0 < reported_bytes <= 2 * 1024 * 1024,
                f"SDK track audio media has invalid bounded byte metadata: {media!r}")
        payload = resolved_source.read_bytes()
        digest = hashlib.sha256(payload).hexdigest()
        require(len(payload) == reported_bytes and
                (not media.get("sha256") or digest == str(media["sha256"]).lower()),
                f"SDK track audio media bytes/hash do not match their descriptor: {media!r}")
        require(payload.startswith(b"RIFF") and payload[8:12] == b"WAVE",
                "SDK track audio artifact is not a RIFF/WAVE file")
        destination = self.out / name
        destination.write_bytes(payload)
        destination.chmod(0o600)
        copied = destination.read_bytes()
        copied_digest = hashlib.sha256(copied).hexdigest()
        require(copied_digest == digest,
                f"SDK track audio artifact copy failed SHA-256 verification: {digest} != {copied_digest}")
        return {
            "path": str(destination), "source_path": str(resolved_source),
            "mime_type": "audio/wav", "bytes": len(copied),
            "source_sha256": digest, "sha256": copied_digest,
            "copy_verified": True,
            "retrieval": "provider_authorized_private_observation_cache",
        }

    def _track_audio(self, track_id: str, start_frame: int, end_frame: int,
                     filename: str) -> tuple[dict[str, Any], list[int], dict[str, Any]]:
        require(self.client is not None, "SDK 未连接")
        summary = self.sdk_summary(self.client, branch="main")
        submission = self.client.listen(
            branch="main", revision=str(summary.get("revision", "")),
            signal="track", track_id=track_id, solo=True,
            start_frame=start_frame, end_frame=end_frame, sample_rate=SAMPLE_RATE,
            format="pcm16", channel="mono", gain_db=0.0,
        )
        result = self.observe_job(self.client, submission, "track-pcm-" + filename,
                                  branch="main", timeout=90)
        media = result.get("media", {})
        media_mime = media.get("mime_type") if isinstance(media, dict) else None
        mime_type = str(result.get("mime_type") or media_mime or result.get("media_mode") or "")
        require(result.get("frame_start") == start_frame and
                result.get("frame_end") == end_frame and
                result.get("frame_count") == end_frame - start_frame and
                mime_type == "audio/wav",
                f"SDK track listen 必须返回目标的精确有限区间和 audio/wav："
                f"requested=[{start_frame},{end_frame}), media_mime={mime_type!r}, result={result!r}")
        copied = self._copy_track_audio_media(result, filename)
        copied_path = Path(copied["path"])
        copied_path.chmod(0o600)
        payload = copied_path.read_bytes()
        require(hashlib.sha256(payload).hexdigest() == copied["sha256"],
                f"SDK listen WAV 副本哈希不符：{copied!r}")
        with wave.open(BytesIO(payload), "rb") as wav:
            require(wav.getframerate() == SAMPLE_RATE and wav.getnframes() == end_frame - start_frame and
                    wav.getnchannels() == 2 and wav.getsampwidth() == 2,
                    f"SDK track PCM WAV 应为精确 48kHz / dual-mono / PCM16："
                    f"rate={wav.getframerate()} frames={wav.getnframes()} channels={wav.getnchannels()} "
                    f"width={wav.getsampwidth()}")
            raw = wav.readframes(wav.getnframes())
        frames = list(struct.iter_unpack("<hh", raw))
        require(len(frames) == end_frame - start_frame,
                f"SDK WAV PCM 帧数不匹配：{len(frames)}")
        require(all(left == right for left, right in frames),
                "单声道录音轨通过 SDK listen 应是双单声道，左右 PCM 必须相等")
        samples = [left for left, _right in frames]
        return result, samples, copied

    def assert_pitch(self, samples: list[int], *, expected_hz: int,
                     competitor_hz: int, offset: int = SAMPLE_RATE // 4,
                     label: str) -> dict[str, float]:
        count = SAMPLE_RATE // 2
        expected = _tone_amplitude(samples, SAMPLE_RATE, expected_hz, offset, count)
        competitor = _tone_amplitude(samples, SAMPLE_RATE, competitor_hz, offset, count)
        require(expected > 0.04 and expected > max(competitor, 0.0001) * 8,
                f"{label} 必须含可听的 {expected_hz}Hz 而非 {competitor_hz}Hz："
                f"expected={expected:.6f}, competitor={competitor:.6f}")
        return {"expected_hz": float(expected_hz), "expected_amplitude": expected,
                "competitor_hz": float(competitor_hz), "competitor_amplitude": competitor,
                "window_start_frame": offset, "window_frames": count}

    def created_audio_tracks(self) -> list[dict[str, Any]]:
        project = self.read_project()
        ids = set(self.recording_track_ids)
        return [item for item in project.get("tracks", [])
                if item.get("id") in ids and item.get("kind") == "audio"]

    def wait_private_clock_ready(self, *, before: str) -> dict[str, Any]:
        require(self.client is not None, "private clock readiness 需要 SDK session")
        target_revision = str(self.sdk_summary(self.client, branch="main").get("revision", ""))
        require(target_revision, f"{before} 缺少 SDK 当前 main head")
        previous_frame: int | None = None
        stable_samples = 0
        observed: dict[str, Any] = {}

        def ready() -> dict[str, Any] | None:
            nonlocal previous_frame, stable_samples, observed
            stats = self.dbg("stats")
            controller = stats.get("controller", {})
            engine = stats.get("engine", {})
            project = controller.get("project", {})
            transport = controller.get("transport", {})
            engine_transport = engine.get("transport", {})
            counters = engine.get("counters", {})
            revision = str(project.get("revisionId", ""))
            frame_value = engine_transport.get("timeline_frame")
            observed = {
                "target_revision": target_revision,
                "project_revision": revision,
                "project_loading": project.get("loading"),
                "audio_available": engine.get("audio_available"),
                "pipewire_connected": engine.get("pipewire_connected"),
                "active_revision": engine.get("active_revision"),
                "graph_compiling": engine.get("graph_compiling"),
                "graph_error": engine.get("graph_error", ""),
                "engine_transport": engine_transport,
                "controller_transport": transport,
                "rendered_callbacks": counters.get("rendered_callbacks", 0),
            }
            if not isinstance(frame_value, (int, float)):
                previous_frame = None
                stable_samples = 0
                return None
            frame = int(frame_value)
            observed["timeline_frame"] = frame
            worker_ready = (
                revision == target_revision and project.get("loading") is False and
                engine.get("audio_available") is True and engine.get("pipewire_connected") is True and
                str(engine.get("active_revision", "")) == revision and
                engine.get("graph_compiling") is False and not engine.get("graph_error") and
                transport.get("playing") is False and engine_transport.get("state") == "stopped" and
                int(counters.get("rendered_callbacks", 0)) > 0
            )
            if not worker_ready:
                previous_frame = None
                stable_samples = 0
                return None
            stable_samples = stable_samples + 1 if frame == previous_frame else 1
            previous_frame = frame
            observed["stable_frame_samples"] = stable_samples
            return dict(observed) if stable_samples >= 3 else None

        try:
            result = self.wait_for(
                f"{before} 等待与 SDK HEAD 匹配的实时图和稳定停播时钟",
                ready, timeout=45)
        except TimeoutError as error:
            loop_control: dict[str, Any] = {}
            try:
                loop_control = {
                    "bounds": self.dbg("bounds", objectName="transport.loop"),
                    "checked": self.read("transport.loop", "checked").get("checked"),
                }
            except Exception as read_error:
                loop_control = {"read_error": str(read_error)}
            self.record("private_clock_graph_ready_gate_timed_out", {
                "before": before, "last_engine_state": observed,
                "loop_control_even_if_worker_inactive": loop_control,
            })
            raise AssertionError(
                f"{before} 实时图未在 45s 内与当前 HEAD 对齐；"
                f"loop 控件状态={loop_control!r}, engine={observed!r}"
            ) from error
        self.record("private_clock_ready_before_transport_or_record_action", {
            "before": before, **result,
        })
        return result

    def prepare_tracks_and_saved_root(self) -> None:
        require(self.client is not None, "SDK 未连接")
        summary, before, before_meta = self.snapshot("recording-before-track-create")
        before_tracks = {str(item.get("id")) for item in before.get("tracks", [])}
        before_ids = {str(item.get("id")) for item in before.get("tracks", [])
                      if item.get("kind") == "audio"}
        self.show_record_panel()
        initial = self.state()
        require(initial.get("active") is False and initial.get("phase") == "idle" and
                initial.get("sources") == [] and initial.get("takes") == [],
                f"启动/进入录音页不能自动枚举设备、fallback 或打开输入：{initial!r}")
        require(self.panel_values().get("selectedSourceSerial", "") == "" and
                self.read("audioRecord.action.arm", "enabled").get("enabled") is False,
                "没有设备和物理路由时不得自动选源或允许布防")
        self.require_no_capture_stream(self.pw_snapshot("startup"), "桌面启动及录音页打开")
        self.capture("recording-00-qhd-no-source-no-fallback")

        for index in range(2):
            self.click_required("audioRecord.track.add")
            expected_count = index + 1
            new_tracks = self.wait_for(
                f"真实录音 UI 创建第 {expected_count} 条空白音频轨",
                lambda: (items if len(items := [track for track in self.read_project().get("tracks", [])
                                                if track.get("kind") == "audio" and
                                                str(track.get("id")) not in before_ids]) == expected_count
                         else None), timeout=20)
            require(len(new_tracks) == expected_count,
                    f"每次添加只应创建一条空白 audio 轨：{new_tracks!r}")
            self.wait_private_clock_ready(before=f"audio track {expected_count} created")
        created = [track for track in self.read_project().get("tracks", [])
                   if track.get("kind") == "audio" and str(track.get("id")) not in before_ids]
        require(len(created) == 2 and len({str(item.get("id")) for item in created}) == 2,
                f"真实 GUI 应新增两条不同 audio tracks：{created!r}")
        self.recording_track_ids = [str(track["id"]) for track in created]
        self.record("two_audio_tracks_created_in_real_record_panel", {
            "before_project": summary, "before_project_sha256": before_meta["sha256"],
            "before_track_ids": sorted(before_tracks), "new_tracks": created,
            "after_track_ids": self.recording_track_ids,
            "creation_surface": "audioRecord.track.add real QML button",
        })
        self.capture("recording-01-two-real-audio-tracks")

        self.project_root.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.project_root.parent.chmod(0o700)
        saved = self.save_as_copy_via_gui(self.project_root)
        self.project_id = str(saved.get("id", ""))
        require(self.project_id and self.project_root.is_dir() and
                (self.project_root / "project.json").is_file(),
                f"必须先通过真实 Save As 建立同一私有录音根：{saved!r}")
        self.wait_private_clock_ready(before="recording root Save As graph adoption")
        project = self.read_project()
        self.recording_track_ids = [str(track.get("id")) for track in project.get("tracks", [])
                                    if track.get("kind") == "audio" and
                                    str(track.get("id")) not in before_ids]
        require(len(self.recording_track_ids) == 2,
                f"Save As 根没有保留 UI 创建的两条 audio track：{self.recording_track_ids!r}")
        saved_summary, saved_project, saved_evidence = self.snapshot("recording-root-after-save-as")
        require(saved_project.get("id") == self.project_id and
                saved_evidence["revision"] == saved_summary.get("revision"),
                f"Save As 真实根 identity/head 不一致：{saved_summary!r}")
        self.record("recording_root_saved_before_any_capture", {
            "path": str(self.project_root), "project_id": self.project_id,
            "revision": saved_summary.get("revision"),
            "track_ids": self.recording_track_ids,
            "root_contents": sorted(path.name for path in self.project_root.iterdir()),
        })
        self.capture("recording-02-private-recording-root-ready")

    def configure_source_and_routes(self, *, left_hz: int, right_hz: int,
                                    label: str) -> dict[str, Any]:
        self.reveal_source_refresh()
        self.click_required("audioRecord.sourceRefresh")
        state = self.wait_for("人工刷新输入设备后读取 path-free Audio/Source 列表", lambda: (
            value if (value := self.state()).get("sources") else None), timeout=15)
        source = self.select_audio_source_manually()
        self.route_tracks(self.recording_track_ids)
        graph = self.pw_snapshot(label + "-source-selected")
        sender_nodes = self.sender_nodes(graph)
        all_sources = [node for node in graph["nodes"] if node["media_class"] == "Audio/Source"]
        require(len(sender_nodes) == 1 and sender_nodes[0]["name"] == SENDER_NODE and
                sender_nodes[0]["media_class"] == "Audio/Source" and
                len(all_sources) == 1 and all_sources[0]["id"] == sender_nodes[0]["id"],
                f"只应看到唯一私有测试 Audio/Source；不得采用其他/default/monitor source："
                f"sender={sender_nodes!r}, all_sources={all_sources!r}")
        require(str(self.panel_values().get("selectedSourceSerial", "")) == str(source.get("serial", "")),
                f"输入必须由 UI 显式选中的真实 source serial 定向："
                f"selected={self.panel_values()!r}, source={source!r}")
        self.require_no_capture_stream(graph, "手动选源并分别路由后、尚未布防/录制")
        self.record("private_source_selected_without_open_stream", {
            "state": state, "source": {"serial": source.get("serial"),
                                          "name": source.get("name"),
                                          "channels": source.get("channels")},
            "pipewire": graph, "left_hz": left_hz, "right_hz": right_hz,
            "track_ids": self.recording_track_ids,
        })
        return source

    def assert_accepted_track_intervals(self, project: dict[str, Any], *,
                                        intervals_by_track: dict[str, list[tuple[int, int]]],
                                        label: str) -> dict[str, Any]:
        observed: dict[str, list[tuple[int, int]]] = {}
        for track_id, expected in intervals_by_track.items():
            clips = [clip for clip in project.get("clips", [])
                     if str(clip.get("track_id")) == track_id and clip.get("asset_id")]
            spans = sorted((int(clip.get("absolute_frame_anchor", -1)),
                            int(clip.get("absolute_frame_anchor", -1)) +
                            int(clip.get("absolute_duration_frames", 0))) for clip in clips)
            require(spans == expected,
                    f"{label} 轨道 {track_id} 应只保留明确的半开绝对帧片段 {expected!r}，实际 {spans!r}; {clips!r}")
            require(all(int(clip.get("absolute_duration_frames", 0)) > 0 and
                        clip.get("timebase") == "absolute" for clip in clips),
                    f"{label} 音频 clip 必须具有稳定有限 absolute endpoints：{clips!r}")
            observed[track_id] = spans
        self.record(label + "_exact_absolute_clip_ranges", {
            "expected": intervals_by_track, "observed": observed,
            "clips": [clip for clip in project.get("clips", [])
                      if str(clip.get("track_id")) in intervals_by_track],
        })
        return observed
    def assert_punch_preserves_source_bounds(self, before: dict[str, Any],
                                             after: dict[str, Any], *,
                                             track_ids: list[str], start_frame: int,
                                             punch_start: int, punch_end: int,
                                             end_frame: int) -> dict[str, list[tuple[int, int]]]:
        observed: dict[str, list[tuple[int, int]]] = {}
        retained: dict[str, Any] = {}
        for track_id in track_ids:
            before_clips = [
                clip for clip in before.get("clips", [])
                if str(clip.get("track_id")) == track_id and clip.get("asset_id") and
                int(clip.get("absolute_frame_anchor", -1)) == start_frame and
                int(clip.get("absolute_duration_frames", 0)) == end_frame - start_frame
            ]
            require(len(before_clips) == 1,
                    f"Punch 前每轨须有唯一完整的 source clip [S,E)："
                    f"track={track_id}, clips={before_clips!r}")
            original = before_clips[0]
            after_clips = [
                clip for clip in after.get("clips", [])
                if str(clip.get("track_id")) == track_id and clip.get("asset_id")
            ]
            same_id = [clip for clip in after_clips
                       if str(clip.get("id", "")) == str(original.get("id", ""))]
            require(len(same_id) == 1,
                    f"Punch 必须保留同一 ID 的原始 source clip，而不是拆除/替换："
                    f"track={track_id}, original={original!r}, after={after_clips!r}")
            preserved = same_id[0]
            source_fields = (
                "id", "track_id", "asset_id", "absolute_frame_anchor",
                "absolute_duration_frames", "timebase", "source_start_frame",
                "source_end_frame", "source_offset", "length", "start",
            )
            changed_source = {
                field: {"before": original.get(field), "after": preserved.get(field)}
                for field in source_fields if original.get(field) != preserved.get(field)
            }
            require(not changed_source,
                    f"Punch 不得改变原 clip 的 ID/asset/source 或绝对 finite bounds："
                    f"track={track_id}, changed={changed_source!r}")
            mask = preserved.get("playback_mask")
            require(mask not in (None, "", [], {}),
                    f"同一原始 source clip 必须用非空 playback_mask 保护 exclusive Punch 区间："
                    f"track={track_id}, clip={preserved!r}")
            overlays = [
                clip for clip in after_clips
                if str(clip.get("id", "")) != str(original.get("id", "")) and
                int(clip.get("absolute_frame_anchor", -1)) < punch_end and
                int(clip.get("absolute_frame_anchor", -1)) +
                int(clip.get("absolute_duration_frames", 0)) > punch_start
            ]
            require(overlays,
                    f"Punch accept 必须在目标音轨增加与 [P,Q) 相交的有效内容："
                    f"track={track_id}, range=[{punch_start},{punch_end}), "
                    f"clips={after_clips!r}")
            spans = sorted(
                (int(clip.get("absolute_frame_anchor", -1)),
                 int(clip.get("absolute_frame_anchor", -1)) +
                 int(clip.get("absolute_duration_frames", 0)))
                for clip in after_clips)
            require(all(clip.get("timebase") == "absolute" and
                        int(clip.get("absolute_duration_frames", 0)) > 0
                        for clip in after_clips),
                    f"Punch 后每个 clip 都必须保留稳定有限 absolute bounds：{after_clips!r}")
            observed[track_id] = spans
            retained[track_id] = {
                "original_clip_before": original,
                "same_id_original_after": preserved,
                "playback_mask": mask,
                "punch_overlays": overlays,
                "clip_intervals_after": spans,
            }
        self.record("punch_same_id_source_bounds_and_playback_masks_preserved", {
            "requested_original_range": [start_frame, end_frame],
            "exclusive_punch_range": [punch_start, punch_end],
            "tracks": retained,
        })
        return observed


    def verify_pending_seek_stop_cancels_before_input_open(self) -> None:
        require(self.client is not None, "SDK 未连接")
        self.wait_private_clock_ready(before="before first finite-record loop input")
        initial_transport = self.transport()
        require(initial_transport.get("playing") is False,
                f"有限录音前必须先真实停止时间线：{initial_transport!r}")
        if initial_transport.get("loopEnabled") is True:
            loop_button = self.dbg("bounds", objectName="transport.loop")
            loop_checked = self.read("transport.loop", "checked")
            require(loop_button.get("visible") is True and loop_button.get("enabled") is True and
                    loop_checked.get("checked") is True,
                    f"Demo 初始循环只能通过真实可用的 transport.loop 控件关闭："
                    f"button={loop_button!r}, checked={loop_checked!r}")
            click_result = self.click_required("transport.loop")
            loop_checked_immediately = self.read("transport.loop", "checked")
            self.record("real_transport_loop_control_clicked_once", {
                "before": initial_transport, "button": loop_button,
                "checked_before": loop_checked, "click": click_result,
                "checked_immediately_after_click": loop_checked_immediately,
                "acknowledgement": "wait for worker clear_loop graph adoption before checking UI state",
            })
            loop_ack: dict[str, Any] = {}

            def loop_clear_acknowledged() -> dict[str, Any] | None:
                current = self.transport()
                loop_ack.clear()
                loop_ack.update(current)
                return dict(current) if current.get("loopEnabled") is False else None

            try:
                initial_transport = self.wait_for(
                    "worker clear_loop graph ACK updates transport.loopEnabled=false",
                    loop_clear_acknowledged, timeout=45)
            except TimeoutError as error:
                stats = self.dbg("stats")
                try:
                    after_button = {
                        "bounds": self.dbg("bounds", objectName="transport.loop"),
                        "checked": self.read("transport.loop", "checked").get("checked"),
                    }
                except Exception as read_error:
                    after_button = {"read_error": str(read_error)}
                self.record("transport_loop_clear_worker_ack_timed_out", {
                    "transport_before": loop_ack or initial_transport,
                    "transport_after": self.transport(), "engine_stats": stats.get("engine", {}),
                    "controller_stats": stats.get("controller", {}),
                    "loop_button_after_45s": after_button,
                })
                raise AssertionError(
                    f"45s 内 worker 未 ACK 清除 transport loop；"
                    f"transport={loop_ack or initial_transport!r}, "
                    f"control={after_button!r}, stats={stats!r}"
                ) from error
            graph_ready = self.wait_private_clock_ready(before="after worker ACK of first clear_loop")
            loop_checked_after_ack = self.read("transport.loop", "checked")
            require(loop_checked_after_ack.get("checked") is False,
                    f"worker ACK 与新图稳定后 UI 仍显示循环开启：{loop_checked_after_ack!r}")
            self.record("real_transport_loop_worker_acknowledged_and_graph_stable", {
                "transport_after_ack": initial_transport,
                "loop_checked_immediately_after_click": loop_checked_immediately,
                "loop_checked_after_worker_ack": loop_checked_after_ack,
                "stable_graph": graph_ready,
            })
        self.record("finite_recording_explicitly_disables_any_demo_loop", {
            "transport": initial_transport, "loop_control": "transport.loop",
        })
        project = self.read_project()
        head_before = str(self.sdk_summary(self.client, branch="main").get("revision", ""))
        state_before = self.state()
        sources_before = state_before.get("sources", [])
        selected_before = self.panel_values().get("selectedSourceSerial", "")
        take_ids_before = sorted(str(item.get("id")) for item in state_before.get("takes", [])
                                 if isinstance(item, dict))
        require(selected_before and sources_before,
                "pending seek cancellation 需要一个已手动枚举/选择的输入源")
        self.set_stopped_timeline_bar(3.0, 8.0, project, label="pending-seek-cancel")
        self.arm_configuration(mode="record", start_qn=RECORD_START_QN,
                               end_qn=RECORD_END_QN, project=project,
                               pre_label="pending-cancel")
        pending = self.start_from_armed(mode="record", pre_label="pending-cancel")
        require(pending.get("active") is True and pending.get("phase") == "preparing",
                f"真实非零 backward seek 必须处于 pending active 状态：{pending!r}")
        stop = self.dbg("bounds", objectName="audioRecord.action.stop")
        require(stop.get("visible") is True and stop.get("enabled") is True,
                f"pending-seek 阶段应提供真实可用取消/停止：{stop!r}")
        self.click_required("audioRecord.action.stop")
        def seek_cancelled() -> dict[str, Any] | None:
            state = self.state()
            return state if state.get("active") is False and state.get("phase") in {"idle", "review"} else None
        stopped = self.wait_for("取消 pending seek 后 recorder 退出 active 而未开启输入",
                                seek_cancelled, timeout=10)
        require(sorted(str(item.get("id")) for item in stopped.get("takes", [])
                       if isinstance(item, dict)) == take_ids_before and
                stopped.get("sources") == sources_before and
                self.panel_values().get("armed") is False and
                self.panel_values().get("selectedSourceSerial") == selected_before and
                self.transport().get("playing") is False,
                f"pending seek stop 不得留下 take、重新枚举/改源、隐式布防或继续播放：{stopped!r}")
        graph = self.pw_snapshot("pending-seek-cancelled")
        self.require_no_capture_stream(graph, "pending seek 被停止时必须先关闭/从未打开输入")
        self.dbg("waitFrame", timeoutMs=1000)
        tick_state = self.state()
        tick_graph = self.pw_snapshot("pending-seek-cancelled-after-tick")
        self.require_no_capture_stream(tick_graph, "取消后的后续 UI/output tick 不得自动打开输入")
        require(tick_state.get("active") is False and tick_state.get("sources") == sources_before and
                sorted(str(item.get("id")) for item in tick_state.get("takes", [])
                       if isinstance(item, dict)) == take_ids_before,
                f"停止后的后续 tick 必须保持取消且不枚举/生成 take：{tick_state!r}")
        current_summary = self.sdk_summary(self.client, branch="main")
        require(current_summary.get("revision") == head_before,
                f"取消 pending seek 不得提交工程内容：{head_before} -> {current_summary!r}")
        self.record("stop_cancels_real_pending_seek_before_source_open", {
            "pending_state": pending, "stop_control": stop, "stopped_state": stopped,
            "after_following_tick": tick_state, "pipewire_after_cancel": graph,
            "pipewire_after_tick": tick_graph, "revision_before": head_before,
            "revision_after": current_summary.get("revision"),
            "enumeration_unchanged": True, "source_opened": False,
        })
        self.capture("recording-02-pending-seek-cancelled-before-source-open")

    def verify_global_transport_stop_finishes_partial_take(self) -> None:
        require(self.client is not None, "SDK 未连接")
        project = self.read_project()
        before_digest = project_content_digest(project)
        start_frame, end_frame = self._range_from_qn(1, 9, project)
        self.set_stopped_timeline_bar(3.0, 8.0, project, label="transport-stop-partial")
        start, end = self.arm_configuration(mode="record", start_qn=1, end_qn=9,
                                            project=project, pre_label="transport-stop")
        require((start, end) == (start_frame, end_frame),
                "transport.stop case 的 UI/TimelineClock 帧范围不一致")
        self.start_from_armed(mode="record", pre_label="transport-stop")
        progressed = self.wait_recording_progress(minimum_frames=2 * SAMPLE_RATE,
                                                  label="全局 transport.stop 前已真实捕获两秒 PCM",
                                                  timeout=45)
        before_stop = self.transport()
        require(before_stop.get("playing") is True and
                2.5 < float(before_stop.get("playheadQuarterNotes", -1)) < 9.0,
                f"transport.stop 必须在非零 timeline 的有限 E 之前停止真实播放：{before_stop!r}")
        self.capture("recording-transport-stop-before-global-stop")
        self.click_required("transport.stop")
        def user_stop_review() -> tuple[dict[str, Any], dict[str, Any]] | None:
            current = self.state()
            finalized = next((item for item in current.get("takes", [])
                              if isinstance(item, dict) and
                              str(item.get("start_frame", "")) == str(start_frame) and
                              item.get("partial") is True and item.get("reason") == "userStop"), None)
            if current.get("active") is False and current.get("phase") == "review" and finalized:
                return current, finalized
            return None

        try:
            state, take = self.wait_for(
                "全局 transport.stop 结束为实际捕获终点的 partial review",
                user_stop_review, timeout=45)
        except TimeoutError:
            after_stop_state = self.state()
            after_stop_graph = self.pw_snapshot("transport-stop-after-review-timeout")
            self.record("global_transport_stop_review_timeout_diagnostics", {
                "requested_frames": [start_frame, end_frame],
                "audio_recording_state": after_stop_state,
                "transport": self.transport(),
                "panel": self.panel_values(),
                "pipewire_after_stop": after_stop_graph,
            })
            self.capture("recording-transport-stop-timeout-diagnostic")
            raise
        require(state.get("active") is False and state.get("phase") == "review" and
                str(state.get("start_frame", "")) == str(start_frame) and
                str(state.get("end_frame", "")) == str(end_frame) and
                self.panel_values().get("armed") is False and
                self.transport().get("playing") is False,
                f"transport.stop 后必须结束为原请求 [S,E) 的非活动 review："
                f"state={state!r}, panel={self.panel_values()!r}, transport={self.transport()!r}")
        captured = int(take.get("captured_frames", 0))
        actual_end = start_frame + captured
        gaps = take.get("gaps", [])
        expected_tracks = set(self.recording_track_ids)
        gaps_by_track: dict[str, list[dict[str, Any]]] = {
            track_id: [] for track_id in self.recording_track_ids}
        require(isinstance(gaps, list) and gaps,
                f"transport.stop 截止 E 前必须显式报告未录尾段 gap，而非静默补为音频：{take!r}")
        for gap in gaps:
            require(isinstance(gap, dict),
                    f"transport.stop gap 必须是可读的结构化区间：{gap!r}")
            gap_tracks = set(str(track_id) for track_id in gap.get("tracks", []))
            require(gap_tracks and gap_tracks.issubset(expected_tracks) and
                    gap.get("exact") is True and gap.get("reason") == "interrupted" and
                    int(gap.get("start_frame", -1)) == actual_end and
                    int(gap.get("end_frame", -1)) == end_frame,
                    f"transport.stop 只能报告每路精确尾部未捕获区间 "
                    f"[{actual_end},{end_frame})，不得有前导/内部 gap：{gap!r}")
            for track_id in gap_tracks:
                gaps_by_track[track_id].append(gap)
        require(take.get("partial") is True and take.get("mode") == "record" and
                take.get("state") == "finalized" and take.get("reason") == "userStop" and
                take.get("unknown_residual") is False and
                captured >= 2 * SAMPLE_RATE and captured < end_frame - start_frame and
                int(take.get("dropped_frames", 0)) == 0 and
                str(take.get("start_frame", "")) == str(start_frame) and
                str(take.get("end_frame", "")) == str(end_frame) and
                actual_end < end_frame and
                all(len(track_gaps) == 1 for track_gaps in gaps_by_track.values()) and
                set(gaps_by_track) == expected_tracks,
                f"全局 transport.stop 必须结束于实际捕获终点，并为两路精确报告 [actual_end,E) gap："
                f"actual_end={actual_end}; gaps={gaps!r}; take={take!r}")
        require(set(str(track) for track in take.get("tracks", [])) == set(self.recording_track_ids),
                f"全局 stop 的多轨 partial take 路由不精确：{take!r}")
        valid_intervals = self.valid_take_intervals(take, self.recording_track_ids)
        require(all(stop_end - stop_start >= SAMPLE_RATE // 2 + SAMPLE_RATE // 4
                    for ranges in valid_intervals.values() for stop_start, stop_end in ranges),
                f"transport.stop partial 每轨须有足够实际 PCM 可验证：{valid_intervals!r}")
        self.record("global_transport_stop_early_finalizes_only_actual_pcm_before_E", {
            "captured_before_stop": progressed, "transport_before_stop": before_stop,
            "take": take, "requested_frames": [start_frame, end_frame],
            "actual_stop_frame": actual_end, "gaps": take.get("gaps"),
            "valid_track_intervals": valid_intervals,
            "transport_after_stop": self.transport(),
        })
        self.capture("recording-transport-stop-partial-review")

        acknowledgement = self.confirm_recovery_accept(take, label="transport-stop-partial")
        committed_before = str(acknowledgement["head_before"])
        accepted = self.wait_for("显式确认后 global-stop partial 有效子区间被 Session 接收", lambda: (
            project_now if len(project_now := self.read_project().get("clips", [])) > 0 and
            self.sdk_summary(self.client, branch="main").get("revision") != committed_before and
            all(any(str(clip.get("track_id")) == track_id and clip.get("asset_id")
                    for clip in project_now) for track_id in self.recording_track_ids) else None),
            timeout=30)
        committed_summary, committed_project, _meta = self.snapshot("transport-stop-partial-accepted")
        self.assert_accepted_track_intervals(committed_project,
                                             intervals_by_track=valid_intervals,
                                             label="transport_stop_partial_accept")
        measured: dict[str, Any] = {}
        for index, track_id in enumerate(self.recording_track_ids):
            longest = max(valid_intervals[track_id], key=lambda span: span[1] - span[0])
            _result, samples, media = self._track_audio(
                track_id, longest[0], longest[1], f"transport-stop-partial-{index}.wav")
            pitch = self.assert_pitch(samples, expected_hz=INPUT_TONES[index],
                                      competitor_hz=INPUT_TONES[1 - index],
                                      label=f"transport-stop-partial-track-{index}")
            measured[track_id] = {"media": media, "pitch": pitch, "interval": longest}
        self.record("global_stop_partial_explicit_accept_contains_only_audible_valid_subset", {
            "pre_accept_content_sha256": before_digest,
            "accepted_revision": committed_summary.get("revision"),
            "valid_intervals": valid_intervals, "pitch_proof": measured,
            "explicit_recovery_acknowledgement": acknowledgement,
            "accepted_project": accepted.get("id") if isinstance(accepted, dict) else None,
        })
        self.capture("recording-transport-stop-partial-accepted-valid-pcm")

        accepted_revision = str(committed_summary.get("revision", ""))
        self.click_required("edit.undo")
        undone_summary = self.wait_for("全局 transport.stop partial 接受可通过一次 GUI Undo 撤回", lambda: (
            current if (current := self.sdk_summary(self.client, branch="main")).get("revision") !=
            accepted_revision and not any(str(clip.get("track_id")) in self.recording_track_ids
                                          and clip.get("asset_id")
                                          for clip in self.read_project().get("clips", [])) else None),
            timeout=25)
        restored = self.read_project()
        require(project_content_digest(restored) == before_digest and
                self.transport().get("playing") is False,
                "一次 Undo 后必须精确恢复 stop 前音轨、且 transport 仍停播")
        self.record("global_transport_stop_partial_accept_then_one_undo", {
            "accepted_revision": accepted_revision, "undo_revision": undone_summary.get("revision"),
            "content_sha256_before": before_digest,
            "content_sha256_after_undo": project_content_digest(restored),
            "transport_stopped": True,
        })
        self.capture("recording-transport-stop-partial-undo-restored")

    def record_review_accept_and_undo_redo(self) -> tuple[int, int]:
        require(self.client is not None, "SDK 未连接")
        project = self.read_project()
        self.start_audio_sender(*INPUT_TONES)
        source = self.configure_source_and_routes(left_hz=INPUT_TONES[0],
                                                  right_hz=INPUT_TONES[1],
                                                  label="record")
        self.capture("recording-03-private-input-selected-and-two-routes")
        self.verify_pending_seek_stop_cancels_before_input_open()
        self.verify_global_transport_stop_finishes_partial_take()
        project = self.read_project()
        start_frame, end_frame = self._range_from_qn(RECORD_START_QN, RECORD_END_QN, project)
        stopped_position = self.set_stopped_timeline_bar(
            3.0, 8.0, project, label="full-record-nonzero-stopped-position")
        req_start, req_end = self.arm_then_start(
            mode="record", start_qn=RECORD_START_QN, end_qn=RECORD_END_QN,
            project=project, pre_label="full")
        require((req_start, req_end) == (start_frame, end_frame), "range oracle changed before start")
        starting = self.wait_recording_progress(minimum_frames=1,
                                                label="实际录音音频流进入 recording 阶段")
        start_transport = self.transport()
        observed_start_qn = float(start_transport.get("playheadQuarterNotes", -1))
        require(start_transport.get("playing") is True and
                RECORD_START_QN <= observed_start_qn < RECORD_START_QN + 1.0 and
                str(starting.get("start_frame")) == str(req_start),
                f"从非零停播位置 8QN 开始时必须实际 seek 到请求 S=4QN 并以真实 anchor 录音："
                f"stopped={stopped_position!r}, transport={start_transport!r}, state={starting!r}")
        graph = self.pw_snapshot("recording-active")
        capture_nodes = self.capture_streams(graph)
        source_nodes = self.sender_nodes(graph)
        all_sources = [node for node in graph["nodes"] if node["media_class"] == "Audio/Source"]
        require(len(source_nodes) == 1 and len(capture_nodes) == 1 and
                len(all_sources) == 1 and all_sources[0]["id"] == source_nodes[0]["id"],
                f"明确开始后必须只有所选私有 source 与一个 audio capture stream："
                f"source={source_nodes!r}, all_sources={all_sources!r}, inputs={capture_nodes!r}")
        selected_serial = str(self.panel_values().get("selectedSourceSerial", ""))
        require(selected_serial and selected_serial == str(source.get("serial", "")),
                f"实际 capture 必须使用 UI 明确选择的 source serial："
                f"selected={selected_serial!r}, source={source!r}")
        source_ids = {node["id"] for node in source_nodes}
        capture_ids = {node["id"] for node in capture_nodes}
        private_sink_ids = {node["id"] for node in graph["nodes"]
                            if node["name"] == "divisi-test-sink" and
                            node["media_class"] == "Audio/Sink"}
        source_links = [link for link in graph["links"] if link["output_node"] in source_ids]
        links = [link for link in source_links if link["input_node"] in capture_ids]
        off_target_links = [link for link in source_links
                            if link["input_node"] not in capture_ids and
                            link["input_node"] not in private_sink_ids]
        require(links and not off_target_links,
                f"真实 capture 必须直连所选 source serial；除 shared-clock private sink 外不得 monitor/crossmix："
                f"capture_links={links!r}, off_target_links={off_target_links!r}")
        self.record("explicit_record_start_opens_only_selected_audio_source", {
            "state": starting, "pipewire": graph, "source_serial": source.get("serial"),
            "capture_streams": capture_nodes, "correlated_links": links,
            "requested_half_open_frames": [req_start, req_end],
            "stopped_before_start_qn": stopped_position.get("playheadQuarterNotes"),
            "seek_target_qn": RECORD_START_QN,
            "actual_playhead_when_first_pcm_arrived": observed_start_qn,
            "first_recording_anchor_frame": starting.get("start_frame"),
        })
        self.capture("recording-04-live-recording-indicator-qhd")
        _, take = self.wait_review(expected_start=req_start, expected_end=req_end,
                                   label="有限录音结束后真实进入 review", timeout=20)
        require(take.get("mode") == "record" and take.get("partial") is False and
                take.get("recovered") is False and int(take.get("dropped_frames", 0)) == 0 and
                not take.get("gaps"),
                f"完整有限录制不能静默接受、掉帧、partial 或带 gap：{take!r}")
        require(set(str(track) for track in take.get("tracks", [])) == set(self.recording_track_ids),
                f"Take 元数据必须精确覆盖两条不同路由轨道：{take!r}")
        completed_transport = self.transport()
        require(completed_transport.get("playing") is False,
                f"有限录音到 E 后 transport 应停止而非继续产生尾部写入：{completed_transport!r}")
        self.require_no_capture_stream(self.pw_snapshot("recording-after-finite-review"),
                                       "有限录音完成后不得保持无解释的输入监控/流")
        require(int(take.get("captured_frames", 0)) == req_end - req_start,
                f"完整 finite take 捕获帧数必须精确等于 [S,E) 长度：{take!r}")
        take_id = str(take["id"])
        reviewed_cards = {"take_id": take_id, "status": self.take_card_text(take_id)}
        accepted = self.accept_take(take, label="finite-record")
        committed = self.wait_for("SDK inspect 可见 explicit accept 后两条新录音 clip", lambda: (
            project_now if len(project_now := self.read_project().get("clips", [])) >= 2 and
            all(any(str(clip.get("track_id")) == track_id and clip.get("asset_id")
                    for clip in project_now) for track_id in self.recording_track_ids) else None),
            timeout=30)
        summary, committed_project, committed_meta = self.snapshot("recording-accepted")
        expected_intervals = {track_id: [(req_start, req_end)] for track_id in self.recording_track_ids}
        accepted_ranges = self.assert_accepted_track_intervals(
            committed_project, intervals_by_track=expected_intervals, label="accepted_record")
        self.capture("recording-05-explicit-accept-two-tracks")

        pitch_results: dict[str, Any] = {}
        for track_id, frequency, other, name in (
                (self.recording_track_ids[0], INPUT_TONES[0], INPUT_TONES[1], "track-220hz"),
                (self.recording_track_ids[1], INPUT_TONES[1], INPUT_TONES[0], "track-440hz")):
            result, samples, media = self._track_audio(track_id, req_start, req_end,
                                                       f"{name}.wav")
            first_pitch = self.assert_pitch(samples, expected_hz=frequency,
                                            competitor_hz=other, offset=0,
                                            label=name + "-first-anchor-window")
            last_pitch = self.assert_pitch(
                samples, expected_hz=frequency, competitor_hz=other,
                offset=len(samples) - SAMPLE_RATE // 2,
                label=name + "-last-exclusive-window")
            pitch_results[track_id] = {
                "listen": result, "media": media, "expected_hz": frequency,
                "first_anchor_window": first_pitch, "last_finite_window": last_pitch,
                "nonzero_pcm_at_first_and_last_windows": True,
            }
        require(pitch_results[self.recording_track_ids[0]]["expected_hz"] !=
                pitch_results[self.recording_track_ids[1]]["expected_hz"],
                "SDK 可听的两条 physical channel track 必须有不同音高")
        self.record("accepted_tracks_are_distinct_audible_220_and_440_hz", {
            "accepted_revision": summary.get("revision"),
            "asset_track_intervals": accepted_ranges,
            "reviewed_take": take, "reviewed_card": reviewed_cards,
            "explicit_accept": accepted, "pitch_measurements": pitch_results,
        })

        before_undo_revision = str(summary.get("revision", ""))
        before_undo_digest = project_content_digest(committed_project)
        self.click_required("edit.undo")
        undone_summary = self.wait_for("一次 GUI Undo 撤回整个录音接受事务", lambda: (
            current if (current := self.sdk_summary(self.client, branch="main")).get("revision") !=
            before_undo_revision and not any(str(clip.get("track_id")) in self.recording_track_ids
                                              and clip.get("asset_id")
                                              for clip in self.read_project().get("clips", [])) else None),
            timeout=25)
        undone_project = self.read_project()
        require(len([track for track in undone_project.get("tracks", [])
                    if str(track.get("id")) in self.recording_track_ids]) == 2,
                f"单次 Undo 不得移除录音前创建的轨道：{undone_project.get('tracks')!r}")
        self.capture("recording-06-single-undo-restores-pre-take")
        self.click_required("edit.redo")
        redone_summary = self.wait_for("一次 GUI Redo 恢复完全相同的录音接受事务", lambda: (
            current if (current := self.sdk_summary(self.client, branch="main")).get("revision") !=
            undone_summary.get("revision") and all(
                any(str(clip.get("track_id")) == track_id and clip.get("asset_id")
                    for clip in self.read_project().get("clips", []))
                for track_id in self.recording_track_ids) else None), timeout=25)
        redone_project = self.read_project()
        require(project_content_digest(redone_project) == before_undo_digest,
                "一次 Redo 后工程内容必须精确恢复，不比较会随 revision 变化的历史元数据")
        for track_id, original in expected_intervals.items():
            self.assert_accepted_track_intervals(redone_project,
                                                 intervals_by_track={track_id: original},
                                                 label="redo_record")
        self.record("one_gui_undo_and_one_gui_redo_restore_exact_take", {
            "before_revision": before_undo_revision, "undo_revision": undone_summary.get("revision"),
            "redo_revision": redone_summary.get("revision"),
            "before_content_sha256": before_undo_digest,
            "redo_content_sha256": project_content_digest(redone_project),
            "two_tracks_retained_during_undo": True,
        })
        self.capture("recording-07-single-redo-restores-take")
        return req_start, req_end

    @staticmethod
    def _range_from_qn(start_qn: int, end_qn: int,
                       project: dict[str, Any]) -> tuple[int, int]:
        return (_frame_at_constant_tempo(project, start_qn),
                _frame_at_constant_tempo(project, end_qn))

    def verify_punch(self, start_frame: int, end_frame: int) -> None:
        require(self.client is not None, "SDK 未连接")
        project = self.read_project()
        punch_start, punch_end = self._range_from_qn(PUNCH_START_QN, PUNCH_END_QN, project)
        require(start_frame < punch_start < punch_end < end_frame,
                f"Punch 区间必须严格嵌在已有完整录音中：{start_frame}/{punch_start}/{punch_end}/{end_frame}")
        base_pcm: dict[str, list[int]] = {}
        for track_id, name in zip(self.recording_track_ids, ("before-punch-220.wav", "before-punch-440.wav")):
            _result, samples, _media = self._track_audio(track_id, start_frame, end_frame, name)
            base_pcm[track_id] = samples
        self.record("punch_existing_audio_reference", {
            "start_frame": start_frame, "end_frame": end_frame,
            "punch_start_frame": punch_start, "punch_end_frame": punch_end,
            "outside_left_frames": punch_start - start_frame,
            "outside_right_frames": end_frame - punch_end,
            "tracks": self.recording_track_ids,
        })
        self.stop_audio_sender()
        def source_disconnected_without_capture() -> dict[str, Any] | None:
            graph = self.pw_snapshot("punch-source-terminated-before-refresh")
            if not self.sender_nodes(graph) and not self.capture_streams(graph):
                return graph
            return None
        disconnected_graph = self.wait_for(
            "SIGTERM/wait 后真实 Audio/Source 消失且 capture stream 已关闭",
            source_disconnected_without_capture, timeout=10)
        self.require_no_capture_stream(disconnected_graph,
                                       "sender 已退出、但尚未刷新输入源")
        state_before_refresh = self.state()
        panel_before_refresh = self.panel_values()
        self.record("sender_exit_closes_capture_before_explicit_refresh", {
            "state_before_refresh": state_before_refresh,
            "panel_before_refresh": panel_before_refresh,
            "pipewire_without_sender_or_capture": disconnected_graph,
        })
        refresh_button = self.reveal_source_refresh()
        require(refresh_button.get("visible") is True and refresh_button.get("enabled") is True,
                f"sender 退出后应能显式刷新来源：{refresh_button!r}")
        refresh_click = self.click_required("audioRecord.sourceRefresh")
        require(refresh_click.get("sent") == "click",
                f"显式来源刷新必须通过真实 QtTest click：{refresh_click!r}")
        state_after_click = self.state()
        panel_after_click = self.panel_values()
        source_selector_after_click = self.read(
            "audioRecord.sourceSelector", "currentIndex").get("currentIndex")
        route_after_click = {
            track_id: {
                "included": self.read(
                    f"audioRecord.route.{track_id}.include", "checked").get("checked"),
                "left_current_index": self.read(
                    f"audioRecord.route.{track_id}.left", "currentIndex").get("currentIndex"),
            } for track_id in self.recording_track_ids
        }
        notice_after_click = self.read("audioRecordPanel", "notice").get("notice")
        status_after_click = self.read("status.message", "text").get("text")
        self.record("explicit_source_refresh_click_clears_local_pin_and_routes", {
            "button": refresh_button, "click": refresh_click,
            "state_after_click": state_after_click, "panel_after_click": panel_after_click,
            "source_selector_current_index": source_selector_after_click,
            "routes_after_click": route_after_click,
            "notice_after_click": notice_after_click,
            "studio_status_after_click": status_after_click,
        })
        require(panel_after_click.get("selectedSourceSerial") == "" and
                panel_after_click.get("selectedSourceChannels") == 0 and
                panel_after_click.get("armed") is False and
                source_selector_after_click == 0 and
                all(item["included"] is False and item["left_current_index"] == -1
                    for item in route_after_click.values()) and
                "已清除旧设备" in str(notice_after_click),
                f"真实刷新 click 必须先同步清除 QML source pin/channel routes："
                f"panel={panel_after_click!r}, source_index={source_selector_after_click!r}, "
                f"routes={route_after_click!r}, notice={notice_after_click!r}")
        def source_cleared_after_refresh() -> dict[str, Any] | None:
            state = self.state()
            panel = self.panel_values()
            if state.get("sources") == [] and state.get("active") is False and \
                    panel.get("selectedSourceSerial") == "" and panel.get("armed") is False:
                return {"state": state, "panel": panel}
            return None
        try:
            refreshed = self.wait_for(
                "用户显式刷新后清除旧 source/route 并保持未布防",
                source_cleared_after_refresh, timeout=10)
        except TimeoutError as error:
            diagnostics = {
                "source_refresh_button": self.dbg("bounds", objectName="audioRecord.sourceRefresh"),
                "state": self.state(), "panel": self.panel_values(),
                "source_selector": self.read("audioRecord.sourceSelector", "currentIndex"),
                "studio_status": self.read("status.message", "text"),
                "record_status": self.read("audioRecord.status", "text"),
                "notice": self.read("audioRecordPanel", "notice"),
                "route_controls": route_after_click,
                "pipewire": self.pw_snapshot("punch-source-refresh-timeout"),
            }
            self.record("explicit_source_refresh_timeout_diagnostics", diagnostics)
            raise AssertionError(
                f"real explicit source refresh did not clear host source projection: {diagnostics!r}") from error
        no_source_graph = self.pw_snapshot("punch-source-disconnected")
        self.require_no_capture_stream(no_source_graph, "sender 退出、刷新空源列表后")
        require(not self.sender_nodes(no_source_graph),
                f"SIGTERM + wait 后 sender Audio/Source 必须从私有图消失：{no_source_graph!r}")
        self.record("manual_source_refresh_clears_disconnected_route", {
            "explicit_refresh_control": "audioRecord.sourceRefresh",
            "refreshed_state": refreshed,
            "pipewire_after_refresh": no_source_graph,
        })

        self.start_audio_sender(*PUNCH_TONES)
        graph = self.pw_snapshot("punch-new-source-before-select")
        self.require_no_capture_stream(graph, "新 sender 重新出现但尚未显式刷新/选择")
        source = self.configure_source_and_routes(left_hz=PUNCH_TONES[0],
                                                  right_hz=PUNCH_TONES[1],
                                                  label="punch")
        require(source.get("serial"), f"新 source 必须重新获取真实 serial：{source!r}")
        _, pre_punch, _ = self.snapshot("punch-before")
        self.set_stopped_timeline_bar(
            PUNCH_START_QN / 4.0 + 1.0, float(PUNCH_START_QN),
            pre_punch, label="punch-start")
        req_start, req_end = self.arm_then_start(
            mode="punch", start_qn=PUNCH_START_QN, end_qn=PUNCH_END_QN,
            project=pre_punch, pre_label="punch")
        require((req_start, req_end) == (punch_start, punch_end), "Punch range oracle changed before start")
        self.wait_recording_progress(minimum_frames=1, label="Punch 明确确认后进入真实 recording")
        graph = self.pw_snapshot("punch-active")
        require(self.capture_streams(graph) and
                any(link["output_node"] in {node["id"] for node in self.sender_nodes(graph)}
                    for link in graph["links"]),
                f"经补录确认后应连接第二个明确选择的真实输入：{graph!r}")
        _, take = self.wait_review(expected_start=punch_start, expected_end=punch_end,
                                   label="有限 Punch 结束后 review", timeout=20)
        require(take.get("mode") == "punch" and take.get("partial") is False and
                int(take.get("captured_frames", 0)) == punch_end - punch_start and
                int(take.get("dropped_frames", 0)) == 0 and not take.get("gaps"),
                f"成功补录 must 保持精确 [P,Q) 且无掉帧/gap：{take!r}")
        require(set(str(track) for track in take.get("tracks", [])) == set(self.recording_track_ids),
                f"Punch take 必须只影响两个明确的目标音轨：{take!r}")
        self.capture("recording-08-punch-review-exact-range")
        self.accept_take(take, label="punch")
        self.wait_for("GUI accept Punch 后 SDK project 可见替换片段", lambda: (
            clips if all((clips := [clip for clip in self.read_project().get("clips", [])
                                    if str(clip.get("track_id")) == track_id and clip.get("asset_id")])
                         for track_id in self.recording_track_ids) else None), timeout=30)
        summary, after, _meta = self.snapshot("punch-accepted")
        punch_structure = self.assert_punch_preserves_source_bounds(
            pre_punch, after, track_ids=self.recording_track_ids,
            start_frame=start_frame, punch_start=punch_start,
            punch_end=punch_end, end_frame=end_frame)
        self._primary_ranges_before_recovery = {
            track_id: list(spans) for track_id, spans in punch_structure.items()
        }
        self.capture("recording-09-punch-accepted-qhd")

        post_pcm: dict[str, list[int]] = {}
        pitches: dict[str, Any] = {}
        for index, (track_id, old_hz, new_hz) in enumerate(zip(
                self.recording_track_ids, INPUT_TONES, PUNCH_TONES)):
            _result, samples, media = self._track_audio(
                track_id, start_frame, end_frame, f"after-punch-track-{index}.wav")
            left_count = punch_start - start_frame
            center_count = punch_end - punch_start
            right_offset = punch_end - start_frame
            require(samples[:left_count] == base_pcm[track_id][:left_count] and
                    samples[right_offset:] == base_pcm[track_id][right_offset:],
                    f"补录不得改变 [S,P) 与 [Q,E) 的任一外侧 PCM sample：track={track_id}")
            old_left = self.assert_pitch(samples, expected_hz=old_hz,
                                         competitor_hz=new_hz, offset=0,
                                         label=f"{track_id}-left-outside")
            new_center = self.assert_pitch(samples, expected_hz=new_hz,
                                           competitor_hz=old_hz,
                                           offset=left_count + SAMPLE_RATE // 4,
                                           label=f"{track_id}-punch-interior")
            old_right = self.assert_pitch(samples, expected_hz=old_hz,
                                          competitor_hz=new_hz,
                                          offset=right_offset + SAMPLE_RATE // 4,
                                          label=f"{track_id}-right-outside")
            post_pcm[track_id] = samples
            pitches[track_id] = {"media": media, "left_original": old_left,
                                 "punch_interior": new_center, "right_original": old_right,
                                 "pcm_outside_identical": True}
        self.record("punch_replaces_only_exclusive_inner_range", {
            "project_revision": summary.get("revision"),
            "accepted_clip_intervals_after_punch": punch_structure,
            "exclusive_range": [punch_start, punch_end],
            "all_outside_samples_bit_identical": True,
            "pitches": pitches,
        })
        self.capture("recording-10-punch-outside-preserved-inner-audio-changed")

    def create_incomplete_take(self, start_frame: int, end_frame: int) -> None:
        require(self.client is not None, "SDK 未连接")
        self.click_required("audioRecord.mode.record")
        state = self.state()
        require(state.get("active") is False,
                f"完整 Punch 后仍有活动录音，不能开始断连试验：{state!r}")
        # Keep the post-restart recovery acceptance independent of previously recorded audio.
        self.create_recovery_audio_tracks()
        project = self.read_project()
        req_start, req_end = self._range_from_qn(RECORD_START_QN, RECORD_END_QN, project)
        require((req_start, req_end) == (start_frame, end_frame), "incomplete case 时钟窗口发生漂移")
        self.set_stopped_timeline_bar(
            RECORD_START_QN / 4.0 + 1.0, float(RECORD_START_QN),
            project, label="disconnect-start")
        panel = self.panel_values()
        selected_source_serial = str(panel.get("selectedSourceSerial", ""))
        require(selected_source_serial,
                "Punch 后应有明确选中源，断连 case 不可隐式使用 replacement/default")
        start, end = self.arm_then_start(
            mode="record", start_qn=RECORD_START_QN, end_qn=RECORD_END_QN,
            project=project, pre_label="disconnect")
        require((start, end) == (start_frame, end_frame), "disconnect range oracle changed before start")
        progressed = self.wait_recording_progress(minimum_frames=SAMPLE_RATE,
                                                  label="断连试验已捕获至少一秒有效 PCM", timeout=45)
        before_stop_transport = self.transport()
        require(RECORD_START_QN < float(before_stop_transport.get("playheadQuarterNotes", -1)) <
                RECORD_END_QN,
                f"必须在真实非零录音起点之后、请求 E 之前终止 sender：{before_stop_transport!r}")
        live_graph = self.pw_snapshot("disconnect-before-sender-term")
        require(self.capture_streams(live_graph) and self.sender_nodes(live_graph),
                f"发送器终止前应有活动 capture 与私有 source：{live_graph!r}")
        self.capture("recording-11-before-real-source-termination")
        sender_stop = self.stop_audio_sender()
        self.record("real_source_terminated_before_finite_end", {
            "captured_before_stop": progressed,
            "transport_before_stop": before_stop_transport,
            "requested_end_qn": RECORD_END_QN,
            "sender_wait": sender_stop,
        })
        state, take = self.wait_for(
            "真实 sender 中断保留为 incomplete/gapped review，而非静默成功",
            lambda: self._interrupted_review(start_frame, end_frame), timeout=20)
        captured_frames = int(take.get("captured_frames", 0))
        prefix_end = start_frame + captured_frames
        actual_end = int(take.get("end_frame", -1))
        require(take.get("partial") is True and captured_frames > 0 and
                int(take.get("dropped_frames", 0)) >= 0 and take.get("gaps") and
                take.get("unknown_residual") is True and
                start_frame < prefix_end < actual_end < end_frame,
                f"source 中断只能保留实际 PCM 前缀、有限已知 gap 和 unknown residual；"
                f"actual=[{start_frame},{actual_end}), prefix_end={prefix_end}, requested_end={end_frame}: {take!r}")
        route_ids = set(self.recovery_track_ids)
        require(set(str(track) for track in take.get("tracks", [])) == route_ids,
                f"断连 take 只能覆盖刚创建的 recovery tracks：{take!r}")
        exact_gaps = []
        for gap in take.get("gaps", []):
            gap_start = int(gap.get("start_frame", -1))
            gap_end = int(gap.get("end_frame", -1))
            require(gap_start == prefix_end and gap_end == actual_end and
                    gap.get("reason") in {"missingInput", "interrupted"} and
                    gap.get("exact") is True,
                    f"断连 take 只允许从实际 PCM 前缀结尾到已知实际结束的精确 source-loss gap "
                    f"[{prefix_end},{actual_end})（reason=missingInput/interrupted），不得合成 requested tail：{gap!r}")
            gap_tracks = set(str(track) for track in gap.get("tracks", []))
            require(gap_tracks == route_ids,
                    f"interrupted gap 必须精确关联全部 recovery 路由轨道：{gap!r}")
            exact_gaps.append((gap_start, gap_end, sorted(gap_tracks)))
        require(len(exact_gaps) == 1,
                f"中断只能留下单一精确实际 gap，不能伪造多个尾部区间：{exact_gaps!r}")
        self.incomplete_valid_intervals = self.valid_take_intervals(take, self.recovery_track_ids)
        expected_prefix = {track_id: [(start_frame, prefix_end)]
                           for track_id in self.recovery_track_ids}
        require(self.incomplete_valid_intervals == expected_prefix,
                f"中断 take 每轨只能恢复真实前缀 {expected_prefix!r}，不得有 synthetic tail："
                f"{self.incomplete_valid_intervals!r}")
        review_panel = self.panel_values()
        review_selected_serial = str(review_panel.get("selectedSourceSerial", ""))
        sources_after_disconnect = state.get("sources", [])
        require(review_selected_serial in {"", selected_source_serial} and
                isinstance(sources_after_disconnect, list) and
                all(isinstance(item, dict) and
                    str(item.get("serial", "")) == selected_source_serial
                    for item in sources_after_disconnect),
                f"source 断连不可自动改选/回退到其他输入：selected={review_selected_serial!r}, "
                f"sources={sources_after_disconnect!r}, original={selected_source_serial!r}")
        state_source_serials = {str(item.get("serial", ""))
                                for item in sources_after_disconnect}
        incomplete_id = str(take.get("id", ""))
        require(incomplete_id, f"不完整恢复条目缺失 take ID：{take!r}")
        self.incomplete_session_identity = str(take.get("session_identity", ""))
        self.incomplete_session_epoch = str(take.get("session_epoch", ""))
        require(self.incomplete_session_identity and self.incomplete_session_epoch.isdigit() and
                take.get("reason") in {"sourceDisconnected", "clockDiscontinuity"} and
                take.get("state") == "interrupted" and take.get("recovered") is True,
                f"同一 host 的 source loss/clock discontinuity take 必须保留 session UUID/epoch 并标明 interrupted recovery：{take!r}")
        text = self.take_card_text(incomplete_id)
        require(text == "目标匹配",
                f"待恢复卡片应保持当前冻结工程目标，但仍仅待用户确认：{text!r}")
        self.expected_incomplete_id = incomplete_id
        self.incomplete_take = take
        self.record("sender_disconnect_is_incomplete_with_exact_gap_not_success", {
            "state": state, "take": take, "take_card_text": text,
            "sender_wait": sender_stop, "route_track_ids": self.recovery_track_ids,
            "source_session_identity": self.incomplete_session_identity,
            "source_project_epoch": self.incomplete_session_epoch,
            "original_selected_source_serial": selected_source_serial,
            "source_serial_after_disconnect": review_selected_serial,
            "reported_source_serials_after_disconnect": sorted(state_source_serials),
            "requested_frames": [start_frame, end_frame],
            "actual_take_end": actual_end, "captured_pcm_prefix": [start_frame, prefix_end],
            "unknown_residual": take.get("unknown_residual"),
            "valid_pcm_intervals": self.incomplete_valid_intervals,
            "exact_gaps": exact_gaps,
        })
        self.capture("recording-12-disconnect-partial-gap-review")
        graph = self.pw_snapshot("disconnect-after-sender-term")
        require(not self.sender_nodes(graph), f"确认 sender 真正退出后节点应消失：{graph!r}")
        self.require_no_capture_stream(graph, "sender terminated; recorder must close its input stream")

    def _interrupted_review(self, start_frame: int, end_frame: int) -> tuple[dict[str, Any], dict[str, Any]] | None:
        state = self.state()
        take = next((item for item in state.get("takes", [])
                     if isinstance(item, dict) and
                     str(item.get("start_frame", "")) == str(start_frame) and
                     item.get("partial") is True and item.get("gaps") and
                     item.get("unknown_residual") is True and
                     0 < int(item.get("captured_frames", 0)) and
                     start_frame + int(item.get("captured_frames", 0)) <
                     int(item.get("end_frame", 0)) < end_frame), None)
        if take and not state.get("active") and state.get("phase") in {"review", "error"}:
            return state, take
        return None

    def close_for_restart(self) -> None:
        require(self.sender is None, "先显式 SIGTERM/wait reap sender，再关闭桌面")
        self.close_lifecycle_desktop_gracefully()
        if self.client is not None:
            self.client.close()
            self.client = None
        if self.bridge is not None:
            self.bridge.close()
            self.bridge = None
        for path in (self.debug_socket, self.gateway_socket):
            if path.exists():
                info = path.lstat()
                require(path.is_socket() and info.st_uid == os.getuid(),
                        f"桌面退出后发现非本次 socket，拒绝清理：{path}")
                path.unlink()
        self.proc = None
        self.record("native_gui_close_preserves_unaccepted_take_for_reopen", {
            "debug_socket_removed": not self.debug_socket.exists(),
            "gateway_socket_removed": not self.gateway_socket.exists(),
            "recording_root": str(self.project_root),
        })

    def open_saved_root_after_restart(self, expected_revision: str,
                                      expected_digest: str) -> None:
        require(self.client is not None, "重启后的 demo SDK 未连接")
        self.show_record_panel()
        demo_summary = self.sdk_summary(self.client, branch="main")
        demo_project = self.read_project()
        demo_path = self.current_project_path_via_open_dialog()
        demo_state = self.state()
        require(demo_path != self.project_root.resolve(),
                f"新 desktop 不得 auto-open 原录音 root：path={demo_path}, project={demo_summary!r}")
        require(not demo_state.get("active") and demo_state.get("sources") == [] and
                all(str(item.get("id", "")) != self.expected_incomplete_id
                    for item in demo_state.get("takes", []) if isinstance(item, dict)),
                f"fresh per-session demo root 不得自动枚举/打开/显示其他 root 残留：{demo_state!r}")
        self.require_no_capture_stream(self.pw_snapshot("restart-demo-before-open"),
                                       "fresh desktop starts on demo, before same-root Open")
        self.capture("recording-13-restart-demo-not-autoopened-qhd")
        previous_summary = demo_summary
        stats_before = self.dbg("stats")
        prior_project = stats_before.get("controller", {}).get("project", {})
        old_client_id, old_session_id = self.client.client_id, self.client.session_id
        require(old_client_id and old_session_id, "重启后 GUI Open 缺少旧 session identity")
        self.trigger_project_action("open")
        self.wait_for("重启后的 GUI Open 路径输入框可见", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None), timeout=15)
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(self.project_root))
        typed = self.read("source.path", "text")
        require(typed.get("text") == str(self.project_root),
                f"GUI Open 必须输入相同私有 recording root：{typed!r}")
        self.capture("recording-13-restart-open-same-root-submitted")
        self.click_required("source.submit")
        manifest = json.loads((self.project_root / "project.json").read_text(encoding="utf-8"))
        target_id = str(manifest.get("projectId", ""))
        require(target_id == self.project_id, f"同一 recording root 的 manifest projectId 变化：{manifest!r}")
        ui_project: dict[str, Any] = {}

        def loaded() -> dict[str, Any] | None:
            stats = self.dbg("stats")
            project_stats = stats.get("controller", {}).get("project", {})
            engine = stats.get("engine", {})
            ui_project.clear()
            ui_project.update({"project": project_stats, "engine": engine})
            if (project_stats.get("loading") is False and
                    project_stats.get("revisionId") == expected_revision and
                    engine.get("active_revision") == expected_revision and
                    engine.get("graph_compiling") is False and not engine.get("graph_error")):
                return {"project": project_stats, "engine": engine}
            return None
        opened = self.wait_for("同一 saved recording root 被真实 GUI 打开且 graph adopted",
                               loaded, timeout=45)
        actual_path = self.current_project_path_via_open_dialog()
        require(actual_path == self.project_root.resolve(),
                f"Restart Open 打开了错误 root：{actual_path} != {self.project_root.resolve()}")
        reopened_summary = self.reconnect_gateway_after_project_replacement(
            action="recording-root-reopen", previous_project_id=str(previous_summary.get("id", "")),
            previous_revision=str(previous_summary.get("revision", "")),
            old_client_id=old_client_id, old_session_id=old_session_id,
            expected_project_id=target_id, expected_revision=expected_revision,
            require_project_id_change=False, project_stats=opened["project"])
        reopened_project = self.read_project()
        require(reopened_project.get("id") == self.project_id and
                reopened_summary.get("revision") == expected_revision and
                project_digest(reopened_project) == expected_digest,
                "重开 recording root 不得自动接受/提交待恢复 take，也不得修改已接受内容")
        self.project_id = str(reopened_project.get("id", ""))
        self.record("same_recording_root_reopened_without_auto_commit", {
            "path": str(actual_path), "project_id": self.project_id,
            "revision": reopened_summary.get("revision"),
            "expected_revision": expected_revision,
            "content_digest": project_digest(reopened_project),
            "expected_content_digest": expected_digest,
            "ui_project_state": opened,
            "project_epoch_before_open": prior_project,
        })
        require(self.proc is not None and self.desktop_pid_before_restart is not None and
                self.proc.pid != self.desktop_pid_before_restart,
                f"恢复扫描必须由关闭后重新启动的桌面进程完成："
                f"old={self.desktop_pid_before_restart}, new={self.proc.pid if self.proc else None}")
        require(self.client is not None and self.pre_restart_gateway_session_id and
                self.client.session_id != self.pre_restart_gateway_session_id,
                f"恢复扫描必须使用新 Gateway host session："
                f"old={self.pre_restart_gateway_session_id!r}, "
                f"new={self.client.session_id if self.client else None!r}")
        recovery_state = self.wait_for(
            "录音根打开后只读扫描并显示残留 recovery metadata",
            lambda: self._take_state(self.expected_incomplete_id), timeout=20)
        take = next(item for item in recovery_state["takes"]
                    if str(item.get("id")) == self.expected_incomplete_id)
        require(take.get("partial") is True and take.get("recovered") is True and take.get("gaps") and
                str(take.get("expected_head", "")) == expected_revision and
                set(str(track) for track in take.get("tracks", [])) == set(self.recovery_track_ids) and
                str(take.get("session_identity", "")) == self.incomplete_session_identity and
                str(take.get("session_epoch", "")) == self.incomplete_session_epoch,
                f"新桌面必须将原 session UUID/epoch 的 partial take 投影为 recovered：{take!r}")
        self.incomplete_valid_intervals = self.valid_take_intervals(take, self.recovery_track_ids)
        accept_item = self.reveal_take_action(self.expected_incomplete_id)
        card_text = self.take_card_text(self.expected_incomplete_id)
        require(card_text == "目标匹配",
                f"同一工程 head 上恢复 take 应目标匹配并等待明确确认：{card_text!r}")
        require(accept_item.get("visible") is True and accept_item.get("enabled") is True,
                f"同一 root/head 的 recovered partial take 应可通过显式恢复确认接收：{accept_item!r}")
        status = str(self.read("audioRecord.status", "text").get("text", ""))
        require("待检查" in status or "恢复" in status or "录音" in status,
                f"重开后面板必须明显通知存在待检查录音：{status!r}")
        require(recovery_state.get("active") is False and recovery_state.get("sources") == [] and
                self.panel_values().get("selectedSourceSerial", "") == "" and
                self.panel_values().get("armed") is False and
                self.read("audioRecord.sourceSelector", "currentIndex").get("currentIndex") == 0,
                f"重开后不能 auto-open/fallback 输入或 auto-arm：{recovery_state!r}")
        self.record("reopened_residual_has_route_time_fresh_epoch_and_explicit_recovery", {
            "state_take": take, "take_card_target_status": card_text,
            "accept_button": accept_item, "visible_panel_status": status,
            "reopened_project_id": self.project_id,
            "reopened_expected_head": expected_revision,
            "previous_project_context": self.pre_restart_context,
            "previous_take_session_identity": self.incomplete_session_identity,
            "previous_take_session_epoch": self.incomplete_session_epoch,
            "fresh_gateway_session_id": self.client.session_id if self.client else None,
            "fresh_host_pid": self.proc.pid if self.proc else None,
            "previous_gateway_session_id": self.pre_restart_gateway_session_id,
            "previous_host_pid": self.desktop_pid_before_restart,
            "recovered_projection": take.get("recovered"),
            "valid_capture_intervals": self.incomplete_valid_intervals,
            "project_revision_unchanged_before_explicit_recovery": True,
        })
        self.capture("recording-14-reopened-partial-residual-qhd")
        self.require_no_capture_stream(self.pw_snapshot("restart-before-source"),
                                       "应用重启并打开 residual 项目后、无设备选择")
        self.accept_reopened_partial_take(take, expected_revision, expected_digest)
    def _take_state(self, take_id: str) -> dict[str, Any] | None:
        state = self.state()
        return state if any(isinstance(item, dict) and str(item.get("id", "")) == take_id
                            for item in state.get("takes", [])) else None

    def accept_reopened_partial_take(self, take: dict[str, Any], expected_revision: str,
                                     expected_digest: str) -> None:
        require(self.client is not None, "reopened recovery accept 前 SDK 未连接")
        require(take.get("partial") is True and take.get("recovered") is True and
                int(take.get("captured_frames", 0)) > 0 and take.get("gaps"),
                f"只显式接受有真实 PCM 的 partial+recovered take：{take!r}")
        require(str(take.get("project_id", "")) == self.project_id and
                str(take.get("branch", "")) == "main" and
                str(take.get("expected_head", "")) == expected_revision and
                str(self.sdk_summary(self.client, branch="main").get("revision", "")) == expected_revision,
                f"恢复必须固定为同一 root/branch/原始 head；不同 root/stale head 应拒绝：{take!r}")
        require(str(take.get("session_identity", "")) == self.incomplete_session_identity and
                str(take.get("session_epoch", "")) == self.incomplete_session_epoch,
                f"recovery row 必须保留原始 session UUID/epoch provenance：{take!r}")
        valid_intervals = self.valid_take_intervals(take, self.recovery_track_ids)
        require(valid_intervals == self.incomplete_valid_intervals,
                f"开机扫描不得重算/扩大实际可恢复 PCM 子集：{valid_intervals!r} != "
                f"{self.incomplete_valid_intervals!r}")
        before_project = self.read_project()
        before_content = project_content_digest(before_project)
        require(project_digest(before_project) == expected_digest,
                "recovery acknowledgement 前不得自动写入 take 或更改工程快照")
        ack = self.confirm_recovery_accept(take, label="reopened-partial")
        committed_before = str(ack["head_before"])

        def committed_recovery() -> tuple[dict[str, Any], dict[str, Any]] | None:
            summary = self.sdk_summary(self.client, branch="main")
            project = self.read_project()
            if summary.get("revision") == committed_before:
                return None
            if all(any(str(clip.get("track_id")) == track_id and clip.get("asset_id")
                       for clip in project.get("clips", []))
                   for track_id in self.recovery_track_ids):
                return summary, project
            return None

        committed_summary, committed_project = self.wait_for(
            "显式 recovered+partial checkbox/Ok 后 Session 只提交有效轨道数据",
            committed_recovery, timeout=30)
        written = self.assert_accepted_track_intervals(
            committed_project, intervals_by_track=valid_intervals,
            label="reopened_partial_recovery_accept")
        pitches: dict[str, Any] = {}
        for index, track_id in enumerate(self.recovery_track_ids):
            longest = max(valid_intervals[track_id], key=lambda span: span[1] - span[0])
            require(longest[1] - longest[0] >= SAMPLE_RATE // 2 + SAMPLE_RATE // 4,
                    f"恢复的有效子片段不足以证实实际 pitch：track={track_id}, interval={longest!r}")
            result, samples, media = self._track_audio(
                track_id, longest[0], longest[1], f"reopened-recovery-track-{index}.wav")
            pitch = self.assert_pitch(samples, expected_hz=PUNCH_TONES[index],
                                      competitor_hz=PUNCH_TONES[1 - index],
                                      offset=0, label=f"reopened-recovery-track-{index}")
            pitches[track_id] = {"listen": result, "media": media,
                                 "valid_interval": longest, "pitch": pitch}
        self.record("reopened_recovered_partial_accepts_only_audible_valid_subset", {
            "recovered_take": take,
            "current_root_project_id": self.project_id,
            "current_root_expected_head": expected_revision,
            "current_gateway_session_id": self.client.session_id,
            "previous_gateway_session_id": self.pre_restart_gateway_session_id,
            "old_session_identity": self.incomplete_session_identity,
            "old_session_epoch": self.incomplete_session_epoch,
            "recovered_projection_proves_new_host_session": take.get("recovered") is True,
            "explicit_checkbox_and_ok": ack,
            "revision_after_accept": committed_summary.get("revision"),
            "accepted_valid_intervals": written,
            "per_track_pcm_pitch": pitches,
            "project_digest_before_accept": project_digest(before_project),
        })
        self.capture("recording-15-recovered-partial-accepted-valid-subset")

        accepted_revision = str(committed_summary.get("revision", ""))
        self.click_required("edit.undo")
        undone_summary = self.wait_for("recovered partial accept 可由一次 GUI Undo 撤回", lambda: (
            current if (current := self.sdk_summary(self.client, branch="main")).get("revision") !=
            accepted_revision and not any(str(clip.get("track_id")) in self.recovery_track_ids
                                          and clip.get("asset_id")
                                          for clip in self.read_project().get("clips", [])) else None),
            timeout=25)
        restored = self.read_project()
        require(project_content_digest(restored) == before_content,
                "Undo 后必须还原接受前快照：只提交的恢复 PCM 事务可撤销")
        primary_expected = {
            track_id: [(frame_start, frame_end)
                       for frame_start, frame_end in self._primary_ranges_before_recovery[track_id]]
            for track_id in self.recording_track_ids
        }
        self.assert_accepted_track_intervals(restored,
                                             intervals_by_track=primary_expected,
                                             label="recovered_partial_accept_undo_preserves_original")
        self.record("recovered_partial_accept_one_undo_restores_same_root_head_content", {
            "accepted_revision": accepted_revision, "undo_revision": undone_summary.get("revision"),
            "content_sha256_before": before_content,
            "content_sha256_after_undo": project_content_digest(restored),
            "recovery_assets_removed": True,
            "primary_audio_outside_recovery_unchanged": True,
        })
        self.capture("recording-16-recovered-partial-undo-restores-original")

        self.click_required("audioRecord.recovery.refresh")
        refreshed = self.wait_for("Undo 后再次显式检查恢复项", lambda: (
            state if (state := self.state()) is not None else None), timeout=10)
        stale_state = next((item for item in refreshed.get("takes", [])
                            if isinstance(item, dict) and
                            str(item.get("id")) == self.expected_incomplete_id), None)
        stale_card: dict[str, Any] | None = None
        if stale_state is not None:
            stale_status = self.take_card_text(self.expected_incomplete_id)
            stale_accept = self.reveal_take_action(self.expected_incomplete_id)
            require(stale_status == "目标版本已变化" and stale_accept.get("enabled") is False,
                    f"原 expected_head 过期的残留 UI 必须拒绝再次提交："
                    f"status={stale_status!r}, accept={stale_accept!r}")
            stale_card = {"state": stale_state, "status": stale_status,
                          "accept_button": stale_accept}
        self.record("stale_recovery_row_never_commits_against_new_undo_head", {
            "row_reappeared_after_explicit_refresh": stale_state is not None,
            "stale_card": stale_card,
            "current_revision": self.sdk_summary(self.client, branch="main").get("revision"),
            "row_base_expected_head": take.get("expected_head"),
        })
        self.capture("recording-17-recovery-stale-row-disabled-after-undo")


    def manual_reselect_after_restart(self) -> None:
        self.start_audio_sender(*INPUT_TONES)
        self.require_no_capture_stream(self.pw_snapshot("restart-source-before-refresh"),
                                       "新 graph source 已创建但 UI 未刷新/选择")
        self.reveal_source_refresh()
        self.click_required("audioRecord.sourceRefresh")
        self.wait_for("重启后由人手动刷新 source list", lambda: (
            state if (state := self.state()).get("sources") else None), timeout=15)
        selected = self.select_audio_source_manually()
        require(selected.get("name") in {SENDER_NODE, SENDER_DESCRIPTION} and
                int(selected.get("channels", 0)) == 2,
                f"重启后须从 UI 明确选回本次 private sender：{selected!r}")
        self.route_tracks(self.recovery_track_ids)
        arm = self.dbg("bounds", objectName="audioRecord.action.arm")
        require(arm.get("visible") is True and arm.get("enabled") is True,
                f"重启后显式重选 source+channel 后应允许用户自行布防：{arm!r}")
        self.require_no_capture_stream(self.pw_snapshot("restart-manual-source-reselected"),
                                       "重启后手动重新枚举/选源/布路仍未明确布防开始")
        require(self.state().get("active") is False and self.panel_values().get("armed") is False,
                "重启的手动重选只恢复显式选择，不能 auto-arm/open/commit")
        self.record("restart_requires_explicit_source_refresh_reselect_and_routes", {
            "source": {"serial": selected.get("serial"), "name": selected.get("name"),
                       "channels": selected.get("channels")},
            "track_ids_and_physical_indices": list(zip(self.recovery_track_ids, (0, 1))),
            "arm_button": arm,
            "input_stream_open": False,
            "recording_active": False,
        })
        self.capture("recording-15-manually-reselected-after-restart-no-input-open")

    def _check_runtime_logs(self) -> None:
        self.log_file.flush()
        log = self.log_path.read_text(encoding="utf-8", errors="replace") if self.log_path.exists() else ""
        bad_patterns = (
            r"QML (?:Warning|Error)", r"ASSERT(?:ION)? FAILED", r"\bFATAL\b",
            r"\b(?:xrun|underrun|overrun)\b", r"PipeWire[^\n]*(?:failed|error)",
            r"audio[^\n]*(?:failed|error|fallback|dropped frames)",
        )
        bad = [line for line in log.splitlines()
               if any(re.search(pattern, line, re.IGNORECASE) for pattern in bad_patterns)]
        require(not bad, f"桌面日志包含 QML/音频运行错误：{bad!r}")
        sender_logs: dict[str, Any] = {}
        for sender_path in sorted(self.out.glob("audio-sender-*.log")):
            sender_output = sender_path.read_text(encoding="utf-8", errors="replace")
            require("private audio source '" + SENDER_NODE + "' ready" in sender_output and
                    "stopped after" in sender_output,
                    f"每次私有 Audio/Source 都须 ready 并经 SIGTERM/reap 正常结束："
                    f"{sender_path.name}: {sender_output!r}")
            require("audio source callback failed" not in sender_output and
                    "could not start private PipeWire" not in sender_output and
                    "refusing audio source outside" not in sender_output,
                    f"私有 Audio/Source sender 日志有故障：{sender_path.name}: {sender_output!r}")
            sender_logs[sender_path.name] = {
                "bytes": len(sender_output.encode("utf-8")),
                "normal_shutdown": True,
            }
        require(sender_logs, "完整工作流必须检查实际启动过的全部 private audio sender 日志")
        self.record("private_audio_sender_logs_all_started_sources_clean_and_reaped", sender_logs)
        self.record("no_unexpected_qml_pipewire_audio_errors_in_logs", {
            "desktop_log_bytes": len(log.encode("utf-8")),
            "bad_log_lines": bad,
            "sender_log_files": sender_logs,
            "expected_incomplete_take_gap_verified": bool(self.expected_incomplete_id),
        })

    def run_recording(self) -> None:
        self.start_desktop()
        startup_summary, _startup_project, _ = self.snapshot("recording-startup-demo")
        self.prepare_tracks_and_saved_root()
        start_frame, end_frame = self.record_review_accept_and_undo_redo()
        self.verify_punch(start_frame, end_frame)
        self.create_incomplete_take(start_frame, end_frame)
        # Project bytes remain committed only through explicit accepts; the disconnected take is staged.
        summary, project, meta = self.snapshot("recording-before-native-close")
        self.pre_take_revision = str(summary.get("revision", ""))
        self.pre_take_digest = project_digest(project)
        require(self.pre_take_revision and meta.get("revision") == self.pre_take_revision,
                f"录音根关闭前没有稳定 revision：{summary!r}")
        require(self.expected_incomplete_id,
                "在重启/关闭前必须持有一个显式未接受 incomplete take")
        root_identity = self.project_id
        require(self.proc is not None and self.client is not None,
                "关闭前缺少 desktop 或 Gateway session")
        self.desktop_pid_before_restart = int(self.proc.pid)
        self.pre_restart_gateway_session_id = str(self.client.session_id)
        require(self.pre_restart_gateway_session_id,
                "关闭前缺少旧 Gateway host session identity")
        self.pre_restart_context = {
            "project_id": self.project_id,
            "branch": "main",
            "revision": self.pre_take_revision,
            "take_session_identity": self.incomplete_session_identity,
            "take_session_epoch": self.incomplete_session_epoch,
            "gateway_session_id": self.pre_restart_gateway_session_id,
        }
        source_before_restart = self.panel_values().get("selectedSourceSerial", "")
        self.reveal_source_refresh()
        self.click_required("audioRecord.sourceRefresh")
        self.wait_for("关闭前显式刷新断开的 source 为 empty", lambda: (
            state if (state := self.state()).get("sources") == [] else None), timeout=10)
        require(self.panel_values().get("selectedSourceSerial", "") == "",
                "断开的来源在重启前必须解除选择，不允许旧 serial 自动 reconnect")
        self.record("unaccepted_gap_take_and_committed_revision_before_close", {
            "project_id": root_identity, "revision": self.pre_take_revision,
            "content_digest": self.pre_take_digest,
            "partial_take_id": self.expected_incomplete_id,
            "prior_source_serial": source_before_restart,
        })
        self.stop_audio_sender()
        self.close_for_restart()
        self.start_desktop()
        self.open_saved_root_after_restart(self.pre_take_revision, self.pre_take_digest)
        self.manual_reselect_after_restart()
        self.stop_audio_sender()
        self._check_runtime_logs()
        self.evidence["status"] = "passed"
        self.record("p3_recording_workflow_passed", {
            "startup_demo": startup_summary,
            "recording_root": str(self.project_root),
            "recording_project_id": self.project_id,
            "two_primary_track_ids": self.recording_track_ids,
            "two_recovery_track_ids": self.recovery_track_ids,
            "finite_nonzero_start_range": [start_frame, end_frame],
            "global_transport_stop_partial_accepted_then_undone": True,
            "recovered_partial_valid_subset_accepted_then_undone": True,
            "incomplete_take_id": self.expected_incomplete_id,
            "sender_exit_verified": True,
            "qhd": QHD,
        })


def ensure_private_graph(audio_sender: Path) -> dict[str, str]:
    require(os.environ.get("DIVISI_PRIVATE_PIPEWIRE") == "1" and
            os.environ.get("DIVISI_PRIVATE_BUS") == "1" and
            os.environ.get("PIPEWIRE_REMOTE") == "pipewire-0",
            "必须从 tests/pipewire/run-private.sh 启动工作流；拒绝访问系统 PipeWire/设备")
    require(os.environ.get("DIVISI_PRIVATE_AUDIO_SENDER") == str(audio_sender.resolve(strict=True)),
            "DIVISI_PRIVATE_AUDIO_SENDER 必须指向 InputFixture 构建的 divisi-test-audio-sender")
    root_value = os.environ.get("DIVISI_PRIVATE_ROOT", "")
    runtime_value = os.environ.get("PIPEWIRE_RUNTIME_DIR", "")
    xdg_runtime_value = os.environ.get("XDG_RUNTIME_DIR", "")
    require(root_value and runtime_value and xdg_runtime_value,
            "run-private.sh 缺少 private root/runtime 环境变量")
    root = Path(root_value).resolve(strict=True)
    runtime = (root / "runtime").resolve(strict=True)
    require(Path(runtime_value).resolve(strict=True) == runtime and
            Path(xdg_runtime_value).resolve(strict=True) == runtime and
            (runtime / "pipewire-0").is_socket(),
            "PipeWire runtime 不属于本次新建的 private root，拒绝继续")
    require(not any(os.environ.get(key) for key in
                    ("PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR", "PIPEWIRE_CONFIG_PREFIX",
                     "PIPEWIRE_CONFIG_NAME")),
            "发现可重定向 PipeWire 核心/配置环境，拒绝继续")
    config = (root / "pipewire.conf").read_text(encoding="utf-8")
    wp_config = (root / "wireplumber.conf").read_text(encoding="utf-8")
    for expected in ("minimal.use-udev = false", "minimal.use-pulse = false",
                     "factory.name = support.null-audio-sink",
                     "node.name = divisi-test-sink"):
        require(expected in config, f"私有 PipeWire 无设备/null sink 配置缺失：{expected!r}")
    require("wants = []" in wp_config,
            "私有 WirePlumber 必须禁用硬件 monitor，拒绝打开物理源")
    return {"private_root": str(root), "runtime": str(runtime),
            "remote": "pipewire-0", "sender": str(audio_sender.resolve(strict=True)),
            "no_udev": "minimal.use-udev = false" in config,
            "no_pulse": "minimal.use-pulse = false" in config,
            "no_device_monitor": "wants = []" in wp_config}


def main() -> int:
    parser = argparse.ArgumentParser(
        description="QHD 黑盒录音验收：仅私有 Xvfb/PipeWire 图；不接触真实设备。")
    parser.add_argument("--private-audio-opt-in", action="store_true",
                        help="明确允许本测试在 fresh private PipeWire 图中启动合成音源")
    parser.add_argument("--audio-sender", type=Path,
                        default=os.environ.get("DIVISI_PRIVATE_AUDIO_SENDER"),
                        help="InputFixture 构建的 divisi-test-audio-sender；同时须与环境变量一致")
    args = parser.parse_args()
    if not args.private_audio_opt_in:
        parser.error("必须明确传入 --private-audio-opt-in；不会默认打开任何音频输入")
    if not args.audio_sender:
        parser.error("缺少 DIVISI_PRIVATE_AUDIO_SENDER=$<TARGET_FILE:divisi-test-audio-sender>")
    audio_sender = Path(args.audio_sender).expanduser()
    if not audio_sender.is_file() or not os.access(audio_sender, os.X_OK):
        parser.error(f"private audio sender 不存在或不可执行：{audio_sender}")
    try:
        graph = ensure_private_graph(audio_sender)
    except Exception as error:
        parser.error(str(error))
    harness: RecordingHarness | None = None
    outcome = 0
    try:
        harness = RecordingHarness(audio_sender)
        harness.evidence["private_graph_preflight"] = graph
        harness.record("fresh_private_graph_and_positive_opt_in", graph)
        harness.run_recording()
    except Exception as error:
        if harness is not None:
            harness.evidence["status"] = "failed"
            harness.record("workflow_failure", {"error": str(error),
                                                  "traceback": traceback.format_exc()})
            harness.gap("P3 audio recording black-box workflow", error)
            try:
                harness.capture("recording-failure-qhd")
            except Exception as screenshot_error:
                harness.gap("failure screenshot", screenshot_error)
        else:
            print(f"p3_recording: {error}", file=sys.stderr)
        outcome = 1
    finally:
        if harness is not None:
            try:
                if harness.sender is not None:
                    harness.stop_audio_sender()
            except Exception as error:
                harness.evidence.setdefault("cleanup_errors", []).append(str(error))
                harness.evidence["status"] = "failed_cleanup"
                outcome = 1
            harness.close()
            if harness.evidence.get("cleanup_errors"):
                outcome = 1
            if outcome and harness.evidence.get("status") == "passed":
                harness.evidence["status"] = "failed_cleanup"
            print(f"Workflow status: {harness.evidence.get('status')}")
            print(f"Evidence: {harness.evidence_path}")
            print(f"Desktop log: {harness.log_path}")
    return outcome


if __name__ == "__main__":
    raise SystemExit(main())
