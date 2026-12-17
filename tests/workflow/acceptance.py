#!/usr/bin/env python3
"""Repeatable integrated desktop + Python SDK acceptance.

Requires a built desktop binary (default: ``DIVISI_BUILD_DIR/divisi``, with the
desktop-dev preset as the default build directory) and Xvfb/PipeWire dependencies.
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import re
import stat
import tempfile
import time
import traceback
import math
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable

if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from paths import BINARY, OUTPUT_DIR, ROOT  # noqa: E402

if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))

from divisi.sdk import DivisiClient, DivisiError  # noqa: E402
from workflowctl import DebugBridgeClient  # noqa: E402

PIPEWIRE_RUNNER = ROOT / "tests/pipewire/run-private.sh"


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def qn(value: Any) -> float:
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, dict):
        denominator = float(value.get("denominator", 1))
        if denominator:
            return float(value.get("numerator", 0)) / denominator
    return 0.0


def qn_json(value: float) -> dict[str, int]:
    # All test positions are whole quarter notes.
    return {"numerator": int(value), "denominator": 1}


def clean(value: Any) -> Any:
    if isinstance(value, dict):
        return {
            str(key): clean(item) for key, item in value.items()
            if key not in {"image", "base64", "data_base64", "audio_base64", "image_base64"}
        }
    if isinstance(value, list):
        return [clean(item) for item in value]
    if isinstance(value, Path):
        return str(value)
    return value


class Harness:
    def __init__(self) -> None:
        stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        self.run_id = stamp + "-" + str(os.getpid())
        self.xvfb_screen = os.environ.get("DIVISI_WORKFLOW_XVFB_SCREEN", "2560x1440x24")
        require(re.fullmatch(r"[0-9]+x[0-9]+x(?:16|24|32)", self.xvfb_screen) is not None,
                f"invalid DIVISI_WORKFLOW_XVFB_SCREEN: {self.xvfb_screen!r}")
        self.out = OUTPUT_DIR / self.run_id
        self.out.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.private = self.out / "private"
        self.socket_runtime = tempfile.TemporaryDirectory(prefix="dv-", dir="/tmp")
        self.socket_runtime_dir = Path(self.socket_runtime.name)
        self.gateway_dir = self.socket_runtime_dir / "gateway"
        self.debug_socket = self.socket_runtime_dir / "debug.sock"
        self.gateway_socket = self.gateway_dir / "gateway.sock"
        self.log_path = self.out / "desktop.log"
        self.evidence_path = self.out / "evidence.json"
        self.evidence: dict[str, Any] = {
            "harness": "tests/workflow/acceptance.py",
            "run_id": self.run_id,
            "started_utc": datetime.now(timezone.utc).isoformat(),
            "binary": str(BINARY),
            "isolation": {
                "home_and_xdg": str(self.private),
                "pipewire": "tests/pipewire/run-private.sh; private runtime and silent null sink retained until desktop exits",
                "display": f"private xvfb-run -a -s '-screen 0 {self.xvfb_screen}'; inherited DISPLAY/XAUTHORITY removed",
                "qt": "QT_QPA_PLATFORM=xcb, QSG_RHI_BACKEND=opengl, LIBGL_ALWAYS_SOFTWARE=1; QT_QUICK_BACKEND unset",
                "gateway_socket": str(self.gateway_socket),
            },
            "steps": [],
            "evidence_gaps": [],
            "status": "running",
        }
        self.proc: subprocess.Popen[bytes] | None = None
        self.bridge: DebugBridgeClient | None = None
        self.client: DivisiClient | None = None
        self.private_app_window: dict[str, Any] | None = None
        self.private_project: dict[str, Any] = {}
        self.base_revision = ""
        self.candidate_branch = ""
        self.candidate_branch_b = ""
        self.candidate_revision = ""
        self.candidate_modulation_id = ""
        self.filter_id = "demo.chord_bus.filter"
        self.bus_id = "demo.chord_bus"
        self.loop_enabled = False
        self.sdk_disconnected = False
        self.a02_branch = ""
        self.log_file = self.log_path.open("wb")

    def flush(self) -> None:
        self.evidence["updated_utc"] = datetime.now(timezone.utc).isoformat()
        temp = self.evidence_path.with_suffix(".json.tmp")
        temp.write_text(json.dumps(clean(self.evidence), ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        temp.replace(self.evidence_path)

    def record(self, name: str, result: Any) -> None:
        self.evidence["steps"].append({"step": name, "result": clean(result)})
        self.flush()

    def gap(self, name: str, error: BaseException | str) -> None:
        item = {"item": name, "status": "NOT_PASSED", "reason": str(error)}
        self.evidence["evidence_gaps"].append(item)
        self.record("evidence_gap:" + name, item)

    def sdk_project(self, client: DivisiClient, *, branch: str, revision: str | None = None) -> dict[str, Any]:
        result = client.inspect(branch=branch, revision=revision, object="project")
        data = result.get("data")
        require(isinstance(data, dict), f"inspect project returned no project object: {result!r}")
        return data

    def sdk_summary(self, client: DivisiClient, *, branch: str = "main") -> dict[str, Any]:
        result = client.inspect(branch=branch, object="summary")
        data = result.get("data")
        require(isinstance(data, dict), f"inspect summary returned no summary: {result!r}")
        return data

    @staticmethod
    def cutoff(project: dict[str, Any], device_id: str = "demo.chord_bus.filter") -> float:
        device = next((item for item in project.get("devices", []) if item.get("id") == device_id), None)
        require(device is not None, f"project has no device {device_id}")
        parameters = device.get("parameters", {})
        require("cutoff" in parameters, f"device {device_id} has no cutoff parameter")
        return float(parameters["cutoff"])

    def start_desktop(self) -> None:
        require(BINARY.is_file() and os.access(BINARY, os.X_OK), f"integrated binary is not ready: {BINARY}")
        self.private.mkdir(mode=0o700)
        home = self.private / "home"
        xdg = self.private / "xdg"
        dirs = [home, xdg, xdg / "config", xdg / "data", xdg / "cache", xdg / "state", self.gateway_dir]
        for directory in dirs:
            directory.mkdir(mode=0o700, parents=True, exist_ok=True)
            directory.chmod(0o700)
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
        env.pop("DISPLAY", None)
        env.pop("XAUTHORITY", None)
        command = [
            str(PIPEWIRE_RUNNER), "env",
            f"HOME={home}",
            f"XDG_CONFIG_HOME={xdg / 'config'}",
            f"XDG_DATA_HOME={xdg / 'data'}",
            f"XDG_CACHE_HOME={xdg / 'cache'}",
            f"XDG_STATE_HOME={xdg / 'state'}",
            "xvfb-run", "-a", "-s", f"-screen 0 {self.xvfb_screen}",
            str(BINARY), "--demo", "--socket", str(self.gateway_dir),
            "--debug-socket", str(self.debug_socket),
        ]
        self.evidence["launch"] = {"command": command, "home": str(home), "xdg_root": str(xdg)}
        self.proc = subprocess.Popen(command, cwd=ROOT, env=env, stdout=self.log_file,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.flush()
        self.bridge = self.connect_bridge(timeout=45)
        self.client = DivisiClient(str(self.gateway_socket), client_identity="workflow-acceptance",
                                   capabilities={"audio": True, "image": True}, timeout=90)
        gateway_started = time.monotonic()
        gateway_deadline = gateway_started + 45
        gateway_attempts = 0
        last_gateway_error: BaseException | None = None
        while time.monotonic() < gateway_deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(
                    f"desktop exited before Gateway was ready ({self.proc.returncode}); see {self.log_path}")
            gateway_attempts += 1
            try:
                self.client.connect()
                break
            except (OSError, DivisiError) as error:
                last_gateway_error = error
                time.sleep(0.1)
        else:
            raise TimeoutError(f"Gateway did not become ready: {last_gateway_error}")
        self.record("sdk_media_permissions", {
            "requested": self.client.capabilities,
            "negotiated": self.client.negotiated_capabilities,
            "media_chunk_advertised": self.client.supports("media.chunk"),
            "merge_method_advertised": self.client.supports("merge"),
            "scope": self.client.scope,
        })
        require(self.client.negotiated_capabilities.get("local_file_refs") is True,
                "A07 media capture requires provider-backed local_file_refs from the active observation provider")
        self.record("gateway_connected_after_startup", {
            "socket": str(self.gateway_socket), "attempts": gateway_attempts,
            "wait_ms": round((time.monotonic() - gateway_started) * 1000),
            "session_id": self.client.session_id,
        })
        deadline = time.monotonic() + 45
        last_error = ""
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"desktop exited with {self.proc.returncode}; see {self.log_path}")
            try:
                summary = self.sdk_summary(self.client)
                if summary.get("id"):
                    break
            except Exception as error:  # startup initialization is asynchronous
                last_error = str(error)
                time.sleep(0.2)
        else:
            raise TimeoutError(f"demo project did not become inspectable: {last_error}")
        def visible_demo_ready() -> bool:
            project_state = self.stats().get("project", {})
            if (project_state.get("loading") is not False or
                    project_state.get("projectName") != summary.get("name")):
                return False
            play = self.dbg("bounds", objectName="transport.play")
            loop = self.dbg("bounds", objectName="transport.loop")
            bus = self.dbg("bounds", objectName="track:demo.chord_bus")
            return all(item.get("visible") is True and item.get("enabled") is True
                       for item in (play, loop, bus))

        self.wait_for("demo visible and transport controls enabled in QML", visible_demo_ready, timeout=45)
        self.record("launch_demo_private_services", {
            "pid": self.proc.pid,
            "gateway_socket": str(self.gateway_socket),
            "debug_socket": str(self.debug_socket),
            "project_summary": summary,
        })

    def connect_bridge(self, timeout: float = 20) -> DebugBridgeClient:
        deadline = time.monotonic() + timeout
        last_error: BaseException | None = None
        while time.monotonic() < deadline:
            try:
                return DebugBridgeClient(str(self.debug_socket), timeout=10)
            except (OSError, TimeoutError) as error:
                last_error = error
                if self.proc is not None and self.proc.poll() is not None:
                    raise RuntimeError(f"desktop exited before DebugBridge opened; see {self.log_path}")
                time.sleep(0.1)
        raise TimeoutError(f"DebugBridge did not open: {last_error}")

    def dbg(self, operation: str, **params: Any) -> dict[str, Any]:
        require(self.bridge is not None, "DebugBridge is not connected")
        return self.bridge.request(operation, **params)

    def stats(self) -> dict[str, Any]:
        return self.dbg("stats").get("controller", {})

    def transport(self) -> dict[str, Any]:
        value = self.stats().get("transport", {})
        require(isinstance(value, dict), f"DebugBridge stats omitted transport: {value!r}")
        return value

    def capture(self, name: str) -> dict[str, Any]:
        response = self.dbg("screenshot", timeoutMs=5000)
        image = response.pop("image", "")
        require(response.get("encoding") == "png-base64" and image, f"screenshot missing PNG data: {response!r}")
        path = self.out / f"{name}.png"
        path.write_bytes(base64.b64decode(image, validate=True))
        record = {**response, "file": str(path), "bytes": path.stat().st_size}
        self.record("screenshot:" + name, record)
        return record

    def real_drag(self, start: dict[str, Any], end: dict[str, Any], *, steps: int) -> dict[str, Any]:
        return self.dbg("drag", **{"from": start, "to": end, "steps": steps})

    def wait_for(self, label: str, predicate: Callable[[], Any], timeout: float = 15) -> Any:
        deadline = time.monotonic() + timeout
        last: Any = None
        while time.monotonic() < deadline:
            if self.proc is not None and self.proc.poll() is not None:
                raise RuntimeError(f"desktop exited while waiting for {label}; see {self.log_path}")
            try:
                last = predicate()
                if last:
                    return last
            except (DivisiError, OSError, RuntimeError):
                pass
            time.sleep(0.12)
        raise TimeoutError(f"timed out waiting for {label}; last={last!r}")

    def wait_cutoff(self, client: DivisiClient, value: float, *, branch: str = "main", timeout: float = 15) -> dict[str, Any]:
        result: dict[str, Any] = {}

        def poll() -> bool:
            nonlocal result
            result = self.sdk_project(client, branch=branch)
            return self.cutoff(result) == value

        self.wait_for(f"{branch} cutoff {value:g} Hz", poll, timeout)
        return result

    def start_transport(self) -> dict[str, Any]:
        initial = self.transport()
        loop_before = bool(initial.get("loopEnabled"))
        if not loop_before:
            self.dbg("click", objectName="transport.loop")
            self.wait_for("Loop button on", lambda: bool(self.transport().get("loopEnabled")))
        loop_ui = self.dbg("read", objectName="transport.loop", properties=["checked", "hint"])
        playing_before = bool(self.transport().get("playing"))
        if playing_before:
            self.dbg("click", objectName="transport.play")
            self.wait_for("transport pause", lambda: not self.transport().get("playing"))
        self.dbg("click", objectName="transport.play")
        playing = self.wait_for("real GUI play", lambda: self.transport().get("playing"))
        self.loop_enabled = bool(self.transport().get("loopEnabled"))
        require(self.loop_enabled, "demo/GUI Loop state is not enabled")
        require(bool(playing), "real Play button press did not start transport")
        first = self.transport()
        time.sleep(0.35)
        second = self.transport()
        require(bool(second.get("playing")) and bool(second.get("loopEnabled")),
                "play/loop stopped before the live transport check")
        require(float(first.get("playheadQuarterNotes", 0)) != float(second.get("playheadQuarterNotes", 0)),
                "playhead did not advance after the real Play click")
        loop_start = float(second.get("loopStartQuarterNotes", 0.0))
        loop_end = float(second.get("loopEndQuarterNotes", 0.0))
        playhead_after_play = float(first.get("playheadQuarterNotes", 0.0))
        playhead_after_settle = float(second.get("playheadQuarterNotes", 0.0))
        loop_position_ok = loop_end > loop_start and loop_start <= playhead_after_settle < loop_end
        loop_position_evidence = {
            "expected_loop_quarter_notes": [loop_start, loop_end],
            "playhead_after_play_click": playhead_after_play,
            "playhead_after_350ms": playhead_after_settle,
            "inside_enabled_loop": loop_position_ok,
        }
        if not loop_position_ok:
            self.gap("live transport starts outside its enabled loop", json.dumps(
                loop_position_evidence, ensure_ascii=False))
        self.record("real_play_and_loop", {
            "initial_transport": initial,
            "loop_control_ui": loop_ui.get("values"),
            "loop_was_enabled_on_demo_launch": loop_before,
            "loop_button_clicked_to_enable": not loop_before,
            "after_gui_input": second,
            "playhead_advanced": True,
            "loop_start_position_evidence": loop_position_evidence,
        })
        self.capture("01-demo-playing-looping")
        return second

    def observe_job(self, client: DivisiClient, submission: dict[str, Any], label: str,
                    branch: str, timeout: float = 120) -> dict[str, Any]:
        observation_id = submission.get("observation_id") or submission.get("job_id")
        require(isinstance(observation_id, str) and observation_id, f"{label} returned no observation ID: {submission!r}")
        deadline = time.monotonic() + timeout
        status: dict[str, Any] = {}
        while time.monotonic() < deadline:
            status = client.observation_status(observation_id)
            state = status.get("state")
            if state == "completed":
                result = client.observation_get(observation_id)
                self.record("observation:" + label, {"branch": branch, "submission": submission,
                                                      "status": status, "result": result})
                return result.get("result", {})
            if state in {"failed", "cancelled"}:
                raise RuntimeError(f"{label} observation {state}: {status!r}")
            time.sleep(0.25)
        raise TimeoutError(f"{label} observation timeout: {status!r}")

    def copy_media(self, result: dict[str, Any], name: str) -> dict[str, Any]:
        media = result.get("media", {})
        require(isinstance(media, dict), f"observation media metadata is missing: {media!r}")
        destination = self.out / name
        mime_type = media.get("mime_type")
        if self.client is None:
            raise AssertionError("A07 media retrieval requires the connected authorized SDK client")
        require(self.client.negotiated_capabilities.get("local_file_refs") is True,
                "A07 observation file capture requires negotiated local_file_refs")
        source_path = media.get("path")
        require(isinstance(source_path, str) and source_path,
                f"A07 observation has no authorized local media path: {media!r}")
        source = Path(source_path)
        allowed_root = (self.private / "xdg" / "data").resolve()
        require(source.is_absolute() and source.resolve().is_relative_to(allowed_root),
                f"A07 observation path is outside private XDG data: {source}")
        require(source.is_file(), f"authorized observation artifact missing from private XDG data: {source}")
        reported_bytes = media.get("bytes")
        require(isinstance(reported_bytes, int) and not isinstance(reported_bytes, bool) and
                0 < reported_bytes <= 2 * 1024 * 1024,
                f"A07 observation artifact has invalid or unbounded byte metadata: {media!r}")
        source_bytes = source.read_bytes()
        source_sha256 = hashlib.sha256(source_bytes).hexdigest()
        if media.get("sha256"):
            require(source_sha256 == str(media["sha256"]).lower(),
                    f"A07 artifact does not match its descriptor SHA-256: {media!r}")
        require(len(source_bytes) == reported_bytes,
                f"A07 media byte metadata does not match the source: {reported_bytes} != {len(source_bytes)}")
        destination.write_bytes(source_bytes)
        copied_bytes = destination.read_bytes()
        copied_sha256 = hashlib.sha256(copied_bytes).hexdigest()
        require(len(source_bytes) > 0 and len(copied_bytes) == len(source_bytes),
                f"observation artifact copy has an unexpected byte count: "
                f"{len(source_bytes)} -> {len(copied_bytes)}")
        require(copied_sha256 == source_sha256,
                f"observation artifact copy failed SHA-256 verification: "
                f"{source_sha256} != {copied_sha256}")
        if mime_type == "audio/wav":
            require(source_bytes.startswith(b"RIFF") and source_bytes[8:12] == b"WAVE",
                    f"observation audio artifact is not a RIFF/WAVE file: {media!r}")
        elif mime_type == "image/png":
            require(source_bytes.startswith(b"\x89PNG\r\n\x1a\n"),
                    f"observation image artifact is not a PNG file: {media!r}")
        else:
            raise AssertionError(f"unexpected observation media MIME type: {mime_type!r}")
        return {
            "path": str(destination), "source_path": str(source),
            "mime_type": mime_type, "bytes": len(copied_bytes),
            "source_sha256": source_sha256, "sha256": copied_sha256,
            "copy_verified": True, "retrieval": "provider_authorized_private_local_file",
        }

    @staticmethod
    def mixer_state(project: dict[str, Any]) -> dict[str, Any]:
        return {
            "tracks": [
                {
                    "id": track.get("id"),
                    "muted": track.get("muted"),
                    "solo": track.get("solo"),
                    "fader_db": track.get("fader_db"),
                    "pan": track.get("pan"),
                    "output_id": track.get("output_id"),
                    "sends": sorted(track.get("sends", []), key=lambda item: str(item.get("id", ""))),
                }
                for track in sorted(project.get("tracks", []), key=lambda item: str(item.get("id", "")))
            ],
            "outputs": sorted(project.get("outputs", []), key=lambda item: str(item.get("id", ""))),
        }

    def a07_user_state(self, client: DivisiClient, track_ids: list[str]) -> dict[str, Any]:
        debug = self.dbg("stats")
        controller = debug.get("controller", {})
        timeline_view = self.dbg(
            "read", objectName="timeline.arrange",
            properties=["visibleStartQuarterNotes", "pixelsPerQuarter"],
        ).get("values", {})
        timeline_canvas = self.dbg(
            "read", objectName="timelineCanvas",
            properties=[
                "selectedIds", "selectionStartQuarterNotes", "selectionEndQuarterNotes",
                "playheadQuarterNotes", "loopEnabled", "loopStartQuarterNotes", "loopEndQuarterNotes",
            ],
        ).get("values", {})
        timeline = {**timeline_view, **timeline_canvas}
        piano = self.dbg(
            "read", objectName="pianoRollCanvas", properties=["clipId", "selectedIds"]
        ).get("values", {})
        selected_tracks = []
        for track_id in track_ids:
            current = self.dbg(
                "read", objectName=f"track:{track_id}", properties=["current"]
            ).get("values", {}).get("current")
            if current is True:
                selected_tracks.append(track_id)
        project = self.sdk_project(client, branch="main")
        return {
            "controller_project": controller.get("project", {}),
            "active_graph": debug.get("engine", {}),
            "transport": controller.get("transport", {}),
            "arrangement": timeline,
            "selected_tracks": selected_tracks,
            "selected_clip_ids": timeline.get("selectedIds", []),
            "piano_clip_id": piano.get("clipId", ""),
            "piano_selected_note_ids": piano.get("selectedIds", []),
            "mixer": self.mixer_state(project),
            "main_revision": self.sdk_summary(client, branch="main").get("revision"),
            "captured_monotonic_seconds": time.monotonic(),
        }

    def a09_gateway_transactions(self, client: DivisiClient, base_revision: str) -> dict[str, Any]:
        branch_name = "workflow-a09-" + self.run_id.replace("-", "")[-12:]
        branch = client.branch(
            branch_name, from_revision=base_revision,
            idempotency_key="workflow-a09-branch-" + self.run_id)
        initial_head = str(branch.get("head_revision", ""))
        require(initial_head == base_revision,
                f"A09 private branch did not start at the requested base: {branch!r}")
        history_before = client.history(branch=branch_name, limit=1000).get("revisions", [])
        initial_history_count = len(history_before)
        initial_project = self.sdk_project(client, branch=branch_name)
        require(self.cutoff(initial_project) == 12000.0,
                f"A09 branch base has unexpected Cutoff: {self.cutoff(initial_project)}")

        def current_head() -> str:
            return str(self.sdk_summary(client, branch=branch_name).get("revision", ""))

        def current_history_count() -> int:
            return len(client.history(branch=branch_name, limit=1000).get("revisions", []))

        bad_range_error: dict[str, Any] = {}
        try:
            client.edit(branch_name, base_revision, [
                {"op": "parameter.set", "target": f"{self.filter_id}/cutoff",
                 "value": 9000.0, "unit": "Hz"},
                {"op": "parameter.set", "target": f"{self.filter_id}/cutoff",
                 "value": 99000.0, "unit": "Hz"},
            ], label="A09 mixed valid + out-of-range operation",
               idempotency_key="workflow-a09-bad-range-" + self.run_id)
        except DivisiError as error:
            bad_range_error = error.as_dict()
            require(error.code == "INVALID_EDIT",
                    f"A09 out-of-range batch failed with wrong code: {bad_range_error!r}")
        else:
            raise AssertionError("A09 out-of-range parameter batch unexpectedly staged")
        require(current_head() == base_revision and current_history_count() == initial_history_count,
                "A09 out-of-range batch changed branch head/history")
        range_project = self.sdk_project(client, branch=branch_name)
        require(self.cutoff(range_project) == 12000.0,
                "A09 out-of-range batch partially applied its valid first operation")
        require(range_project == initial_project,
                "A09 out-of-range batch altered project state despite retaining the base head")

        bad_cycle_error: dict[str, Any] = {}
        try:
            client.edit(branch_name, base_revision, [
                {"op": "parameter.set", "target": f"{self.filter_id}/cutoff",
                 "value": 9100.0, "unit": "Hz"},
                {"op": "routing.output.set", "track_id": "demo.chord_bus",
                 "output_id": "demo.reverb_return"},
                {"op": "routing.output.set", "track_id": "demo.reverb_return",
                 "output_id": "demo.chord_bus"},
            ], label="A09 mixed valid + cyclic routing operation",
               idempotency_key="workflow-a09-bad-cycle-" + self.run_id)
        except DivisiError as error:
            bad_cycle_error = error.as_dict()
            require(error.code == "INVALID_EDIT",
                    f"A09 cyclic-routing batch failed with wrong code: {bad_cycle_error!r}")
        else:
            raise AssertionError("A09 cyclic-routing batch unexpectedly staged")
        require(current_head() == base_revision and current_history_count() == initial_history_count,
                "A09 cyclic-routing batch changed branch head/history")
        cycle_project = self.sdk_project(client, branch=branch_name)
        require(self.cutoff(cycle_project) == 12000.0,
                "A09 cyclic-routing batch partially applied its valid first operation")
        require(cycle_project == initial_project,
                "A09 cyclic-routing batch altered project state despite retaining the base head")

        operations = [
            {"op": "parameter.set", "target": f"{self.filter_id}/cutoff",
             "value": 9200.0, "unit": "Hz"},
        ]
        edit_key = "workflow-a09-valid-edit-" + self.run_id
        staged_first = client.edit(
            branch_name, base_revision, operations, label="A09 idempotent edit",
            idempotency_key=edit_key)
        staged_replay = client.edit(
            branch_name, base_revision, operations, label="A09 idempotent edit",
            idempotency_key=edit_key)
        transaction_id = str(staged_first.get("transaction_id", ""))
        require(transaction_id and transaction_id == staged_replay.get("transaction_id"),
                f"A09 same-key/same-body edit replay created a different transaction: "
                f"{staged_first!r} vs {staged_replay!r}")
        require(current_head() == base_revision and current_history_count() == initial_history_count,
                "A09 staging/replaying an edit changed committed branch history")

        commit_key = "workflow-a09-valid-commit-" + self.run_id
        committed_first = client.commit(
            branch_name, transaction_id, base_revision, idempotency_key=commit_key)
        committed_replay = client.commit(
            branch_name, transaction_id, base_revision, idempotency_key=commit_key)
        revision = str(committed_first.get("revision", ""))
        require(revision and revision == committed_replay.get("revision"),
                f"A09 same-key/same-body commit replay returned another revision: "
                f"{committed_first!r} vs {committed_replay!r}")
        history_after = client.history(branch=branch_name, limit=1000).get("revisions", [])
        require(len(history_after) == initial_history_count + 1,
                f"A09 idempotent edit/commit replay must add exactly one revision: "
                f"{initial_history_count} -> {len(history_after)}")
        require(current_head() == revision,
                "A09 private branch head differs from the idempotent commit result")
        committed_project = self.sdk_project(client, branch=branch_name, revision=revision)
        require(self.cutoff(committed_project) == 9200.0,
                "A09 idempotent edit did not persist exactly one intended cutoff value")
        change_page = client.diff(branch_name, base_revision, revision)
        changes = change_page.get("changes", [])
        require(len(changes) == 1 and
                changes[0].get("selector", {}).get("key") == "cutoff",
                f"A09 idempotent edit duplicated or altered the intended change: {changes!r}")
        require(str(self.sdk_summary(client, branch="main").get("revision", "")) == base_revision,
                "A09 private transaction changed the user's main branch")
        result = {
            "branch": branch_name, "base_revision": base_revision,
            "invalid_parameter_error": bad_range_error,
            "invalid_parameter_head_unchanged": True,
            "invalid_parameter_history_count_unchanged": initial_history_count,
            "cyclic_routing_error": bad_cycle_error,
            "cyclic_routing_head_unchanged": True,
            "cyclic_routing_history_count_unchanged": initial_history_count,
            "edit_transaction_id_first": staged_first.get("transaction_id"),
            "edit_transaction_id_replay": staged_replay.get("transaction_id"),
            "commit_revision_first": committed_first.get("revision"),
            "commit_revision_replay": committed_replay.get("revision"),
            "history_count_before": initial_history_count,
            "history_count_after": len(history_after),
            "final_private_cutoff_hz": self.cutoff(committed_project),
            "main_revision_unchanged": base_revision,
        }
        self.record("a09_gateway_idempotency_and_atomic_rejection", result)
        return result

    def core_workflow(self) -> None:
        assert self.client is not None
        client = self.client
        summary = self.sdk_summary(client)
        self.base_revision = str(summary.get("revision", ""))
        require(self.base_revision, f"demo summary omitted revision: {summary!r}")
        base = self.sdk_project(client, branch="main", revision=self.base_revision)
        main_history_before_sdk = client.history(branch="main", limit=1000).get("revisions", [])
        require(isinstance(main_history_before_sdk, list) and main_history_before_sdk,
                "SDK could not snapshot main-branch history before candidate work")
        self.private_project = base
        initial_cutoff = self.cutoff(base, self.filter_id)
        require(initial_cutoff == 12000.0, f"demo Cutoff expected 12000 Hz, got {initial_cutoff}")
        self.evidence["demo_base"] = {
            "revision": self.base_revision,
            "summary": summary,
            "cutoff_hz": initial_cutoff,
            "tracks": [item.get("id") for item in base.get("tracks", [])],
            "initial_modulations": base.get("modulations", []),
        }
        self.evidence["demo_base"]["main_history_count_before_sdk_work"] = len(main_history_before_sdk)
        project_path = self.out / "inspect-initial-project.json"
        project_path.write_text(json.dumps(base, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        self.record("python_inspect_demo", {"summary": summary, "project_snapshot": str(project_path),
                                             "cutoff_hz": initial_cutoff})
        self.capture("00-demo-ready")
        transport_before_observations = self.start_transport()

        self.candidate_branch = "workflow-acceptance-" + self.run_id.replace("-", "")[-12:]
        self.candidate_modulation_id = "workflow.mod.kick_to_resonance." + self.run_id.replace("-", "")[-12:]
        branch = client.branch(self.candidate_branch, from_revision=self.base_revision,
                               idempotency_key="workflow-branch-" + self.run_id)
        self.record("sdk_private_candidate_branch", branch)
        gui_branches = client.branches()
        gui_branch_names = [item.get("name") for item in gui_branches.get("branches", [])]
        require(self.candidate_branch in gui_branch_names,
                f"created candidate branch is not visible to its SDK owner: {gui_branches!r}")
        self.record("sdk_read_candidate_branch_list", gui_branches)
        operations = [
            {"op": "parameter.set", "target": f"{self.filter_id}/cutoff", "value": 14000,
             "unit": "Hz"},
            {"op": "modulation.connect", "id": self.candidate_modulation_id,
             "source": "demo.chord_bus.envelope/out", "target": f"{self.filter_id}/resonance",
             "depth": 0.4, "unit": "Q", "mapping": "linear", "bipolar": False},
        ]
        staged = client.edit(self.candidate_branch, self.base_revision, operations,
                             label="Workflow audible cutoff + resonance modulation",
                             idempotency_key="workflow-stage-" + self.run_id)
        transaction_id = str(staged.get("transaction_id", ""))
        require(transaction_id, f"candidate stage returned no transaction_id: {staged!r}")
        commit = client.commit(self.candidate_branch, transaction_id, self.base_revision,
                               idempotency_key="workflow-commit-" + self.run_id)
        self.candidate_revision = str(commit.get("revision", ""))
        require(self.candidate_revision, f"candidate commit returned no revision: {commit!r}")
        candidate_project = self.sdk_project(client, branch=self.candidate_branch,
                                              revision=self.candidate_revision)
        require(self.cutoff(candidate_project) == 14000.0,
                "candidate parameter edit did not persist at 14000 Hz")
        require(any(item.get("id") == self.candidate_modulation_id
                    for item in candidate_project.get("modulations", [])),
                "candidate modulation.connect did not persist")
        self.evidence["candidate"] = {
            "branch": self.candidate_branch, "base_revision": self.base_revision,
            "revision": self.candidate_revision, "stage": staged, "commit": commit,
            "cutoff_hz": self.cutoff(candidate_project),
            "new_modulation_id": self.candidate_modulation_id,
            "modulations": candidate_project.get("modulations", []),
        }
        candidate_path = self.out / "inspect-candidate-project.json"
        candidate_path.write_text(json.dumps(candidate_project, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        self.record("sdk_stage_commit_audible_candidate", {
            "stage": staged, "commit": commit, "candidate_project": str(candidate_path),
            "cutoff_hz": self.cutoff(candidate_project),
            "new_modulation_id": self.candidate_modulation_id,
        })
        self.candidate_branch_b = "workflow-acceptance-b-" + self.run_id.replace("-", "")[-12:]
        branch_b = client.branch(
            self.candidate_branch_b, from_revision=self.base_revision,
            idempotency_key="workflow-branch-b-" + self.run_id)
        operations_b = [
            {"op": "parameter.set", "target": f"{self.filter_id}/cutoff",
             "value": 8000.0, "unit": "Hz"},
        ]
        staged_b = client.edit(
            self.candidate_branch_b, self.base_revision, operations_b,
            label="Workflow second audible candidate",
            idempotency_key="workflow-stage-b-" + self.run_id)
        transaction_b = str(staged_b.get("transaction_id", ""))
        require(transaction_b, f"second candidate stage returned no transaction_id: {staged_b!r}")
        commit_b = client.commit(
            self.candidate_branch_b, transaction_b, self.base_revision,
            idempotency_key="workflow-commit-b-" + self.run_id)
        candidate_revision_b = str(commit_b.get("revision", ""))
        require(candidate_revision_b and candidate_revision_b != self.candidate_revision,
                "second candidate branch did not produce a distinct revision")
        candidate_project_b = self.sdk_project(
            client, branch=self.candidate_branch_b, revision=candidate_revision_b)
        require(self.cutoff(candidate_project_b) == 8000.0,
                "second candidate branch did not persist its audible 8000 Hz cutoff")
        self.evidence["candidate_b"] = {
            "branch": self.candidate_branch_b, "base_revision": self.base_revision,
            "revision": candidate_revision_b, "stage": staged_b, "commit": commit_b,
            "cutoff_hz": self.cutoff(candidate_project_b),
        }
        self.record("sdk_stage_commit_second_audible_candidate", self.evidence["candidate_b"])

        change_page = client.diff(self.candidate_branch, self.base_revision, self.candidate_revision)
        changes = change_page.get("changes", [])
        mod_change = next((item for item in changes if item.get("selector", {}).get("entity") == "modulation"
                           and item.get("selector", {}).get("id") == self.candidate_modulation_id), None)
        cutoff_change = next((item for item in changes if item.get("selector", {}).get("entity") == "device"
                              and item.get("selector", {}).get("id") == self.filter_id
                              and item.get("selector", {}).get("key") == "cutoff"), None)
        require(mod_change is not None and cutoff_change is not None,
                f"candidate diff omitted required cutoff/modulation edits: {changes!r}")
        selections = [
            {"selector": mod_change["selector"], "decision": "takeCandidate"},
            {"selector": cutoff_change["selector"], "decision": "keepCurrent"},
        ]
        try:
            client.merge(self.candidate_branch, self.candidate_revision, "main", self.base_revision,
                         base_revision=self.base_revision, selections=selections,
                         label="unauthorized SDK merge must require human approval",
                         idempotency_key="workflow-denied-merge-" + self.run_id)
        except DivisiError as error:
            denial = error.as_dict()
            scope = client.scope
            merge_targets = scope.get("merge_targets") if isinstance(scope, dict) else None
            writable_branches = scope.get("writable_branches") if isinstance(scope, dict) else None
            require(isinstance(merge_targets, list) and "main" not in merge_targets and
                    isinstance(writable_branches, list) and "main" not in writable_branches,
                    f"SDK client scope unexpectedly authorizes main merge/write: {scope!r}")
            if error.code == "METHOD_NOT_AVAILABLE":
                require(client.supports("merge") is False,
                        f"main merge method is unavailable for a reason other than scope filtering: {denial!r}")
            else:
                require(error.code == "PERMISSION_DENIED",
                        f"anonymous SDK main merge failed for wrong reason: {denial!r}")
        else:
            raise AssertionError("anonymous SDK unexpectedly merged a private candidate into main")
        unchanged = self.sdk_summary(client)
        unchanged_project = self.sdk_project(client, branch="main")
        unchanged_history = client.history(branch="main", limit=1000).get("revisions", [])
        require(unchanged.get("revision") == self.base_revision,
                "denied SDK main merge changed the main revision")
        require(unchanged_project == base and unchanged_history == main_history_before_sdk,
                "denied SDK main merge changed the main project or history")
        self.record("sdk_main_merge_denied_without_human_approval", {
            "error": denial, "main_revision_unchanged": unchanged.get("revision"),
            "scope": client.handshake.get("scope") if client.handshake else None,
            "main_project_unchanged": unchanged_project == base,
            "main_history_unchanged": unchanged_history == main_history_before_sdk,
        })
        a09_result = self.a09_gateway_transactions(client, self.base_revision)


        track_ids = [str(item.get("id", "")) for item in base.get("tracks", [])]
        require(track_ids and all(track_ids), f"demo project omitted track ids: {track_ids!r}")

        def seconds_at_quarter_notes(position: float) -> float:
            points = sorted(base.get("tempo_map", []), key=lambda item: qn(item.get("at")))
            if not points:
                return position * 0.5
            seconds = 0.0
            cursor = 0.0
            bpm = float(points[0].get("bpm", 120.0))
            for point in points:
                at = qn(point.get("at"))
                if at > position:
                    break
                if at > cursor:
                    seconds += (at - cursor) * 60.0 / bpm
                    cursor = at
                bpm = float(point.get("bpm", bpm))
            if position > cursor:
                seconds += (position - cursor) * 60.0 / bpm
            return seconds

        audition_start_beat = 32.0
        audition_duration_beats = 2.0
        audition_duration_seconds = (
            seconds_at_quarter_notes(audition_start_beat + audition_duration_beats) -
            seconds_at_quarter_notes(audition_start_beat))
        loop_start_beat = 64.0
        loop_end_beat = 96.0
        require(audition_start_beat + audition_duration_beats <= loop_start_beat or
                audition_start_beat >= loop_end_beat,
                "A07 Agent audition is not outside the user's loop")

        a07_readiness_diagnostic: dict[str, Any] = {}

        def a07_ready_state() -> dict[str, Any] | None:
            try:
                state = self.a07_user_state(client, track_ids)
            except Exception as error:
                a07_readiness_diagnostic["read_error"] = repr(error)
                return None
            controller_project = state.get("controller_project", {})
            engine = state.get("active_graph", {})
            transport = state.get("transport", {})
            checks = {
                "controller_main": controller_project.get("branchName") == "main",
                "controller_revision": controller_project.get("revisionId") == self.base_revision,
                "engine_main": engine.get("active_branch") == "main",
                "audible_revision": engine.get("active_revision") == self.base_revision,
                "graph_ready": not engine.get("graph_compiling", True),
                "playing": transport.get("playing") is True,
                "loop_enabled": transport.get("loopEnabled") is True,
                "loop_start": transport.get("loopStartQuarterNotes") == loop_start_beat,
                "loop_end": transport.get("loopEndQuarterNotes") == loop_end_beat,
            }
            a07_readiness_diagnostic.clear()
            a07_readiness_diagnostic.update({"state": state, "checks": checks})
            return state if all(checks.values()) else None

        try:
            before_a07 = self.wait_for(
                "A07 main user graph, transport, loop, and QML state ready",
                a07_ready_state, timeout=30)
        except Exception as error:
            self.record("a07_readiness_failure_diagnostic", {
                "error": str(error), "last_snapshot": a07_readiness_diagnostic,
            })
            raise
        self.record("a07_human_output_before_agents", before_a07)
        before_transport = before_a07["transport"]
        before_arrangement = before_a07["arrangement"]
        before_playhead = float(before_transport.get("playheadQuarterNotes", 0.0))
        require(loop_start_beat <= before_playhead < loop_end_beat,
                f"A07 pre-listen playhead is outside user loop: {before_transport!r}")
        require(before_arrangement.get("loopEnabled") is True and
                before_arrangement.get("loopStartQuarterNotes") == loop_start_beat and
                before_arrangement.get("loopEndQuarterNotes") == loop_end_beat,
                f"A07 arrangement canvas does not expose the user loop: {before_arrangement!r}")

        base_listen_submission = client.listen(
            branch="main", revision=self.base_revision, signal="bus", bus_id=self.bus_id,
            duration_seconds=audition_duration_seconds,
            start_seconds=seconds_at_quarter_notes(audition_start_beat),
            sample_rate=48000, format="float32")
        base_listen = self.observe_job(client, base_listen_submission, "a07-main-reference-outside-loop", "main")
        candidate_a_submission = client.listen(
            branch=self.candidate_branch, revision=self.candidate_revision,
            signal="bus", bus_id=self.bus_id, duration_seconds=audition_duration_seconds,
            start_seconds=seconds_at_quarter_notes(audition_start_beat),
            sample_rate=48000, format="float32")
        candidate_a_listen = self.observe_job(
            client, candidate_a_submission, "a07-candidate-a-outside-loop", self.candidate_branch)
        candidate_b_revision = str(self.evidence["candidate_b"]["revision"])
        candidate_b_submission = client.listen(
            branch=self.candidate_branch_b, revision=candidate_b_revision,
            signal="bus", bus_id=self.bus_id, duration_seconds=audition_duration_seconds,
            start_seconds=seconds_at_quarter_notes(audition_start_beat),
            sample_rate=48000, format="float32")
        candidate_b_listen = self.observe_job(
            client, candidate_b_submission, "a07-candidate-b-outside-loop", self.candidate_branch_b)
        observe_submission = client.observe(
            branch=self.candidate_branch_b, revision=candidate_b_revision,
            view="arrangement", width=1280, height=720,
            start_beat=audition_start_beat, duration_beats=audition_duration_beats)
        candidate_observe = self.observe_job(
            client, observe_submission, "a07-candidate-b-arrangement-outside-loop",
            self.candidate_branch_b)
        audio_jobs = [
            ("main", self.base_revision, base_listen),
            (self.candidate_branch, self.candidate_revision, candidate_a_listen),
            (self.candidate_branch_b, candidate_b_revision, candidate_b_listen),
        ]
        observation_ids: list[str] = []
        expected_start_frame = round(
            seconds_at_quarter_notes(audition_start_beat) * 48000)
        expected_end_frame = round(
            seconds_at_quarter_notes(audition_start_beat + audition_duration_beats) * 48000)
        for branch_name, revision, result in audio_jobs:
            metadata = {
                "branch": result.get("branch"),
                "revision": result.get("revision"),
                "candidate_revision": result.get("candidate_revision"),
                "signal_point": result.get("signal_point"),
                "render_mode": result.get("render_mode"),
                "media_mode": result.get("media_mode"),
                "frame_start": result.get("frame_start"),
                "frame_end": result.get("frame_end"),
                "frame_count": result.get("frame_count"),
                "sample_rate": result.get("sample_rate"),
                "channels": result.get("channels"),
                "format": result.get("format"),
                "observation_id": result.get("observation_id"),
            }
            require(
                metadata["branch"] == branch_name and
                metadata["revision"] == revision and
                metadata["candidate_revision"] == revision and
                metadata["signal_point"] == self.bus_id and
                metadata["render_mode"] == "offline" and
                metadata["media_mode"] == "audio/wav" and
                metadata["frame_start"] == expected_start_frame and
                metadata["frame_end"] == expected_end_frame and
                metadata["frame_count"] == expected_end_frame - expected_start_frame and
                metadata["sample_rate"] == 48000 and metadata["channels"] == 2 and
                metadata["format"] == "float32" and
                isinstance(metadata["observation_id"], str) and metadata["observation_id"],
                f"A07 audio job did not render its requested independent QN32–34 snapshot: {metadata!r}")
            observation_ids.append(metadata["observation_id"])
            level = result.get("level", {})
            rms = float(level.get("rms", 0.0)) if isinstance(level, dict) else 0.0
            require(rms > 0.0 and math.isfinite(rms),
                    f"A07 {branch_name} audio job has no finite audible signal metric: {level!r}")
        require(len(set(observation_ids)) == len(audio_jobs),
                f"A07 main/A/B audio did not come from three independent jobs: {observation_ids!r}")
        image_metadata = {
            key: candidate_observe.get(key)
            for key in ("branch", "revision", "candidate_revision", "render_mode",
                        "media_mode", "signal_point", "view", "coordinate_transform")
        }
        transform = candidate_observe.get("coordinate_transform", {})
        image_media = candidate_observe.get("media", {})
        require(
            image_metadata["branch"] == self.candidate_branch_b and
            image_metadata["revision"] == candidate_b_revision and
            image_metadata["candidate_revision"] == candidate_b_revision and
            image_metadata["render_mode"] == "offline" and
            image_metadata["media_mode"] == "image/png" and
            image_metadata["signal_point"] == "arrangement" and
            image_metadata["view"] == "arrangement" and
            isinstance(transform, dict) and transform.get("space") == "quarter_notes" and
            transform.get("start") == audition_start_beat and
            transform.get("end") == audition_start_beat + audition_duration_beats and
            isinstance(image_media, dict) and image_media.get("mime_type") == "image/png" and
            image_media.get("width") == 1280 and image_media.get("height") == 720,
            f"A07 candidate image lacks permitted QN32–34 arrangement provenance: {image_metadata!r}")
        self.record("a07_observation_provenance", {
            "audio_jobs": [
                {"branch": branch_name, "revision": revision,
                 "observation_id": result.get("observation_id"),
                 "frame_start": result.get("frame_start"), "frame_end": result.get("frame_end")}
                for branch_name, revision, result in audio_jobs
            ],
            "private_image_metadata": image_metadata,
            "qn_range": [audition_start_beat, audition_start_beat + audition_duration_beats],
        })
        base_audio_capture = self.copy_media(base_listen, "a07-main-reference-outside-loop.wav")
        candidate_a_capture = self.copy_media(candidate_a_listen, "a07-candidate-a-outside-loop.wav")
        candidate_b_capture = self.copy_media(candidate_b_listen, "a07-candidate-b-outside-loop.wav")
        observe_capture = self.copy_media(candidate_observe, "a07-candidate-b-outside-loop.png")
        rms_base = float(base_listen.get("level", {}).get("rms", 0.0))
        rms_candidate_a = float(candidate_a_listen.get("level", {}).get("rms", 0.0))
        rms_candidate_b = float(candidate_b_listen.get("level", {}).get("rms", 0.0))
        require(base_audio_capture["sha256"] != candidate_a_capture["sha256"],
                "A07 candidate A audio bytes are identical to the main reference")
        require(base_audio_capture["sha256"] != candidate_b_capture["sha256"],
                "A07 candidate B audio bytes are identical to the main reference")
        require(candidate_a_capture["sha256"] != candidate_b_capture["sha256"],
                "A07 candidate A and B audio bytes are identical")

        after_a07 = self.a07_user_state(client, track_ids)
        after_transport = after_a07["transport"]
        after_arrangement = after_a07["arrangement"]
        require(after_a07["main_revision"] == before_a07["main_revision"] == self.base_revision,
                f"A07 offline work changed the human main revision: {before_a07['main_revision']} -> "
                f"{after_a07['main_revision']}")
        require(after_a07["controller_project"].get("branchName") ==
                before_a07["controller_project"].get("branchName") == "main",
                "A07 offline work changed the user's active branch")
        require(after_a07["controller_project"].get("revisionId") ==
                before_a07["controller_project"].get("revisionId") == self.base_revision,
                "A07 offline work changed the user's project revision")
        require(after_a07["active_graph"].get("active_branch") ==
                before_a07["active_graph"].get("active_branch") == "main" and
                after_a07["active_graph"].get("active_revision") ==
                before_a07["active_graph"].get("active_revision") == self.base_revision,
                "A07 offline rendering replaced the user's audible graph")
        require(not after_a07["active_graph"].get("graph_compiling", True),
                f"A07 graph did not settle after candidate rendering: {after_a07['active_graph']!r}")
        require(after_transport.get("playing") is True and
                after_transport.get("loopEnabled") is True and
                after_transport.get("loopStartQuarterNotes") == loop_start_beat and
                after_transport.get("loopEndQuarterNotes") == loop_end_beat,
                f"A07 offline work disturbed the human transport/loop: {after_transport!r}")
        require(after_arrangement.get("loopEnabled") is True and
                after_arrangement.get("loopStartQuarterNotes") == loop_start_beat and
                after_arrangement.get("loopEndQuarterNotes") == loop_end_beat,
                f"A07 offline work disturbed the QML arrangement loop: {after_arrangement!r}")
        main_project_after_sdk = self.sdk_project(client, branch="main")
        main_history_after_sdk = client.history(branch="main", limit=1000).get("revisions", [])
        main_revision_after_sdk = str(self.sdk_summary(client, branch="main").get("revision", ""))
        require(main_revision_after_sdk == self.base_revision,
                f"SDK candidate/observation work wrote a new main revision: "
                f"{self.base_revision} -> {main_revision_after_sdk}")
        require(main_project_after_sdk == base,
                "SDK candidate/observation work changed the main project snapshot")
        require(main_history_after_sdk == main_history_before_sdk,
                "SDK candidate/observation work changed main branch history")
        self.record("sdk_did_not_write_main_before_human_takeover", {
            "main_revision": main_revision_after_sdk,
            "main_project_matches_initial_snapshot": True,
            "main_history_count_before": len(main_history_before_sdk),
            "main_history_count_after": len(main_history_after_sdk),
            "main_history_unchanged": True,
        })

        def stable_user_output(state: dict[str, Any]) -> dict[str, Any]:
            transport = state["transport"]
            arrangement = state["arrangement"]
            return {
                "active_branch": state["controller_project"].get("branchName"),
                "project_revision": state["controller_project"].get("revisionId"),
                "audible_branch": state["active_graph"].get("active_branch"),
                "audible_revision": state["active_graph"].get("active_revision"),
                "transport": {
                    "playing": transport.get("playing"),
                    "loopEnabled": transport.get("loopEnabled"),
                    "loopStartQuarterNotes": transport.get("loopStartQuarterNotes"),
                    "loopEndQuarterNotes": transport.get("loopEndQuarterNotes"),
                },
                "arrangement": {
                    key: arrangement.get(key) for key in (
                        "visibleStartQuarterNotes", "pixelsPerQuarter", "selectedIds",
                        "selectionStartQuarterNotes", "selectionEndQuarterNotes",
                        "loopEnabled", "loopStartQuarterNotes", "loopEndQuarterNotes",
                    )
                },
                "selected_tracks": state["selected_tracks"],
                "selected_clip_ids": state["selected_clip_ids"],
                "piano_clip_id": state["piano_clip_id"],
                "piano_selected_note_ids": state["piano_selected_note_ids"],
                "mixer": state["mixer"],
            }

        before_stable = stable_user_output(before_a07)
        after_stable = stable_user_output(after_a07)
        require(after_stable == before_stable,
                f"A07 listen/observe changed human selection, zoom, mixer, routing, faders, "
                f"branch, audible revision, or loop: {before_stable!r} -> {after_stable!r}")
        after_playhead = float(after_transport.get("playheadQuarterNotes", 0.0))
        require(loop_start_beat <= after_playhead < loop_end_beat,
                f"A07 post-listen playhead is outside the user loop: {after_transport!r}")
        loop_length = loop_end_beat - loop_start_beat
        modulo_progress = (
            ((after_playhead - loop_start_beat) % loop_length) -
            ((before_playhead - loop_start_beat) % loop_length)
        ) % loop_length
        require(modulo_progress > 1e-6,
                f"A07 main timeline did not progress modulo [64,96): "
                f"{before_playhead} -> {after_playhead}, delta={modulo_progress}")
        state_snapshot_path = self.out / "a07-user-state-before-after.json"
        state_snapshot_path.write_text(json.dumps(
            {"before": before_a07, "after": after_a07, "stable_before": before_stable,
             "stable_after": after_stable}, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        self.record("sdk_independent_listen_observe_transport_unchanged", {
            "user_loop_quarter_notes": [loop_start_beat, loop_end_beat],
            "agent_audition_interval": {
                "start_beat": audition_start_beat,
                "end_beat": audition_start_beat + audition_duration_beats,
                "start_seconds": seconds_at_quarter_notes(audition_start_beat),
                "duration_seconds": audition_duration_seconds,
                "outside_user_loop": True,
            },
            "candidate_a": self.evidence["candidate"],
            "candidate_b": self.evidence["candidate_b"],
            "baseline_audio": {"result": base_listen, "capture": base_audio_capture},
            "candidate_a_audio": {"result": candidate_a_listen, "capture": candidate_a_capture},
            "candidate_b_audio": {"result": candidate_b_listen, "capture": candidate_b_capture},
            "candidate_observe": {"result": candidate_observe, "capture": observe_capture},
            "rms": {"main": rms_base, "candidate_a": rms_candidate_a, "candidate_b": rms_candidate_b},
            "before_user_state": before_stable, "after_user_state": after_stable,
            "before_playhead": before_playhead, "after_playhead": after_playhead,
            "modulo_loop_progress_quarter_notes": modulo_progress,
            "state_snapshot": str(state_snapshot_path), "a09": a09_result,
        })
        self.capture("02-independent-observation-main-still-playing")

        # The following UI gestures remain backed by the open SDK connection for revision-count evidence.
        history_before = client.history(branch="main", limit=1000).get("revisions", [])
        track_name = "track:demo.chord_bus"
        track_bounds = self.dbg("bounds", objectName=track_name)
        require(track_bounds.get("visible") is True and track_bounds.get("enabled") is True,
                f"demo chord bus track is not visible/editable in the real GUI: {track_bounds!r}")
        track_width = float(track_bounds.get("width", 0.0))
        track_height = float(track_bounds.get("height", 0.0))
        require(track_width > 0 and track_height > 0,
                f"demo chord bus row has invalid measured bounds: {track_bounds!r}")
        track_click = {"x": track_width * 0.08, "y": track_height * 0.5}
        self.dbg("click", objectName=track_name, **track_click)
        self.wait_for("chord bus selected from measured track-row bounds", lambda: (
            self.dbg("read", objectName=track_name, properties=["current"])
            .get("values", {}).get("current") is True))
        dial_name = f"dial:{self.filter_id}/cutoff"
        dial_bounds = self.wait_for("selected chord bus Cutoff dial", lambda: self.dbg("bounds", objectName=dial_name))
        require(dial_bounds.get("visible") is True and dial_bounds.get("enabled") is True,
                f"real Cutoff dial is not visible/editable: {dial_bounds!r}")
        dial_value_name = f"dialValue:{self.filter_id}/cutoff"
        dial_read = self.dbg("read", objectName=dial_value_name, properties=["value", "display"])
        self.record("debug_read_cutoff_ui", {"objectName": dial_value_name, "values": dial_read.get("values")})
        self.capture("03-cutoff-control-selected")

        width = float(dial_bounds["width"])
        height = float(dial_bounds["height"])
        local_x = width / 2.0
        center_y = height / 2.0
        self.dbg("mousePress", objectName=dial_name, x=local_x, y=center_y)
        self.dbg("mouseMove", objectName=dial_name, x=local_x, y=center_y + 12.0)
        preview_ui = self.dbg("read", objectName=dial_value_name, properties=["value", "display"])
        preview_hz = float(preview_ui.get("values", {}).get("value", "nan"))
        require(preview_hz == 10800.0,
                f"real Cutoff gesture did not expose the 10800 Hz preview before Esc: {preview_ui!r}")
        self.dbg("key", objectName=dial_name, key="Escape")
        self.dbg("mouseRelease", objectName=dial_name, x=local_x, y=center_y + 12.0)
        cancel_project = self.sdk_project(client, branch="main")
        cancel_revision = str(self.sdk_summary(client).get("revision", ""))
        cancel_ui = self.dbg("read", objectName=dial_value_name, properties=["value", "display"])
        require(self.cutoff(cancel_project) == 12000.0,
                f"Escape did not cancel the active Cutoff gesture: {self.cutoff(cancel_project)}")
        require(cancel_revision == self.base_revision,
                f"cancelled Cutoff gesture created a revision: {cancel_revision} != {self.base_revision}")
        cancel_ui_hz = float(cancel_ui.get("values", {}).get("value", "nan"))
        require(cancel_ui_hz == 12000.0, f"Cutoff UI value did not return to 12000 Hz after Esc: {cancel_ui!r}")
        self.record("real_drag_escape_cancel", {
            "preview_ui_hz_before_escape": preview_hz,
            "main_cutoff_after_cancel_hz": self.cutoff(cancel_project),
            "revision_unchanged": cancel_revision,
            "ui_read_after_cancel": cancel_ui.get("values"),
        })
        self.capture("04-cutoff-escape-cancelled")

        self.real_drag({"objectName": dial_name, "x": local_x, "y": center_y},
                       {"objectName": dial_name, "x": local_x, "y": center_y + 24.0}, steps=8)
        dial_after_drag = self.dbg("read", objectName=dial_value_name, properties=["value", "display"])
        require(float(dial_after_drag.get("values", {}).get("value", "nan")) == 9600.0,
                f"Cutoff UI did not display the 9600 Hz committed value: {dial_after_drag!r}")
        after_drag = self.wait_cutoff(client, 9600.0)
        drag_summary = self.sdk_summary(client)
        history_after_drag = client.history(branch="main", limit=1000).get("revisions", [])
        require(len(history_after_drag) == len(history_before) + 1,
                f"one completed knob drag must make exactly one history entry: {len(history_before)} -> {len(history_after_drag)}")
        drag_revision = str(drag_summary.get("revision", ""))
        require(drag_revision and drag_revision != self.base_revision,
                "completed Cutoff gesture did not create a new immutable main revision")
        self.record("real_drag_cutoff_to_9600_single_edit", {
            "main_cutoff_hz": self.cutoff(after_drag), "revision": drag_revision,
            "history_before_count": len(history_before), "history_after_count": len(history_after_drag),
            "gesture": {"from_hz": 12000, "to_hz": 9600, "steps": 8},
        })
        self.capture("05-cutoff-dragged-to-9600")

        undo_bounds = self.dbg("bounds", objectName="edit.undo")
        require(undo_bounds.get("enabled") is True, f"Undo button not enabled after drag: {undo_bounds!r}")
        self.dbg("click", objectName="edit.undo")
        undo_project = self.wait_cutoff(client, 12000.0)
        undo_revision = str(self.sdk_summary(client).get("revision", ""))
        require(undo_revision != drag_revision, "GUI Undo did not publish a new main revision")
        self.record("real_gui_undo_cutoff_gesture", {"cutoff_hz": self.cutoff(undo_project),
                                                       "revision": undo_revision})
        self.capture("06-gui-undo-cutoff")

        redo_bounds = self.dbg("bounds", objectName="edit.redo")
        require(redo_bounds.get("enabled") is True, f"Redo button not enabled after Undo: {redo_bounds!r}")
        self.dbg("click", objectName="edit.redo")
        redo_project = self.wait_cutoff(client, 9600.0)
        redo_revision = str(self.sdk_summary(client).get("revision", ""))
        require(redo_revision != undo_revision, "GUI Redo did not publish a new main revision")
        self.record("real_gui_redo_cutoff_gesture", {"cutoff_hz": self.cutoff(redo_project),
                                                       "revision": redo_revision})
        self.capture("07-gui-redo-cutoff")
        self.evidence["human_cutoff"] = {"base_revision": self.base_revision,
                                           "edit_revision": drag_revision,
                                           "undo_revision": undo_revision,
                                           "redo_revision": redo_revision,
                                           "final_hz_before_merge": self.cutoff(redo_project)}
        self.flush()

        # Candidate selectors come from the actual diff; the QML objectName is its sorted compact JSON selector.
        mod_selector = mod_change["selector"]
        cutoff_selector = cutoff_change["selector"]
        self.evidence["candidate"]["selectors"] = {"modulation": mod_selector, "cutoff": cutoff_selector}
        self.evidence["candidate"]["diff"] = change_page
        self.record("sdk_candidate_diff_selectors", {"changes": changes, "selected_for_human_merge": mod_selector,
                                                       "kept_current": cutoff_selector})
        self.client.close()
        self.client = None
        self.sdk_disconnected = True
        def main_continues_after_agent_disconnect() -> dict[str, Any] | None:
            state = self.dbg("stats")
            controller = state.get("controller", {})
            project_state = controller.get("project", {})
            transport_state = controller.get("transport", {})
            engine_state = state.get("engine", {})
            if (
                project_state.get("branchName") == "main" and
                project_state.get("revisionId") == redo_revision and
                transport_state.get("playing") is True and
                transport_state.get("loopEnabled") is True and
                transport_state.get("loopStartQuarterNotes") == 64 and
                transport_state.get("loopEndQuarterNotes") == 96 and
                engine_state.get("active_branch") == "main" and
                engine_state.get("active_revision") == redo_revision and
                not engine_state.get("graph_compiling", True)
            ):
                return state
            return None

        agent_disconnect_state = self.wait_for(
            "A09 main live graph and loop remain active after Agent socket closes",
            main_continues_after_agent_disconnect, timeout=20)
        self.record("a09_main_continues_playing_after_agent_disconnect", {
            "python_sdk_socket_connected": False,
            "expected_branch": "main", "expected_revision": redo_revision,
            "loop_quarter_notes": [64, 96],
            "debug_stats": agent_disconnect_state,
        })
        self.record("python_sdk_disconnected_before_gui_approval", {
            "candidate_branch": self.candidate_branch,
            "candidate_revision": self.candidate_revision,
            "reason": "anonymous socket client cannot merge into main; human approval continues through the trusted Qt Studio UI",
        })

        self.capture("08-before-human-merge")
        self.open_collaboration()
        self.capture("09-collaboration-branches")

        self.select_branch_control(self.candidate_branch, action="compare")
        self.wait_for("candidate comparison visible", lambda: self.dbg(
            "bounds", objectName="collaboration.apply").get("visible") is True)
        self.wait_for("candidate modulation change visible", lambda: self.has_bounds(
            self.selector_object_name(mod_selector)))
        self.wait_for("candidate cutoff change visible", lambda: self.has_bounds(
            self.selector_object_name(cutoff_selector)))
        self.capture("10-candidate-conflict-review")

        mod_control = self.selector_object_name(mod_selector)
        cutoff_control = self.selector_object_name(cutoff_selector)
        mod_bounds = self.dbg("bounds", objectName=mod_control)
        cutoff_change_bounds = self.dbg("bounds", objectName=cutoff_control)
        require(mod_bounds.get("visible") is True and mod_bounds.get("enabled") is True,
                f"candidate modulation is not user-selectable in the Qt merge UI: {mod_bounds!r}")
        require(cutoff_change_bounds.get("visible") is True,
                f"candidate Cutoff conflict is not visible in the Qt merge UI: {cutoff_change_bounds!r}")
        self.dbg("click", objectName=mod_control)
        self.capture("11-human-selected-only-modulation")
        apply_bounds = self.dbg("bounds", objectName="collaboration.apply")
        require(apply_bounds.get("enabled") is True,
                f"GUI selective merge Apply is not enabled after selecting modulation: {apply_bounds!r}")
        pre_merge_revision = redo_revision
        self.dbg("click", objectName="collaboration.apply")
        merge_revision = self.wait_for("trusted GUI selective merge revision", lambda: (
            lambda revision: revision if revision and revision != pre_merge_revision else None
        )(str(self.stats().get("project", {}).get("revisionId", ""))), timeout=30)
        self.capture("12-after-human-selective-merge")
        self.record("trusted_qt_selective_merge", {
            "revision": merge_revision,
            "selected_change": mod_selector,
            "kept_current_change": cutoff_selector,
            "merge_input_events": ["click sidebar.collaboration", "real coordinate click candidate Compare",
                                   "click candidate modulation selector", "click collaboration.apply"],
            "python_socket_connected": False,
        })

        verify = DivisiClient(str(self.gateway_socket), client_identity="workflow-final-check", timeout=90)
        verify.connect()
        merged_project = self.sdk_project(verify, branch="main")
        require(self.cutoff(merged_project) == 9600.0,
                f"selective GUI merge overwrote the human Cutoff: {self.cutoff(merged_project)}")
        require(any(item.get("id") == self.candidate_modulation_id
                    for item in merged_project.get("modulations", [])),
                "selective GUI merge did not apply the selected connection")
        require(str(self.sdk_summary(verify).get("revision", "")) == merge_revision,
                "SDK main head does not match the trusted GUI merge revision")
        self.record("python_verify_selective_merge", {
            "revision": merge_revision, "main_cutoff_hz": self.cutoff(merged_project),
            "selected_modulation_present": True,
        })
        verify.close()
        self.client = None
        self.sdk_disconnected = True

        undo_merge_bounds = self.dbg("bounds", objectName="edit.undo")
        require(undo_merge_bounds.get("enabled") is True,
                f"GUI merge Undo is unavailable after Python disconnect: {undo_merge_bounds!r}")
        self.dbg("click", objectName="edit.undo")
        undo_merge_revision = self.wait_for("GUI merge undo revision", lambda: (
            lambda revision: revision if revision and revision != merge_revision else None
        )(str(self.stats().get("project", {}).get("revisionId", ""))), timeout=30)
        self.capture("13-gui-undo-merge-python-disconnected")
        self.record("real_gui_undo_merge_while_python_disconnected", {
            "revision": undo_merge_revision, "python_socket_connected": False,
        })

        final_client = DivisiClient(str(self.gateway_socket), client_identity="workflow-final-state", timeout=90)
        final_client.connect()
        final_project = self.sdk_project(final_client, branch="main")
        final_summary = self.sdk_summary(final_client)
        old_project = self.sdk_project(final_client, branch="main", revision=self.base_revision)
        require(self.cutoff(final_project) == 9600.0,
                f"undoing the merge did not preserve the human 9600 Hz Cutoff: {self.cutoff(final_project)}")
        require(not any(item.get("id") == self.candidate_modulation_id
                        for item in final_project.get("modulations", [])),
                "GUI Undo of merge did not remove the selected candidate connection")
        require(self.cutoff(old_project) == 12000.0,
                f"original immutable revision is unreadable or changed: {self.cutoff(old_project)}")
        self.record("python_final_inspect_old_revision_after_gui_undo", {
            "current_main_revision": final_summary.get("revision"),
            "current_cutoff_hz": self.cutoff(final_project),
            "candidate_connection_removed_by_gui_undo": True,
            "old_revision": self.base_revision,
            "old_revision_cutoff_hz": self.cutoff(old_project),
            "old_revision_still_readable": True,
        })
        final_client.close()

    @staticmethod
    def selector_object_name(selector: dict[str, Any]) -> str:
        stable = json.dumps(selector, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
        return "change:" + stable

    def has_bounds(self, name: str) -> bool:
        try:
            value = self.dbg("bounds", objectName=name)
            return bool(value.get("visible") and value.get("enabled"))
        except RuntimeError:
            return False

    def select_branch_control(self, branch: str, *, action: str) -> None:
        if action not in {"compare", "switch"}:
            raise ValueError(f"unsupported collaboration action {action!r}")
        object_name = f"branch.{action}:{branch}"
        bounds = self.dbg("bounds", objectName=object_name)
        require(bounds.get("visible") is True and bounds.get("enabled") is True,
                f"collaboration control {object_name!r} is not visible/enabled: {bounds!r}")
        self.record("collaboration_real_input_target", {
            "branch": branch, "action": action, "objectName": object_name,
            "control_bounds": bounds.get("bounds"),
            "geometry_source": "stable QML objectName; click sent through DebugBridge QtTest input",
        })
        self.dbg("click", objectName=object_name)

    def open_collaboration(self) -> None:
        state = self.dbg("read", objectName="sidebar.collaboration", properties=["checked"])
        opened = bool(state.get("values", {}).get("checked"))
        if not opened:
            self.dbg("click", objectName="sidebar.collaboration")
            self.wait_for("collaboration panel visible", lambda: bool(
                self.dbg("read", objectName="sidebar.collaboration", properties=["checked"])
                    .get("values", {}).get("checked")))
        self.wait_for("collaboration branch controls ready", lambda: (
            lambda bounds: bounds.get("visible") is True and bounds.get("enabled") is True
        )(self.dbg("bounds", objectName="branch.refresh")))
        self.dbg("click", objectName="branch.refresh")
        self.wait_for("collaboration branch refresh completed", lambda: (
            self.dbg("bounds", objectName="branch.refresh").get("enabled") is True))

    def close_collaboration(self) -> None:
        state = self.dbg("read", objectName="sidebar.collaboration", properties=["checked"])
        if bool(state.get("values", {}).get("checked")):
            self.dbg("click", objectName="sidebar.collaboration")
            self.wait_for("collaboration panel closed", lambda: not bool(
                self.dbg("read", objectName="sidebar.collaboration", properties=["checked"])
                    .get("values", {}).get("checked")))


    def a02_shared_pattern(self) -> None:
        client = DivisiClient(str(self.gateway_socket), client_identity="workflow-a02", timeout=90)
        client.connect()
        try:
            main_summary = self.sdk_summary(client)
            base_revision = str(main_summary.get("revision", ""))
            project = self.sdk_project(client, branch="main", revision=base_revision)
            pattern_id = "demo.upper_saw.pattern"
            source_clip = next((item for item in project.get("clips", [])
                                if item.get("pattern_id") == pattern_id), None)
            require(source_clip is not None, f"A02 source clip for {pattern_id} is missing")
            source_start = qn(source_clip.get("start"))
            source_length = qn(source_clip.get("length"))
            require(source_length > 0, f"A02 source clip has invalid length: {source_clip!r}")
            self.a02_branch = "workflow-zz-a02-" + self.run_id.replace("-", "")[-8:]
            branch = client.branch(self.a02_branch, from_revision=base_revision,
                                   idempotency_key="workflow-a02-branch-" + self.run_id)
            ops: list[dict[str, Any]] = []
            copy_ids = [f"workflow.a02.shared-copy.{index}" for index in range(1, 4)]
            for index, clip_id in enumerate(copy_ids, start=1):
                ops.append({"op": "clip.copy", "clip_id": source_clip["id"], "id": clip_id,
                            "start": qn_json(source_start + source_length * index), "scope": "shared"})
            staged = client.edit(self.a02_branch, str(branch.get("head_revision", base_revision)), ops,
                                 label="A02 share one Pattern across four clip references",
                                 idempotency_key="workflow-a02-stage-" + self.run_id)
            committed = client.commit(self.a02_branch, staged["transaction_id"],
                                      str(branch.get("head_revision", base_revision)),
                                      idempotency_key="workflow-a02-commit-" + self.run_id)
            a02_revision = str(committed["revision"])
            before_edit = self.sdk_project(client, branch=self.a02_branch, revision=a02_revision)
            refs = [item for item in before_edit.get("clips", []) if item.get("pattern_id") == pattern_id]
            require(len(refs) == 4, f"A02 branch must show four shared clip references, got {len(refs)}")
            starts = sorted(qn(item.get("start")) for item in refs)
            expected_starts = [source_start + source_length * index for index in range(4)]
            require(starts == expected_starts, f"A02 references are not repeated at phrase spacing: {starts!r}")
            self.record("a02_sdk_create_four_shared_pattern_references", {
                "branch": self.a02_branch, "branch_result": branch, "commit": committed,
                "pattern_id": pattern_id, "clip_ids": [item.get("id") for item in refs],
                "starts_quarter_notes": starts, "same_pattern_reference_count": len(refs),
                "source_track_id": source_clip.get("track_id"),
            })

            self.open_collaboration()
            self.capture("14-a02-branch-list")
            self.select_branch_control(self.a02_branch, action="switch")
            self.wait_for("GUI switched to A02 branch", lambda: (
                self.stats().get("project", {}).get("branchName") == self.a02_branch))
            graph_snapshot: dict[str, Any] = {}

            def a02_graph_ready() -> bool:
                nonlocal graph_snapshot
                graph_snapshot = self.dbg("stats")
                controller = graph_snapshot.get("controller", {})
                project_state = controller.get("project", {})
                engine = graph_snapshot.get("engine", {})
                return (
                    not project_state.get("loading", True) and
                    project_state.get("branchName") == self.a02_branch and
                    project_state.get("revisionId") == a02_revision and
                    engine.get("requested_branch") == self.a02_branch and
                    engine.get("requested_revision") == a02_revision and
                    engine.get("active_branch") == self.a02_branch and
                    engine.get("active_revision") == a02_revision and
                    not engine.get("graph_compiling", True) and
                    not engine.get("graph_error", "")
                )

            try:
                self.wait_for("A02 branch revision active and audio graph ready",
                              a02_graph_ready, timeout=45)
                self.record("a02_branch_revision_audio_graph_ready", {
                    "branch": self.a02_branch, "revision": a02_revision,
                    "controller_project": graph_snapshot.get("controller", {}).get("project", {}),
                    "engine": graph_snapshot.get("engine", {}),
                })
            except Exception as exc:
                self.record("a02_graph_readiness_diagnostic", {
                    "branch": self.a02_branch, "expected_revision": a02_revision,
                    "last_debug_stats": graph_snapshot, "error": str(exc),
                })
                raise
            self.close_collaboration()

            track_id = str(source_clip.get("track_id", ""))
            self.dbg("click", objectName=f"track:{track_id}")
            self.dbg("click", objectName="workspace.arrange")
            arr = self.dbg("read", objectName="timeline.arrange", properties=[
                "visibleStartQuarterNotes", "pixelsPerQuarter", "rowHeight", "headerHeight", "scrollY"]
            ).get("values", {})
            track_order = sorted(before_edit.get("tracks", []), key=lambda item: (item.get("order", 0), item.get("id", "")))
            row_index = next(index for index, item in enumerate(track_order) if item.get("id") == track_id)
            visible_start = float(arr.get("visibleStartQuarterNotes", 0))
            pixels_per_quarter = float(arr.get("pixelsPerQuarter", 0))
            row_height = float(arr.get("rowHeight", 0))
            header_height = float(arr.get("headerHeight", 0))
            scroll_y = float(arr.get("scrollY", 0))
            require(pixels_per_quarter > 0 and row_height > 0,
                    f"arrangement timeline has invalid live coordinate transform: {arr!r}")
            clip_center_time = source_start + source_length / 2.0
            arrange_x = (clip_center_time - visible_start) * pixels_per_quarter
            arrange_y = header_height + row_index * row_height - scroll_y + row_height / 2.0
            arrange_bounds = self.dbg("bounds", objectName="timeline.arrange").get("bounds", {})
            require(0 <= arrange_x < float(arrange_bounds.get("width", 0)) and
                    0 <= arrange_y < float(arrange_bounds.get("height", 0)),
                    f"source clip is outside the visible arrangement viewport: x={arrange_x}, y={arrange_y}, bounds={arrange_bounds!r}")
            self.dbg("doubleClick", objectName="timeline.arrange", x=arrange_x, y=arrange_y)
            self.wait_for("source Pattern opened by real arrangement double-click", lambda: (
                self.dbg("bounds", objectName="pianoRollCanvas").get("visible") is True))
            piano = self.dbg("read", objectName="pianoRollCanvas", properties=[
                "clipId", "visibleStartQuarterNotes", "pixelsPerQuarter", "topPitch", "noteHeight",
                "keyboardWidth", "rulerHeight", "velocityLaneHeight"]
            ).get("values", {})
            if piano.get("clipId") != source_clip.get("id"):
                # Try the normal Piano workspace selection path, then insist it is the intended clip.
                self.dbg("click", objectName="workspace.piano")
                piano = self.dbg("read", objectName="pianoRollCanvas", properties=[
                    "clipId", "visibleStartQuarterNotes", "pixelsPerQuarter", "topPitch", "noteHeight",
                    "keyboardWidth", "rulerHeight", "velocityLaneHeight"]
                ).get("values", {})
            require(piano.get("clipId") == source_clip.get("id"),
                    f"GUI opened wrong clip for A02 Pattern edit: {piano!r}")
            scope = self.dbg("read", objectName="pattern.scope", properties=["label", "checked"])
            if scope.get("values", {}).get("label") != "共享乐句":
                self.dbg("click", objectName="pattern.scope")
                scope = self.dbg("read", objectName="pattern.scope", properties=["label", "checked"])
            require(scope.get("values", {}).get("label") == "共享乐句",
                    f"GUI could not select shared Pattern edit scope: {scope!r}")

            original_pattern = next((item for item in before_edit.get("patterns", [])
                                      if item.get("id") == pattern_id), None)
            require(original_pattern is not None, f"A02 pattern {pattern_id} missing")
            piano_bounds = self.dbg("bounds", objectName="pianoRollCanvas").get("bounds", {})
            canvas_width = float(piano_bounds.get("width", 0))
            canvas_height = float(piano_bounds.get("height", 0))
            ppq = float(piano.get("pixelsPerQuarter", 0))
            note_height = float(piano.get("noteHeight", 0))
            top_pitch = int(piano.get("topPitch", 0))
            ruler_height = float(piano.get("rulerHeight", 0))
            velocity_height = float(piano.get("velocityLaneHeight", 0))
            keyboard_width = float(piano.get("keyboardWidth", 0))
            piano_start = float(piano.get("visibleStartQuarterNotes", 0))
            require(ppq > 0 and note_height > 0, f"piano roll mapping is invalid: {piano!r}")
            visible_notes: list[tuple[float, dict[str, Any]]] = []
            note_geometry: list[dict[str, Any]] = []
            for note in original_pattern.get("notes", []):
                start = qn(note.get("start"))
                length = qn(note.get("length"))
                pitch = int(note.get("pitch", -1))
                x = keyboard_width + (start + length / 2.0 - piano_start) * ppq
                y = ruler_height + (top_pitch - pitch + 0.5) * note_height
                inside = (length >= 1.0 and keyboard_width < x < canvas_width and
                          ruler_height < y < canvas_height - velocity_height)
                note_geometry.append({"id": note.get("id"), "start": start, "length": length,
                                      "pitch": pitch, "x": x, "y": y, "inside_visible_note_area": inside})
                if inside:
                    visible_notes.append((length, {"note": note, "x": x, "y": y, "start": start,
                                                   "length": length, "pitch": pitch}))
            a02_snapshot = self.out / "inspect-a02-before-gui.json"
            a02_snapshot.write_text(json.dumps(before_edit, ensure_ascii=False, indent=2) + "\n",
                                    encoding="utf-8")
            self.record("a02_piano_roll_coordinate_evidence", {
                "branch": self.a02_branch, "clip_id": piano.get("clipId"), "pattern_id": pattern_id,
                "piano_roll": piano, "canvas_bounds": piano_bounds,
                "mapped_note_count": len(note_geometry), "visible_note_count": len(visible_notes),
                "notes": note_geometry, "project_snapshot": str(a02_snapshot),
            })
            self.capture("15-a02-shared-pattern-piano-roll")
            status_read_unavailable = False

            def read_status_after_release() -> str | None:
                nonlocal status_read_unavailable
                try:
                    values = self.dbg(
                        "read", objectName="status.message", properties=["text"]).get("values", {})
                    return str(values.get("text", ""))
                except Exception as exc:
                    if not status_read_unavailable:
                        self.gap("read post-release status/error text",
                                 f"DebugBridge status.message.text unavailable: {exc}")
                        status_read_unavailable = True
                    return None
            require(visible_notes, "no existing long Pattern note is visible in the real Piano Roll for A02")
            _, move_target = max(visible_notes, key=lambda item: (item[0], item[1]["start"]))
            move_note = move_target["note"]
            move_note_id = str(move_note.get("id", ""))
            move_start = qn(move_note.get("start"))
            move_x = keyboard_width + (move_start + qn(move_note.get("length")) / 2.0 -
                                       piano_start) * ppq
            move_y = ruler_height + (top_pitch - int(move_note.get("pitch", 0)) + 0.5) * note_height
            move_end_x = move_x + 0.25 * ppq
            move_expected_start = move_start + 0.25
            move_ok = False
            self.record("a02_fractional_note_move_target", {
                "branch": self.a02_branch, "pattern_id": pattern_id, "note_id": move_note_id,
                "start_before_quarter_notes": move_start,
                "start_expected_quarter_notes": move_expected_start,
                "snap_quarter_notes": 0.25, "canvas_bounds": piano_bounds,
                "real_drag_local_points": [
                    {"x": move_x, "y": move_y},
                    {"x": move_end_x, "y": move_y},
                ],
            })
            try:
                self.real_drag(
                    {"objectName": "pianoRollCanvas", "x": move_x, "y": move_y},
                    {"objectName": "pianoRollCanvas", "x": move_end_x, "y": move_y},
                    steps=5)
                self.capture("16-a02-after-fractional-note-drag")
                move_release_stats = self.dbg("stats")
                move_release_summary = self.sdk_summary(client, branch=self.a02_branch)
                move_release_selection = self.dbg(
                    "read", objectName="pianoRollCanvas", properties=["selectedIds"])
                move_release_status = read_status_after_release()
                self.record("a02_fractional_drag_post_release_diagnostics", {
                    "branch_head": move_release_summary.get("revision"),
                    "controller_project": move_release_stats.get("controller", {}).get("project", {}),
                    "engine": move_release_stats.get("engine", {}),
                    "selected_ids": move_release_selection.get("values", {}).get("selectedIds"),
                    "status_message_text": move_release_status,
                    "status_capture": str(self.out / "16-a02-after-fractional-note-drag.png"),
                })
                moved_pattern: dict[str, Any] = {}

                def fractional_move_committed() -> bool:
                    nonlocal moved_pattern
                    moved_pattern = client.inspect(
                        branch=self.a02_branch, object="pattern", id=pattern_id).get("data", {})
                    moved_note = next((item for item in moved_pattern.get("notes", [])
                                       if item.get("id") == move_note_id), None)
                    return bool(moved_note and
                                abs(qn(moved_note.get("start")) - move_expected_start) < 1e-9)

                self.wait_for("A02 GUI note move committed at a fractional beat",
                              fractional_move_committed, timeout=20)
                moved_project = self.sdk_project(client, branch=self.a02_branch)
                moved_refs = [item for item in moved_project.get("clips", [])
                              if item.get("pattern_id") == pattern_id]
                require(len(moved_refs) == 4,
                        f"shared fractional note move changed reference count to {len(moved_refs)}")
                move_head = self.sdk_summary(client, branch=self.a02_branch).get("revision")
                move_ok = True
                self.record("a02_fractional_beat_note_move_verified_by_sdk", {
                    "note_id": move_note_id, "start_before_quarter_notes": move_start,
                    "start_after_quarter_notes": move_expected_start,
                    "fractional_delta_quarter_notes": 0.25,
                    "same_pattern_reference_count": len(moved_refs),
                    "clip_ids": [item.get("id") for item in moved_refs],
                    "branch_head_after_move": move_head,
                })
            except Exception as exc:
                self.gap("A02 real fractional-beat note drag", exc)
                self.capture("16-a02-fractional-note-drag-not-committed")

            shared_pattern = client.inspect(
                branch=self.a02_branch, object="pattern", id=pattern_id).get("data", {})
            fallback_note_id: str | None = None
            if not move_ok:
                # Keep testing shared Pattern editing through the canvas's real double-click path.
                fallback_start = 90.25
                fallback_pitch = 80
                fallback_x = keyboard_width + (fallback_start - piano_start) * ppq
                fallback_y = ruler_height + (top_pitch - fallback_pitch + 0.5) * note_height
                old_ids = {str(item.get("id")) for item in shared_pattern.get("notes", [])}
                self.dbg("doubleClick", objectName="pianoRollCanvas",
                         x=fallback_x, y=fallback_y)
                fallback_capture = self.capture("17-a02-after-shared-note-double-click")
                fallback_stats = self.dbg("stats")
                fallback_summary = self.sdk_summary(client, branch=self.a02_branch)
                self.record("a02_shared_double_click_post_release_diagnostics", {
                    "branch_head": fallback_summary.get("revision"),
                    "controller_project": fallback_stats.get("controller", {}).get("project", {}),
                    "engine": fallback_stats.get("engine", {}),
                    "requested_start_quarter_notes": fallback_start,
                    "requested_pitch": fallback_pitch,
                    "status_message_text": read_status_after_release(),
                    "status_capture": fallback_capture.get("file"),
                })
                try:
                    def shared_note_created() -> bool:
                        nonlocal shared_pattern, fallback_note_id
                        shared_pattern = client.inspect(
                            branch=self.a02_branch, object="pattern", id=pattern_id).get("data", {})
                        found = next((item for item in shared_pattern.get("notes", [])
                                      if str(item.get("id")) not in old_ids and
                                      abs(qn(item.get("start")) - fallback_start) < 1e-9 and
                                      int(item.get("pitch", -1)) == fallback_pitch), None)
                        if found:
                            fallback_note_id = str(found.get("id"))
                        return found is not None

                    self.wait_for("shared Pattern note created by real Piano Roll double-click",
                                  shared_note_created, timeout=20)
                    fallback_project = self.sdk_project(client, branch=self.a02_branch)
                    fallback_refs = [item for item in fallback_project.get("clips", [])
                                     if item.get("pattern_id") == pattern_id]
                    if len(fallback_refs) != 4:
                        raise AssertionError(
                            f"shared double-click changed four-reference count to {len(fallback_refs)}")
                    fallback_head = self.sdk_summary(client, branch=self.a02_branch).get("revision")
                    self.record("a02_shared_note_created_and_verified_by_sdk", {
                        "pattern_id": pattern_id, "note_id": fallback_note_id,
                        "start_quarter_notes": fallback_start, "pitch": fallback_pitch,
                        "same_pattern_reference_count": len(fallback_refs),
                        "clip_ids": [item.get("id") for item in fallback_refs],
                        "branch_head_after_shared_edit": fallback_head,
                    })
                except Exception as exc:
                    self.gap("A02 shared Pattern double-click edit", exc)

            # A velocity lane is shared by notes at the same start; assert the actual Qt selection.
            clip_offset = qn(source_clip.get("start")) - qn(source_clip.get("source_offset"))
            groups: dict[float, list[dict[str, Any]]] = {}
            for note in shared_pattern.get("notes", []):
                groups.setdefault(qn(note.get("start")), []).append(note)
            group_options: list[tuple[float, list[dict[str, Any]], list[dict[str, Any]]]] = []
            for onset, notes in groups.items():
                if len(notes) < 2:
                    continue
                onset_x = keyboard_width + (clip_offset + onset - piano_start) * ppq
                min_visible_pitch = max(
                    0, math.ceil(top_pitch -
                                 (canvas_height - velocity_height - ruler_height) / max(1.0, note_height)))
                visible_group = [
                    note for note in notes
                    if min_visible_pitch <= int(note.get("pitch", -1)) <= top_pitch
                ]
                if keyboard_width <= onset_x < canvas_width and visible_group:
                    group_options.append((onset, notes, visible_group))
            if group_options:
                onset, velocity_group, visible_group = max(group_options, key=lambda item: item[0])
                velocity_target_note = sorted(
                    visible_group,
                    key=lambda item: (int(item.get("pitch", 0)), str(item.get("id", ""))))[0]
                ordered_visible = sorted(
                    visible_group,
                    key=lambda item: (int(item.get("pitch", 0)), str(item.get("id", ""))))
                target_slot = ordered_visible.index(velocity_target_note)
                target_note_id = str(velocity_target_note.get("id"))
                original_velocity = float(velocity_target_note.get("velocity", 0.0))
                velocity_group_ids = [str(item.get("id")) for item in velocity_group]
                velocity_before = {
                    str(item.get("id")): float(item.get("velocity", 0.0)) for item in velocity_group
                }
                requested_velocity = next(
                    value for value in (0.65, 0.35, 0.85, 0.15)
                    if all(abs(float(item.get("velocity", 0.0)) - value) > 1e-9
                           for item in velocity_group))
                base_velocity_x = keyboard_width + (clip_offset + onset - piano_start) * ppq
                first_velocity_center = base_velocity_x - (len(ordered_visible) - 1) * 6.0
                right_velocity_center = first_velocity_center + (len(ordered_visible) - 1) * 12.0
                velocity_shift = 0.0
                if keyboard_width <= base_velocity_x < canvas_width:
                    if first_velocity_center < keyboard_width + 4.5:
                        velocity_shift = keyboard_width + 4.5 - first_velocity_center
                    if right_velocity_center + velocity_shift > canvas_width - 4.5:
                        velocity_shift += canvas_width - 4.5 - (right_velocity_center + velocity_shift)
                raw_velocity_x = (base_velocity_x + (target_slot - (len(ordered_visible) - 1) / 2.0) * 12.0
                                  + velocity_shift)
                raw_velocity_y = canvas_height - requested_velocity * velocity_height
                canvas_origin_x = float(piano_bounds.get("x", 0.0))
                canvas_origin_y = float(piano_bounds.get("y", 0.0))
                # Reproduce DebugBridge.itemPoint's scene-space qRound and map its QPoint back to this canvas.
                qtest_window_x = int(canvas_origin_x + raw_velocity_x + 0.5)
                qtest_window_y = int(canvas_origin_y + raw_velocity_y + 0.5)
                event_local_x = qtest_window_x - canvas_origin_x
                event_local_y = qtest_window_y - canvas_origin_y
                actual_velocity = (canvas_height - event_local_y) / velocity_height
                self.record("a02_simultaneous_velocity_bar_target", {
                    "pattern_id": pattern_id, "simultaneous_start_quarter_notes": onset,
                    "notes_sharing_velocity_bar": [
                        {"id": item.get("id"), "pitch": item.get("pitch"),
                         "velocity_before": item.get("velocity")} for item in velocity_group],
                    "visible_note_ids": [item.get("id") for item in visible_group],
                    "target_note_id": velocity_target_note.get("id"),
                    "velocity_before": original_velocity,
                    "requested_normalized_value": requested_velocity,
                    "requested_canvas_local_point": {"x": raw_velocity_x, "y": raw_velocity_y},
                    "qtest_integer_window_point": {"x": qtest_window_x, "y": qtest_window_y},
                    "effective_canvas_local_point": {"x": event_local_x, "y": event_local_y},
                    "canvas_bounds": piano_bounds,
                    "velocity_lane_height_pixels": velocity_height,
                    "expected_normalized_value_from_integer_event": actual_velocity,
                })
                self.dbg("click", objectName="pianoRollCanvas",
                         x=raw_velocity_x, y=raw_velocity_y)
                velocity_capture = self.capture("18-a02-after-simultaneous-velocity-click")
                velocity_stats = self.dbg("stats")
                velocity_summary = self.sdk_summary(client, branch=self.a02_branch)
                selected_read = self.dbg(
                    "read", objectName="pianoRollCanvas", properties=["selectedIds"])
                selected_ids = selected_read.get("values", {}).get("selectedIds", [])
                if not isinstance(selected_ids, list):
                    selected_ids = []
                selected_note_id = str(selected_ids[0]) if len(selected_ids) == 1 else None
                selection_ok = selected_note_id == target_note_id
                self.record("a02_velocity_post_release_diagnostics", {
                    "branch_head": velocity_summary.get("revision"),
                    "controller_project": velocity_stats.get("controller", {}).get("project", {}),
                    "engine": velocity_stats.get("engine", {}),
                    "selected_ids": selected_ids,
                    "selected_note_is_requested_velocity_target": selection_ok,
                    "requested_target_note_id": target_note_id,
                    "status_message_text": read_status_after_release(),
                    "status_capture": velocity_capture.get("file"),
                })
                if not selection_ok:
                    self.gap("A02 selected note on simultaneous velocity bar",
                             f"Qt selected {selected_ids!r}; clicked stem belongs to {target_note_id!r}")
                edited_pattern: dict[str, Any] = {}

                def velocity_committed() -> bool:
                    nonlocal edited_pattern
                    edited_pattern = client.inspect(
                        branch=self.a02_branch, object="pattern", id=pattern_id).get("data", {})
                    return any(
                        str(item.get("id")) == target_note_id and
                        abs(float(item.get("velocity", -1.0)) - actual_velocity) < 1e-9
                        for item in edited_pattern.get("notes", []))

                try:
                    self.wait_for("GUI velocity lane edit committed to shared Pattern",
                                  velocity_committed, timeout=20)
                    updated = next(
                        item for item in edited_pattern.get("notes", [])
                        if str(item.get("id")) == target_note_id and
                        abs(float(item.get("velocity", -1.0)) - actual_velocity) < 1e-9)
                    selected_before_note = next(
                        item for item in velocity_group if str(item.get("id")) == target_note_id)
                    after_by_id = {
                        str(item.get("id")): float(item.get("velocity", -1.0))
                        for item in edited_pattern.get("notes", [])
                    }
                    changed_velocity_ids = [
                        note_id for note_id, before in velocity_before.items()
                        if abs(after_by_id.get(note_id, -1.0) - before) > 1e-9
                    ]
                    require(changed_velocity_ids == [target_note_id],
                            f"velocity edit changed {changed_velocity_ids!r}; only {target_note_id!r} should change")
                    velocity_project = self.sdk_project(client, branch=self.a02_branch)
                    velocity_refs = [item for item in velocity_project.get("clips", [])
                                     if item.get("pattern_id") == pattern_id]
                    if len(velocity_refs) != 4:
                        raise AssertionError(
                            f"GUI velocity edit changed shared reference count to {len(velocity_refs)}")
                    velocity_head = self.sdk_summary(client, branch=self.a02_branch).get("revision")
                    self.record("a02_gui_shared_velocity_edit_verified_by_sdk", {
                        "note_id": updated.get("id"),
                        "velocity_before_selected_note": selected_before_note.get("velocity"),
                        "velocity_after": updated.get("velocity"),
                        "same_pattern_reference_count": len(velocity_refs),
                        "clip_ids": [item.get("id") for item in velocity_refs],
                        "simultaneous_velocity_bar_note_ids": velocity_group_ids,
                        "selected_note_id": target_note_id,
                        "qtest_integer_window_point": {"x": qtest_window_x, "y": qtest_window_y},
                        "effective_canvas_local_point": {"x": event_local_x, "y": event_local_y},
                        "branch_head_after_velocity_edit": velocity_head,
                        "velocity_changed_note_ids": changed_velocity_ids,
                        "untouched_simultaneous_note_ids": [
                            note_id for note_id in velocity_group_ids if note_id != target_note_id],
                        "expected_normalized_value": actual_velocity,
                    })
                except Exception as exc:
                    self.gap("A02 shared Pattern velocity-lane edit", exc)
            else:
                self.gap("A02 simultaneous velocity bar",
                         "no visible Piano Roll notes shared a start/velocity bar")

            scope_before_copy = self.dbg(
                "read", objectName="pattern.scope", properties=["label", "checked"])
            if scope_before_copy.get("values", {}).get("label") != "共享乐句":
                self.gap("A02 return to shared scope before independent-copy test",
                         f"unexpected scope before independent edit: {scope_before_copy!r}")
            else:
                self.dbg("click", objectName="pattern.scope")
                try:
                    scope_copy = self.wait_for(
                        "GUI selected this-occurrence Pattern scope",
                        lambda: self.dbg("read", objectName="pattern.scope",
                                         properties=["label", "checked"]).get("values", {}).get("label")
                        == "仅改此处")
                    scope_copy = self.dbg(
                        "read", objectName="pattern.scope", properties=["label", "checked"]).get("values", {})
                    independent_start = 90.5
                    independent_pitch = 79
                    independent_x = keyboard_width + (independent_start - piano_start) * ppq
                    independent_y = (ruler_height +
                                     (top_pitch - independent_pitch + 0.5) * note_height)
                    before_independent = self.sdk_project(client, branch=self.a02_branch)
                    old_pattern_refs = [item for item in before_independent.get("clips", [])
                                        if item.get("pattern_id") == pattern_id]
                    if len(old_pattern_refs) != 4:
                        raise AssertionError(
                            f"expected four shared references before independent edit, got {len(old_pattern_refs)}")
                    self.dbg("doubleClick", objectName="pianoRollCanvas",
                             x=independent_x, y=independent_y)
                    independent_capture = self.capture("19-a02-after-independent-note-double-click")
                    independent_stats = self.dbg("stats")
                    independent_summary = self.sdk_summary(client, branch=self.a02_branch)
                    self.record("a02_independent_note_post_release_diagnostics", {
                        "branch_head": independent_summary.get("revision"),
                        "controller_project": independent_stats.get("controller", {}).get("project", {}),
                        "engine": independent_stats.get("engine", {}),
                        "scope": scope_copy,
                        "requested_start_quarter_notes": independent_start,
                        "requested_pitch": independent_pitch,
                        "status_message_text": read_status_after_release(),
                        "status_capture": independent_capture.get("file"),
                    })
                    independent_project: dict[str, Any] = {}

                    def independent_copy_committed() -> bool:
                        nonlocal independent_project
                        independent_project = self.sdk_project(client, branch=self.a02_branch)
                        clips_now = independent_project.get("clips", [])
                        selected_now = next((item for item in clips_now
                                             if item.get("id") == source_clip.get("id")), None)
                        source_refs = [item for item in clips_now
                                       if item.get("pattern_id") == pattern_id]
                        if (selected_now is None or selected_now.get("pattern_id") == pattern_id or
                                len(source_refs) != 3):
                            return False
                        copied_pattern = next(
                            (item for item in independent_project.get("patterns", [])
                             if item.get("id") == selected_now.get("pattern_id")), None)
                        copy_refs = [item for item in clips_now
                                     if item.get("pattern_id") == selected_now.get("pattern_id")]
                        if len(copy_refs) != 1:
                            return False
                        return bool(copied_pattern and any(
                            abs(qn(item.get("start")) - independent_start) < 1e-9 and
                            int(item.get("pitch", -1)) == independent_pitch
                            for item in copied_pattern.get("notes", [])))

                    self.wait_for("GUI independent edit changed only one shared Pattern occurrence",
                                  independent_copy_committed, timeout=20)
                    independent_head = self.sdk_summary(
                        client, branch=self.a02_branch).get("revision")
                    selected_copy = next(item for item in independent_project.get("clips", [])
                                         if item.get("id") == source_clip.get("id"))
                    source_refs_after_copy = [item for item in independent_project.get("clips", [])
                                              if item.get("pattern_id") == pattern_id]
                    self.record("a02_independent_edit_only_rebound_one_clip", {
                        "source_pattern_id": pattern_id,
                        "selected_clip_id": source_clip.get("id"),
                        "selected_clip_pattern_id": selected_copy.get("pattern_id"),
                        "other_shared_reference_count": len(source_refs_after_copy),
                        "independent_start_quarter_notes": independent_start,
                        "independent_pitch": independent_pitch,
                        "branch_head_before_undo": independent_head,
                    })
                    self.dbg("click", objectName="edit.undo")
                    undo_project: dict[str, Any] = {}

                    def independent_undo_restored_shared_refs() -> bool:
                        nonlocal undo_project
                        undo_project = self.sdk_project(client, branch=self.a02_branch)
                        clips_now = undo_project.get("clips", [])
                        source_refs = [item for item in clips_now
                                       if item.get("pattern_id") == pattern_id]
                        return len(clips_now) >= 4 and len(source_refs) == 4

                    self.wait_for("GUI Undo restored all four shared Pattern references",
                                  independent_undo_restored_shared_refs, timeout=20)
                    undo_summary = self.sdk_summary(client, branch=self.a02_branch)
                    require(undo_summary.get("revision") != independent_head,
                            "GUI Undo did not create a post-independent-edit revision")
                    restored_pattern = next(
                        item for item in undo_project.get("patterns", [])
                        if item.get("id") == pattern_id)
                    independent_note_in_source = any(
                        abs(qn(item.get("start")) - independent_start) < 1e-9 and
                        int(item.get("pitch", -1)) == independent_pitch
                        for item in restored_pattern.get("notes", []))
                    require(not independent_note_in_source,
                            "Undo left the independent-only note in the shared source Pattern")
                    scope_after_undo = self.dbg(
                        "read", objectName="pattern.scope", properties=["label", "checked"])
                    require(scope_after_undo.get("values", {}).get("label") == "共享乐句",
                            f"GUI undo did not restore shared Pattern scope: {scope_after_undo!r}")
                    self.record("a02_gui_undo_restored_four_shared_pattern_references", {
                        "branch_head_before_undo": independent_head,
                        "branch_head_after_undo": undo_summary.get("revision"),
                        "source_pattern_id": pattern_id,
                        "shared_reference_count_after_undo": 4,
                        "clip_ids_after_undo": [
                            item.get("id") for item in undo_project.get("clips", [])
                            if item.get("pattern_id") == pattern_id],
                        "pattern_scope_after_undo": scope_after_undo.get("values"),
                        "independent_note_present_in_source_pattern": independent_note_in_source,
                    })
                    self.capture("20-a02-independent-edit-undo-four-shared-references")
                except Exception as exc:
                    self.gap("A02 independent-only edit and Undo restoring four references", exc)

            # Restore Main through the real collaboration switch control.
            self.open_collaboration()
            self.select_branch_control("main", action="switch")
            self.wait_for("GUI returned to main branch", lambda: (
                self.stats().get("project", {}).get("branchName") == "main"))
            self.close_collaboration()
            self.record("a02_returned_gui_to_main", {"branch": "main"})
        finally:
            client.close()

    def restore_main_if_needed(self) -> None:
        try:
            current = self.stats().get("project", {}).get("branchName")
            if current in (None, "", "main") or not self.a02_branch:
                return
            self.open_collaboration()
            self.select_branch_control("main", action="switch")
            self.wait_for("restore main branch", lambda: (
                self.stats().get("project", {}).get("branchName") == "main"), timeout=10)
            self.close_collaboration()
        except Exception as error:
            self.evidence.setdefault("recovery_errors", []).append(f"could not restore main branch: {error}")
            self.flush()

    def close(self) -> None:
        if self.client is not None:
            try:
                self.client.close()
            except Exception:
                pass
            self.client = None
        if self.bridge is not None:
            try:
                self.bridge.close()
            except Exception:
                pass
            self.bridge = None
        if self.proc is not None and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
                self.proc.wait(timeout=8)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
        socket_teardown: list[dict[str, Any]] = []
        cleanup_errors: list[str] = []
        for path in (self.debug_socket, self.gateway_socket):
            try:
                info = path.lstat()
            except FileNotFoundError:
                socket_teardown.append({"path": str(path), "absent_after_shutdown": True})
                continue
            if not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.getuid():
                cleanup_errors.append(f"refusing to remove non-owned/non-socket path after shutdown: {path}")
                continue
            try:
                path.unlink()
                socket_teardown.append({"path": str(path), "leftover_socket_removed": True})
            except OSError as error:
                cleanup_errors.append(f"could not unlink private socket {path}: {error}")
        self.evidence["socket_teardown"] = socket_teardown
        self.evidence["pipewire_teardown"] = "tests/pipewire/run-private.sh EXIT trap"
        if cleanup_errors:
            self.evidence["cleanup_errors"] = cleanup_errors
            self.evidence["status"] = "failed_cleanup"
        else:
            self.evidence["sockets_absent_after_cleanup"] = True
        self.log_file.close()
        try:
            self.socket_runtime.cleanup()
            self.evidence["private_socket_runtime_removed"] = True
        except Exception as error:
            cleanup_errors.append(f"could not remove private socket runtime: {error}")
            self.evidence["private_socket_runtime_removed"] = False
        if cleanup_errors:
            self.evidence["cleanup_errors"] = cleanup_errors
            self.evidence["status"] = "failed_cleanup"
        self.evidence["finished_utc"] = datetime.now(timezone.utc).isoformat()
        self.evidence["desktop_returncode"] = self.proc.returncode if self.proc is not None else None
        self.evidence["log"] = str(self.log_path)
        self.flush()

    def resize_private_qhd_window(
        self, label: str, context_reader: Callable[[], dict[str, Any]]
    ) -> dict[str, Any] | None:
        screen_width = int(self.xvfb_screen.split("x", 1)[0])
        if screen_width < 2000:
            return None
        require(self.proc is not None and self.proc.poll() is None,
                "QHD resize needs the launched desktop process")

        def process_parent(pid: int) -> int | None:
            try:
                stat_text = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
                fields = stat_text[stat_text.rfind(")") + 1:].split()
                return int(fields[1]) if len(fields) > 1 else None
            except (OSError, ValueError):
                return None

        def belongs_to_launched_job(pid: int) -> bool:
            current = pid
            visited: set[int] = set()
            while current > 1 and current not in visited:
                if current == self.proc.pid:
                    return True
                visited.add(current)
                parent = process_parent(current)
                if parent is None:
                    return False
                current = parent
            return False

        if self.private_app_window is None:
            app_processes: list[int] = []
            for proc_entry in Path("/proc").iterdir():
                if not proc_entry.name.isdigit():
                    continue
                try:
                    args = [part.decode("utf-8", errors="replace")
                            for part in (proc_entry / "cmdline").read_bytes().split(b"\0") if part]
                except (OSError, PermissionError):
                    continue
                pid = int(proc_entry.name)
                if (args and args[0] == str(BINARY) and str(self.debug_socket) in args
                        and belongs_to_launched_job(pid)):
                    app_processes.append(pid)
            require(len(app_processes) == 1,
                    f"expected one launched desktop PID below {self.proc.pid}, found {app_processes!r}")
            app_pid = app_processes[0]
            app_environment: dict[str, str] = {}
            for entry in Path(f"/proc/{app_pid}/environ").read_bytes().split(b"\0"):
                key, separator, value = entry.partition(b"=")
                if separator and key in {b"DISPLAY", b"XAUTHORITY"}:
                    app_environment[key.decode()] = value.decode(errors="replace")
            require(app_environment.get("DISPLAY", "").startswith(":"),
                    "launched desktop did not expose its private Xvfb DISPLAY")
            require(app_environment.get("XAUTHORITY"),
                    "launched desktop did not expose its private Xauthority")
            xdotool_path = shutil.which("xdotool")
            require(xdotool_path is not None, "QHD same-window resize requires xdotool")
            x11_env = {
                "PATH": os.environ.get("PATH", os.defpath),
                "DISPLAY": app_environment["DISPLAY"],
                "XAUTHORITY": app_environment["XAUTHORITY"],
                "LC_ALL": "C",
            }

            def x11(*args: str) -> str:
                result = subprocess.run(
                    [xdotool_path, *args], env=x11_env, text=True,
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10,
                )
                require(result.returncode == 0,
                        f"private X11 command failed ({args!r}): {result.stderr.strip()}")
                return result.stdout

            window_ids = [item.strip() for item in
                          x11("search", "--onlyvisible", "--pid", str(app_pid)).splitlines()
                          if item.strip().isdigit()]
            owned_windows: list[tuple[int, dict[str, int]]] = []
            for window_id in window_ids:
                if x11("getwindowpid", window_id).strip() != str(app_pid):
                    continue
                geometry: dict[str, int] = {}
                for line in x11("getwindowgeometry", "--shell", window_id).splitlines():
                    key, separator, value = line.partition("=")
                    if separator and key in {"X", "Y", "WIDTH", "HEIGHT"}:
                        geometry[key.lower()] = int(value)
                if {"x", "y", "width", "height"} <= geometry.keys():
                    owned_windows.append((int(window_id), geometry))
            require(owned_windows,
                    f"no visible X11 window on {app_environment['DISPLAY']} was owned by launched PID {app_pid}")
            window_id, _ = max(owned_windows, key=lambda item: item[1]["width"] * item[1]["height"])
            self.private_app_window = {
                "pid": app_pid, "window_id": window_id, "display": app_environment["DISPLAY"],
                "x11_env": x11_env, "xdotool": xdotool_path,
            }
        window = self.private_app_window
        app_pid = int(window["pid"])
        window_id = str(window["window_id"])
        require(belongs_to_launched_job(app_pid),
                f"cached desktop PID {app_pid} is no longer below launched job {self.proc.pid}")

        def x11(*args: str) -> str:
            result = subprocess.run(
                [window["xdotool"], *args], env=window["x11_env"], text=True,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10,
            )
            require(result.returncode == 0,
                    f"private X11 command failed ({args!r}): {result.stderr.strip()}")
            return result.stdout

        require(x11("getwindowpid", window_id).strip() == str(app_pid),
                f"refusing to resize a window not owned by launched PID {app_pid}")

        def geometry() -> dict[str, int]:
            values: dict[str, int] = {}
            for line in x11("getwindowgeometry", "--shell", window_id).splitlines():
                key, separator, value = line.partition("=")
                if separator and key in {"X", "Y", "WIDTH", "HEIGHT"}:
                    values[key.lower()] = int(value)
            require({"x", "y", "width", "height"} <= values.keys(),
                    f"private app window geometry is incomplete: {values!r}")
            return values

        def surface_bounds() -> dict[str, Any]:
            result = self.dbg("bounds", objectName="surface").get("bounds", {})
            require(isinstance(result, dict) and float(result.get("width", 0)) > 0,
                    f"surface bounds unavailable during {label}: {result!r}")
            return result

        initial_geometry = geometry()
        initial_surface = surface_bounds()
        initial_surface_width = float(initial_surface["width"])
        require(initial_geometry["width"] >= 2000 and initial_surface_width >= 1320,
                f"QHD window did not start above the 1320 layout breakpoint: "
                f"{initial_geometry!r}, {initial_surface!r}")
        baseline_context = context_reader()
        narrow_width = 1180
        require(1024 <= narrow_width < 1320 and narrow_width != initial_geometry["width"],
                "narrow resize width must cross the Main.qml wide-layout breakpoint")
        x11("windowsize", "--sync", window_id, str(narrow_width), str(initial_geometry["height"]))

        def wait_for_width(width: int) -> dict[str, int] | None:
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if self.proc is None or self.proc.poll() is not None:
                    raise RuntimeError("desktop exited during private Xvfb window resize")
                current = geometry()
                if current["width"] == width:
                    return current
                time.sleep(0.05)
            return None

        narrow_geometry = wait_for_width(narrow_width)
        require(narrow_geometry is not None and narrow_geometry["width"] != initial_geometry["width"],
                f"launched window width did not actually change: {initial_geometry!r} -> {narrow_geometry!r}")
        narrow_surface = surface_bounds()
        narrow_surface_width = float(narrow_surface["width"])
        require(1024 <= narrow_surface_width < 1320,
                f"surface did not cross into the narrow layout at {narrow_width}px: {narrow_surface!r}")
        narrow_context = context_reader()
        require(narrow_context == baseline_context,
                f"{label}: project/device/workspace context changed at narrow width: "
                f"{baseline_context!r} -> {narrow_context!r}")

        x11("windowsize", "--sync", window_id,
            str(initial_geometry["width"]), str(initial_geometry["height"]))
        restored_geometry = wait_for_width(initial_geometry["width"])
        require(restored_geometry is not None and restored_geometry["width"] == initial_geometry["width"],
                f"launched window width did not restore: {initial_geometry!r} -> {restored_geometry!r}")
        restored_surface = surface_bounds()
        require(abs(float(restored_surface["width"]) - initial_surface_width) < 1.0,
                f"{label}: surface width did not restore: {initial_surface!r} -> {restored_surface!r}")
        restored_context = context_reader()
        require(restored_context == baseline_context,
                f"{label}: context changed while restoring QHD width: "
                f"{baseline_context!r} -> {restored_context!r}")
        return {
            "label": label, "pid": app_pid, "window_id": window_id,
            "private_display": window["display"], "window_owner_verified": True,
            "initial_geometry": initial_geometry, "narrow_geometry": narrow_geometry,
            "restored_geometry": restored_geometry, "actual_width_changed": True,
            "layout_breakpoint": 1320, "narrow_surface": narrow_surface,
            "restored_surface": restored_surface, "context_before": baseline_context,
            "context_while_narrow": narrow_context, "context_after_restore": restored_context,
            "project_and_ui_context_unchanged": True,
        }

    def responsive_panel_state(self) -> None:
        require(self.client is not None, "responsive panel check needs the private SDK client")
        client = self.client
        screen_width, screen_height, _ = map(int, self.xvfb_screen.split("x"))
        require(screen_height >= 640, f"Xvfb screen is too short for desktop layout testing: {self.xvfb_screen}")
        surface = self.dbg("bounds", objectName="surface").get("bounds", {})
        surface_width = float(surface.get("width", 0))
        require(surface_width >= 1024, f"desktop surface is narrower than its minimum: {surface!r}")
        if screen_width < 1600:
            require(surface_width < 1600, f"narrow Xvfb did not produce a narrow desktop: {surface!r}")
        else:
            require(surface_width >= 2000, f"QHD Xvfb did not produce a QHD desktop: {surface!r}")
        qhd_resize_results: list[dict[str, Any]] = []

        def responsive_project_context() -> dict[str, Any]:
            state = self.stats().get("project", {})
            return {key: state.get(key) for key in ("projectName", "revisionId", "branchName")}

        def checked_control(object_name: str) -> Any:
            return self.dbg("read", objectName=object_name, properties=["checked"]).get(
                "values", {}).get("checked")

        project = self.sdk_project(client, branch="main")
        initial_project_state = self.stats().get("project", {})
        initial_project_name = initial_project_state.get("projectName")
        initial_revision_id = initial_project_state.get("revisionId")
        initial_device_ids = {str(device.get("id")) for device in project.get("devices", [])}
        synth_devices = [device for device in project.get("devices", [])
                         if device.get("kind") == "synth"]
        require(len(synth_devices) >= 2, "demo fixture needs two synths to test device-context reset")
        synth_device = synth_devices[0]
        synth_track = next(
            track for track in project.get("tracks", [])
            if synth_device.get("id") in track.get("device_ids", []))
        second_synth = next(device for device in synth_devices if device.get("id") != synth_device.get("id"))
        second_synth_track = next(
            track for track in project.get("tracks", [])
            if second_synth.get("id") in track.get("device_ids", []))
        require(second_synth_track.get("id") != synth_track.get("id"),
                "demo fixture needs distinct synth tracks for context-reset checks")
        self.record("responsive_private_xvfb_surface", {
            "screen": self.xvfb_screen, "surface_bounds": surface,
            "private_home": str(self.private), "existing_project_touched": False,
        })

        # Install the bundled kit through the standard project-menu UI so its
        # service-result path selects and reveals the new drum track.
        self.dbg("click", objectName="project.menu")
        self.dbg("click", objectName="project.kit")
        self.dbg("click", objectName="source.submit")

        def bundled_kit() -> tuple[dict[str, Any], dict[str, Any], dict[str, Any]] | None:
            current = self.sdk_project(client, branch="main")
            for device in current.get("devices", []):
                if (device.get("id") in initial_device_ids or device.get("kind") not in {"sampler", "drums"}
                        or not device.get("pads")):
                    continue
                owner = next((track for track in current.get("tracks", [])
                              if device.get("id") in track.get("device_ids", [])), None)
                if owner:
                    return current, device, owner
            return None

        kit = self.wait_for("bundled drum kit with mapped pads", bundled_kit, timeout=30)
        kit_project, kit_device, kit_track = kit
        kit_pads = kit_device.get("pads", [])
        require(len(kit_pads) >= 2, f"bundled kit needs at least two pads to test selection: {kit_device!r}")
        track_rows = sorted(
            kit_project.get("tracks", []),
            key=lambda track: (int(track.get("order", 0)), str(track.get("id", ""))),
        )
        track_row_index = {track.get("id"): index for index, track in enumerate(track_rows)}

        def focus_track(current_id: str, target_id: str) -> None:
            current_index = track_row_index[current_id]
            target_index = track_row_index[target_id]
            step = 1 if target_index > current_index else -1
            key = "Down" if step > 0 else "Up"
            while current_index != target_index:
                current_id = str(track_rows[current_index].get("id"))
                self.dbg("key", objectName="track:" + current_id, key=key)
                current_index += step
            self.dbg("click", objectName="track:" + target_id)

        def sample_owner_ready() -> bool:
            values = self.dbg(
                "read", objectName="sample.panel", properties=["owner", "selectedId", "page", "tab"]
            ).get("values", {})
            return (values.get("owner") == kit_device.get("id") and
                    values.get("selectedId") == kit_pads[0].get("id"))

        self.wait_for("sampler panel on the bundled kit track", sample_owner_ready)
        selected_pad_id = str(kit_pads[1].get("id"))
        self.dbg("click", objectName="sample.pad:" + selected_pad_id)
        self.dbg("click", objectName="sample.tab.2")

        def sampler_selection_ready() -> dict[str, Any] | None:
            values = self.dbg(
                "read", objectName="sample.panel", properties=["selectedId", "page", "tab"]
            ).get("values", {})
            return values if values.get("selectedId") == selected_pad_id and values.get("tab") == 2 else None

        sampler_before_hide = self.wait_for("sampler pad and mapping-tab selection", sampler_selection_ready)
        self.dbg("click", objectName="dock.delivery")

        def sample_hidden() -> bool:
            return self.dbg("bounds", objectName="sample.panel").get("visible") is False

        self.wait_for("sampler panel hidden by dock switch", sample_hidden)
        sampler_hidden_enabled = self.dbg(
            "read", objectName="sample.panel", properties=["enabled"]
        ).get("values", {}).get("enabled")
        require(sampler_hidden_enabled is False,
                f"hidden sampler shortcuts remained enabled: {sampler_hidden_enabled!r}")
        self.dbg("click", objectName="workspace.rack")

        def sampler_restored() -> dict[str, Any] | None:
            if self.dbg("bounds", objectName="sample.panel").get("visible") is not True:
                return None
            values = self.dbg(
                "read", objectName="sample.panel", properties=["selectedId", "page", "tab"]
            ).get("values", {})
            return values if values.get("selectedId") == selected_pad_id and values.get("tab") == 2 else None

        sampler_after_hide = self.wait_for("sampler state restored after workspace change", sampler_restored)
        def sampler_resize_context() -> dict[str, Any]:
            return {
                "project": responsive_project_context(),
                "workspace_rack": checked_control("workspace.rack"),
                "sampler": self.dbg(
                    "read", objectName="sample.panel",
                    properties=["owner", "selectedId", "page", "tab"]
                ).get("values", {}),
            }

        sampler_qhd_resize = self.resize_private_qhd_window(
            "sampler selection", sampler_resize_context)
        if sampler_qhd_resize:
            qhd_resize_results.append(sampler_qhd_resize)
            sampler_after_qhd_resize = self.wait_for(
                "sampler pad and tab retained after QHD width round trip", sampler_restored)
        else:
            sampler_after_qhd_resize = sampler_before_hide
        require(sampler_after_qhd_resize.get("selectedId") == selected_pad_id and
                sampler_after_qhd_resize.get("tab") == 2,
                f"sampler pad/tab did not survive the QHD width round trip: "
                f"{sampler_after_qhd_resize!r}")

        # The selected pad/tab are local UI state, but another device must not
        # inherit them when the Loader replaces the SamplerPanel.
        focus_track(str(kit_track.get("id")), str(synth_track.get("id")))
        synth_chain_object = "chain.device:" + str(synth_device.get("id"))
        self.wait_for("synth chain item visible", lambda: (
            self.dbg("bounds", objectName=synth_chain_object).get("visible") is True))
        self.dbg("click", objectName=synth_chain_object)
        self.wait_for("synth panel visible", lambda: (
            self.dbg("bounds", objectName="synth.panel").get("visible") is True))
        self.dbg("click", objectName="synth.tab.matrix")

        def synth_matrix_ready() -> dict[str, Any] | None:
            values = self.dbg(
                "read", objectName="synth.panel",
                properties=["page", "source", "destination", "deviceId"]
            ).get("values", {})
            return values if values.get("page") == 4 else None

        self.wait_for("synth matrix page selected", synth_matrix_ready)
        # Choose an actual non-default pair through the matrix filter and cell
        # controls; this changes panel selection only, not project parameters.
        synth_matrix_source = "lfo1"
        synth_matrix_destination = "oscillator2_level"
        self.dbg("click", objectName="synth.matrix.source.2")
        self.dbg("click", objectName="synth.matrix.destination.4")
        self.dbg("click", objectName="synth.matrix.mod_lfo1_oscillator2_level")

        def synth_matrix_selection_ready() -> dict[str, Any] | None:
            values = self.dbg(
                "read", objectName="synth.panel",
                properties=["page", "source", "destination", "deviceId"]
            ).get("values", {})
            return (values if values.get("page") == 4 and
                    values.get("source") == synth_matrix_source and
                    values.get("destination") == synth_matrix_destination and
                    values.get("deviceId") == synth_device.get("id") else None)

        synth_before_hide = self.wait_for(
            "non-default Synth matrix source and target selected",
            synth_matrix_selection_ready)

        def synth_resize_context() -> dict[str, Any]:
            return {
                "project": responsive_project_context(),
                "workspace_rack": checked_control("workspace.rack"),
                "synth": self.dbg(
                    "read", objectName="synth.panel",
                    properties=["page", "source", "destination", "deviceId"]
                ).get("values", {}),
            }

        synth_qhd_resize = self.resize_private_qhd_window(
            "Synth matrix selection", synth_resize_context)
        if synth_qhd_resize:
            qhd_resize_results.append(synth_qhd_resize)
            synth_after_qhd_resize = self.wait_for(
                "non-default Synth matrix selection retained after QHD width round trip",
                synth_matrix_selection_ready)
        else:
            synth_after_qhd_resize = synth_before_hide
        self.dbg("click", objectName="dock.delivery")
        self.wait_for("synth panel hidden by dock switch", lambda: (
            self.dbg("bounds", objectName="synth.panel").get("visible") is False))
        synth_hidden_enabled = self.dbg(
            "read", objectName="synth.panel", properties=["enabled"]
        ).get("values", {}).get("enabled")
        require(synth_hidden_enabled is False,
                f"hidden synth shortcuts remained enabled: {synth_hidden_enabled!r}")
        synth_hidden_state = self.dbg(
            "read", objectName="synth.panel",
            properties=["page", "source", "destination", "deviceId"]
        ).get("values", {})
        self.dbg("click", objectName="workspace.rack")
        synth_after_hide = self.wait_for(
            "synth matrix state restored after workspace change", synth_matrix_selection_ready)
        require(synth_hidden_state.get("page") == 4 and
                synth_hidden_state.get("source") == synth_matrix_source and
                synth_hidden_state.get("destination") == synth_matrix_destination,
                f"hidden synth matrix selection changed while disabled: {synth_hidden_state!r}")
        second_synth_chain_object = "chain.device:" + str(second_synth.get("id"))
        focus_track(str(synth_track.get("id")), str(second_synth_track.get("id")))
        self.wait_for("second synth chain item visible", lambda: (
            self.dbg("bounds", objectName=second_synth_chain_object).get("visible") is True))
        self.dbg("click", objectName=second_synth_chain_object)

        def synth_default_page() -> dict[str, Any] | None:
            values = self.dbg("read", objectName="synth.panel", properties=["page"]).get("values", {})
            return values if values.get("page") == 0 else None

        synth_after_device_change = self.wait_for("new synth device reset to its first page", synth_default_page)
        focus_track(str(second_synth_track.get("id")), str(kit_track.get("id")))

        def sampler_default_selection() -> dict[str, Any] | None:
            values = self.dbg(
                "read", objectName="sample.panel", properties=["selectedId", "page", "tab"]
            ).get("values", {})
            return values if values.get("selectedId") == kit_pads[0].get("id") and values.get("tab") == 0 else None

        sampler_after_device_change = self.wait_for(
            "new sampler device reset to its default pad and tab", sampler_default_selection)
        focus_track(str(kit_track.get("id")), str(synth_track.get("id")))
        self.dbg("click", objectName=synth_chain_object)

        self.dbg("click", objectName="dock.automation")
        self.wait_for("automation editor visible", lambda: (
            self.dbg("bounds", objectName="automationPanel").get("visible") is True))
        self.dbg("click", objectName="automation.create")

        def automation_created() -> dict[str, Any] | None:
            values = self.dbg(
                "read", objectName="automationPanel",
                properties=["selectedAutomationId", "selectedPointAt", "canEdit"]
            ).get("values", {})
            return values if values.get("selectedAutomationId") and values.get("canEdit") is True else None

        automation_before_hide = self.wait_for("new automation curve selected", automation_created, timeout=20)
        self.dbg("click", objectName="automation.addPoint")

        def automation_point_selected() -> dict[str, Any] | None:
            values = self.dbg(
                "read", objectName="automationPanel",
                properties=[
                    "selectedAutomationId", "selectedPointAt", "trackId", "deviceId", "canEdit"
                ]
            ).get("values", {})
            point = values.get("selectedPointAt", -1)
            return (values if values.get("selectedAutomationId") and
                    isinstance(point, (int, float)) and point >= 0 else None)

        automation_before_hide = self.wait_for("automation point selected", automation_point_selected)

        def automation_resize_context() -> dict[str, Any]:
            return {
                "project": responsive_project_context(),
                "workspace_rack": checked_control("workspace.rack"),
                "dock_automation": checked_control("dock.automation"),
                "automation": self.dbg(
                    "read", objectName="automationPanel",
                    properties=[
                        "selectedAutomationId", "selectedPointAt", "trackId", "deviceId", "canEdit"
                    ]
                ).get("values", {}),
            }

        automation_qhd_resize = self.resize_private_qhd_window(
            "automation point selection", automation_resize_context)
        if automation_qhd_resize:
            qhd_resize_results.append(automation_qhd_resize)
            automation_after_qhd_resize = self.wait_for(
                "automation point retained after QHD width round trip", automation_point_selected)
        else:
            automation_after_qhd_resize = automation_before_hide
        require(automation_after_qhd_resize["selectedAutomationId"] ==
                automation_before_hide["selectedAutomationId"] and
                float(automation_after_qhd_resize["selectedPointAt"]) ==
                float(automation_before_hide["selectedPointAt"]),
                "automation point state changed during the QHD width round trip")
        self.dbg("click", objectName="dock.delivery")
        automation_hidden_enabled = self.dbg(
            "read", objectName="automationPanel", properties=["enabled"]
        ).get("values", {}).get("enabled")
        require(automation_hidden_enabled is False,
                f"hidden automation shortcuts remained enabled: {automation_hidden_enabled!r}")
        self.dbg("click", objectName="workspace.rack")
        self.dbg("click", objectName="dock.automation")
        automation_after_hide = self.wait_for(
            "automation curve and point restored after workspace change", automation_point_selected)
        require(automation_after_hide["selectedAutomationId"] ==
                automation_before_hide["selectedAutomationId"] and
                float(automation_after_hide["selectedPointAt"]) ==
                float(automation_before_hide["selectedPointAt"]),
                "automation state changed while the editor was hidden")

        # A different track/device and a new project are hard context boundaries.
        self.dbg("click", objectName="workspace.arrange")
        focus_track(str(synth_track.get("id")), str(second_synth_track.get("id")))

        def automation_context_cleared() -> bool:
            values = self.dbg(
                "read", objectName="automationPanel",
                properties=["selectedAutomationId", "selectedPointAt"]
            ).get("values", {})
            return not values.get("selectedAutomationId") and float(values.get("selectedPointAt", -1)) < 0

        self.wait_for("automation selection cleared on track/device change", automation_context_cleared)
        focus_track(str(second_synth_track.get("id")), str(synth_track.get("id")))
        self.dbg("click", objectName="workspace.rack")
        self.dbg("click", objectName=synth_chain_object)
        self.dbg("click", objectName="dock.automation")
        project_curve = self.wait_for(
            "existing project-bound curve restored after context change",
            automation_created, timeout=20)
        require(project_curve["selectedAutomationId"] ==
                automation_before_hide["selectedAutomationId"],
                "returning to the original track did not restore its existing automation curve")
        self.dbg("click", objectName="project.menu")
        self.dbg("click", objectName="project.new")
        self.dbg("click", objectName="confirm.continue")

        def project_context_snapshot() -> tuple[dict[str, Any], dict[str, Any]]:
            state = self.stats().get("project", {})
            values = self.dbg(
                "read", objectName="automationPanel",
                properties=["selectedAutomationId", "selectedPointAt", "trackId", "deviceId"]
            ).get("values", {})
            return state, values

        def new_project_cleared() -> bool:
            state, values = project_context_snapshot()
            project_changed = (state.get("projectName") != initial_project_name or
                               state.get("revisionId") != initial_revision_id)
            return (project_changed and not values.get("selectedAutomationId") and
                    values.get("trackId") != synth_track.get("id") and
                    not values.get("deviceId") and
                    float(values.get("selectedPointAt", -1)) < 0)

        try:
            self.wait_for("new project replaced stale automation state", new_project_cleared, timeout=25)
        except TimeoutError:
            state, values = project_context_snapshot()
            self.record("project_reset_failure_snapshot", {
                "project": state, "automation_panel": values,
            })
            raise
        self.record("responsive_local_panel_state_and_context_reset", {
            "screen": self.xvfb_screen, "surface_width": surface_width,
            "synth_after_device_change": synth_after_device_change,
            "sampler_after_device_change": sampler_after_device_change,
            "sampler_before_hide": sampler_before_hide, "sampler_after_hide": sampler_after_hide,
            "synth_before_hide": synth_before_hide, "synth_after_hide": synth_after_hide,
            "automation_before_hide": automation_before_hide,
            "automation_after_hide": automation_after_hide,
            "qhd_same_window_resize_round_trips": qhd_resize_results,
            "sampler_after_qhd_resize": sampler_after_qhd_resize,
            "synth_after_qhd_resize": synth_after_qhd_resize,
            "synth_matrix_non_default_pair": {
                "source": synth_matrix_source, "destination": synth_matrix_destination,
            },
            "automation_after_qhd_resize": automation_after_qhd_resize,
            "automation_before_project_reset": project_curve,
            "device_and_project_changes_clear_old_context": True,
            "hidden_sampler_enabled": sampler_hidden_enabled,
            "hidden_synth_enabled": synth_hidden_enabled,
            "hidden_automation_enabled": automation_hidden_enabled,
            "isolation": "Harness private HOME/XDG, xvfb-run, private PipeWire null sink",
        })

    def qhd_display_controls(self) -> None:
        def surface_values() -> dict[str, float]:
            values = self.dbg(
                "read", objectName="surface",
                properties=["textScale", "densityScale"]).get("values", {})
            require("textScale" in values and "densityScale" in values,
                    f"QHD surface controls did not expose textScale/densityScale: {values!r}")
            return {
                "textScale": float(values["textScale"]),
                "densityScale": float(values["densityScale"]),
            }

        def timeline_values() -> dict[str, float]:
            values = self.dbg(
                "read", objectName="timeline.arrange",
                properties=["textScale", "densityScale"]).get("values", {})
            require("textScale" in values and "densityScale" in values,
                    f"arrangement view omitted responsive display ratios: {values!r}")
            return {
                "textScale": float(values["textScale"]),
                "densityScale": float(values["densityScale"]),
            }

        def check_timeline_matches(surface: dict[str, float], label: str) -> dict[str, float]:
            timeline = timeline_values()
            require(all(abs(timeline[key] - surface[key]) < 1e-9
                        for key in ("textScale", "densityScale")),
                    f"{label}: surface and arrangement display ratios disagree: "
                    f"{surface!r} vs {timeline!r}")
            return timeline

        def menu_visible() -> bool:
            return self.dbg(
                "read", objectName="display.settings", properties=["checked"]
            ).get("values", {}).get("checked") is True

        def open_menu() -> None:
            if menu_visible():
                return
            self.dbg("click", objectName="display.settings")
            self.wait_for("QHD display settings menu opened", menu_visible)

        baseline = surface_values()
        baseline_timeline = check_timeline_matches(baseline, "QHD baseline")
        open_menu()
        self.capture("qhd-01-display-settings-menu")

        self.dbg("click", objectName="display.comfortable")
        comfortable = self.wait_for(
            "QHD comfortable density applied",
            lambda: (value if abs((value := surface_values())["densityScale"] - 1.18) < 1e-9
                     else None))
        comfortable_timeline = check_timeline_matches(comfortable, "comfortable density")
        self.capture("qhd-02-comfortable-density")
        open_menu()
        self.dbg("click", objectName="display.normal")
        normal = self.wait_for(
            "QHD normal density restored",
            lambda: (value if abs((value := surface_values())["densityScale"] - 1.0) < 1e-9
                     else None))
        normal_timeline = check_timeline_matches(normal, "normal density")
        self.capture("qhd-03-normal-density-restored")

        open_menu()
        self.dbg("click", objectName="display.compact")
        compact = self.wait_for(
            "QHD compact density applied",
            lambda: (value if abs((value := surface_values())["densityScale"] - 0.84) < 1e-9
                     else None))
        compact_timeline = check_timeline_matches(compact, "compact density")
        self.capture("qhd-04-compact-density")
        open_menu()
        self.dbg("click", objectName="display.normal")
        restored_density = self.wait_for(
            "QHD normal density restored after compact mode",
            lambda: (value if abs((value := surface_values())["densityScale"] - 1.0) < 1e-9
                     else None))
        restored_density_timeline = check_timeline_matches(
            restored_density, "normal density restored")
        self.capture("qhd-05-normal-density-after-compact")

        open_menu()
        self.dbg("click", objectName="display.plus")
        larger_text = self.wait_for(
            "QHD text scale increased by five percent",
            lambda: (value if abs((value := surface_values())["textScale"] -
                                  baseline["textScale"] - 0.05) < 1e-9 else None))
        larger_text_timeline = check_timeline_matches(larger_text, "font plus")
        self.capture("qhd-06-font-plus")
        open_menu()
        self.dbg("click", objectName="display.minus")
        restored_text = self.wait_for(
            "QHD text scale restored by minus button",
            lambda: (value if abs((value := surface_values())["textScale"] -
                                  baseline["textScale"]) < 1e-9 else None))
        restored_text_timeline = check_timeline_matches(restored_text, "font minus")
        self.capture("qhd-07-font-minus")

        open_menu()
        self.dbg("click", objectName="display.reset")
        reset = self.wait_for(
            "QHD display reset to 100 percent and normal density",
            lambda: (value if
                     abs((value := surface_values())["textScale"] - 1.0) < 1e-9 and
                     abs(value["densityScale"] - 1.0) < 1e-9 else None))
        reset_timeline = check_timeline_matches(reset, "display reset")
        self.capture("qhd-08-display-reset")
        if menu_visible():
            self.dbg("click", objectName="display.settings")
        self.record("qhd_display_density_and_text_controls", {
            "screen": self.xvfb_screen,
            "baseline": baseline, "baseline_timeline": baseline_timeline,
            "comfortable_density": comfortable, "comfortable_timeline": comfortable_timeline,
            "normal_density_restored": normal, "normal_timeline": normal_timeline,
            "compact_density": compact, "compact_timeline": compact_timeline,
            "normal_after_compact": restored_density,
            "normal_after_compact_timeline": restored_density_timeline,
            "font_plus_5_percent": larger_text, "font_plus_timeline": larger_text_timeline,
            "font_minus_restored": restored_text, "font_minus_timeline": restored_text_timeline,
            "reset_100_percent_normal": reset, "reset_timeline": reset_timeline,
            "input_method": "real DebugBridge QtTest clicks on named QML controls",
        })


    def run(self) -> int:
        outcome = 0
        responsive_only = os.environ.get("DIVISI_WORKFLOW_RESPONSIVE_ONLY") == "1"
        try:
            self.start_desktop()
            if responsive_only:
                self.responsive_panel_state()
                self.evidence["status"] = "passed"
            else:
                self.qhd_display_controls()
                self.core_workflow()
                a02_gaps_before = len(self.evidence["evidence_gaps"])
                try:
                    self.a02_shared_pattern()
                    self.evidence["a02_status"] = (
                        "passed" if len(self.evidence["evidence_gaps"]) == a02_gaps_before
                        else "failed_with_evidence_gap")
                except Exception as error:
                    self.gap("A02 shared Pattern through GUI + SDK", f"{error}\n{traceback.format_exc()}")
                    self.restore_main_if_needed()
                    outcome = 1
                if self.evidence.get("evidence_gaps"):
                    outcome = 1
                self.evidence["status"] = "passed" if outcome == 0 else "failed_with_evidence_gap"
        except Exception as error:
            self.evidence["status"] = "failed"
            self.evidence["failure"] = {"message": str(error), "traceback": traceback.format_exc()}
            if not responsive_only and self.evidence.get("a02_status") is None:
                self.evidence["evidence_gaps"].append({
                    "item": "A02 shared Pattern through GUI + SDK", "status": "NOT_RUN",
                    "reason": "core workflow failed before the A02 phase",
                })
            outcome = 1
        finally:
            self.close()
        if self.evidence.get("cleanup_errors"):
            outcome = 1
        print(f"Workflow status: {self.evidence['status']}")
        print(f"Evidence: {self.evidence_path}")
        print(f"Desktop log: {self.log_path}")
        if outcome:
            print("One or more acceptance steps failed or remain an explicit evidence gap; see evidence.json.", file=sys.stderr)
        return outcome


def main() -> int:
    harness = Harness()
    return harness.run()


if __name__ == "__main__":
    raise SystemExit(main())
