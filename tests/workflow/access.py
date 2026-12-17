#!/usr/bin/env python3
"""Isolated opt-in P2c A14 black-box access workflow.

Run only with the private QHD/Xvfb and PipeWire desktop fixture, never a live session.

The harness drives trusted grant controls with DebugBridge/QtTest and then uses
real SDK, CLI, and MCP clients against the UI-enabled AF_UNIX gateway. It never
reads or prints an issued credential, stores no screenshots, and keeps private
HOME/XDG and evidence under `DIVISI_TEST_OUTPUT_DIR`; socket paths use a short
private runtime. The approved render destination is a separate owner-only temporary
directory outside the project and private runtime, removed during cleanup.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import selectors
import signal
import shutil
import math
import stat
import threading
import subprocess
import sys
import tempfile
import time
import traceback
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable, Iterable, Mapping
sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

from acceptance import (
    BINARY as DEFAULT_BINARY, PIPEWIRE_RUNNER, Harness, require,
)  # noqa: E402
from divisi.sdk import DivisiClient, DivisiError, read_grant_file  # noqa: E402
from paths import OUTPUT_DIR  # noqa: E402

QHD = (2560, 1440)
DENIED_CODES = {"PERMISSION_DENIED", "METHOD_NOT_AVAILABLE", "CAPABILITY_MISSING",
                "INVALID_GRANT", "GRANT_REQUIRED", "-32601", -32601}
SAFE_SCRIPT = '''def generate(context):
    return [{"op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
             "value": 10000.0, "unit": "Hz"}]
'''


def resolve_workflow_binary() -> tuple[str, Path]:
    """Resolve an explicit absolute executable path without consulting PATH."""
    override = os.environ.get("DIVISI_WORKFLOW_BINARY")
    if override is None:
        binary_id = "default-build"
        candidate = DEFAULT_BINARY
    else:
        require(bool(override) and not any(ord(char) < 32 for char in override),
                "DIVISI_WORKFLOW_BINARY must be a clean absolute path")
        binary_id = "workflow-override"
        candidate = Path(override)
        require(candidate.is_absolute(),
                "DIVISI_WORKFLOW_BINARY must be absolute; PATH lookup is not supported")
    try:
        resolved = candidate.resolve(strict=False)
    except (OSError, RuntimeError, ValueError):
        raise AssertionError("workflow binary path could not be resolved") from None
    require(resolved.is_absolute(), "workflow binary path must resolve to an absolute path")
    return binary_id, resolved


def node_children(node: Mapping[str, Any]) -> Iterable[dict[str, Any]]:
    for item in node.get("children", []):
        if isinstance(item, dict):
            yield item
            yield from node_children(item)


def tree_nodes(tree: Mapping[str, Any]) -> list[dict[str, Any]]:
    root = tree.get("tree", {})
    return [root, *node_children(root)] if isinstance(root, dict) else []


def path_leaks(value: Any, *, media_context: bool = False) -> list[str]:
    """Find paths/inline payloads only inside media-shaped result objects."""
    failures: list[str] = []
    if isinstance(value, list):
        for child in value:
            failures.extend(path_leaks(child, media_context=media_context))
        return failures
    if not isinstance(value, dict):
        return failures
    mime = value.get("mime_type")
    is_media = media_context or isinstance(mime, str) and mime.startswith(("audio/", "image/"))
    for key, child in value.items():
        normalized = str(key).lower()
        child_media = is_media or normalized in {"media", "media_ref", "artifact", "artifacts"}
        if child_media and normalized in {"path", "uri", "local_path", "file_path"}:
            failures.append(normalized)
        if child_media and normalized in {"base64", "data_base64", "audio_base64", "image_base64"}:
            failures.append(normalized)
        failures.extend(path_leaks(child, media_context=child_media))
    return failures


def auth_error(error: BaseException) -> tuple[str | int | None, int | None]:
    if isinstance(error, DivisiError):
        return error.code, error.rpc_code
    return type(error).__name__, None


def require_denied(label: str, action: Callable[[], Any], *, allow_not_found: bool = False) -> dict[str, Any]:
    try:
        action()
    except (DivisiError, OSError) as error:
        code, rpc_code = auth_error(error)
        accepted = set(DENIED_CODES)
        if allow_not_found:
            accepted.update({"NOT_FOUND", "-32000", -32000})
        require(code in accepted or rpc_code in accepted,
                f"{label}: expected a scoped denial/unavailable response")
        return {"denied": True, "code": code, "rpc_code": rpc_code}
    raise AssertionError(f"{label}: unauthorized request unexpectedly succeeded")

def require_rejected(label: str, action: Callable[[], Any]) -> dict[str, Any]:
    """Check input-validation rejection where exact error code is provider-owned."""
    try:
        action()
    except (DivisiError, OSError, ValueError) as error:
        code, rpc_code = auth_error(error)
        require(code is not None or rpc_code is not None,
                f"{label}: invalid request failed without a structured rejection")
        return {"rejected": True, "code": code, "rpc_code": rpc_code}
    raise AssertionError(f"{label}: invalid request unexpectedly succeeded")


def assert_no_media_path(value: Any, label: str) -> None:
    require(not path_leaks(value), f"{label}: media result exposed a path or inline payload")

def assert_no_authority_or_path_fields(value: Any, label: str,
                                       private_paths: Iterable[Path] = ()) -> None:
    forbidden = {
        "path", "uri", "localpath", "filepath", "exportdirectory",
        "grant", "grantfile", "granttoken", "token", "authorization",
        "authority", "jobauthority", "jobrevocation", "hosthandle",
        "authorityhandle", "revocationhandle",
    }
    leaked_key = False
    if isinstance(value, dict):
        for key, child in value.items():
            normalized = re.sub(r"[^a-z0-9]", "", str(key).lower())
            leaked_key = leaked_key or normalized in forbidden
            if isinstance(child, (dict, list)):
                try:
                    assert_no_authority_or_path_fields(child, label, private_paths)
                except AssertionError:
                    leaked_key = True
    elif isinstance(value, list):
        for child in value:
            if isinstance(child, (dict, list)):
                try:
                    assert_no_authority_or_path_fields(child, label, private_paths)
                except AssertionError:
                    leaked_key = True
    serialized = json.dumps(value, ensure_ascii=False, default=str)
    leaked_private_path = any(str(path) and str(path) in serialized for path in private_paths)
    require(not leaked_key and not leaked_private_path,
            f"{label}: result exposed an authority, host handle, or local path")


def digest_json(value: Any) -> str:
    data = json.dumps(value, ensure_ascii=False, sort_keys=True,
                      separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(data).hexdigest()


def qn(value: Any) -> float:
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, dict):
        denominator = float(value.get("denominator", 1))
        return float(value.get("numerator", 0)) / denominator if denominator else 0.0
    return 0.0


class AccessHarness(Harness):
    """Reuse acceptance.py's wait/stats/DebugBridge real-Qt helpers safely."""

    def __init__(self, screen: str | None = None) -> None:
        stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        self.run_id = stamp + "-" + str(os.getpid())
        self.xvfb_screen = screen or os.environ.get("DIVISI_WORKFLOW_XVFB_SCREEN", "2560x1440x24")
        match = re.fullmatch(r"([0-9]+)x([0-9]+)x(?:16|24|32)", self.xvfb_screen)
        require(match is not None, "invalid Xvfb screen format")
        require(int(match.group(1)) >= QHD[0] and int(match.group(2)) >= QHD[1],
                "A14 requires at least a QHD 2560x1440 Xvfb screen")
        self.binary_id, self.binary_path = resolve_workflow_binary()
        job_scope_mode = os.environ.get("DIVISI_WORKFLOW_STRICT_JOB_SCOPES")
        require(job_scope_mode in {None, "0", "1"},
                "DIVISI_WORKFLOW_STRICT_JOB_SCOPES must be 0 or 1 when set")
        self.strict_job_scopes = job_scope_mode == "1"

        self.out = OUTPUT_DIR / "access-proof" / self.run_id
        self.out.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.private = self.out / "private"
        self.socket_runtime = tempfile.TemporaryDirectory(prefix="dv-a14-", dir="/tmp")
        self.socket_runtime_dir = Path(self.socket_runtime.name)
        self.approved_export_runtime = tempfile.TemporaryDirectory(
            prefix="divisi-a14-export-" + self.run_id + "-")
        self.approved_export_parent = Path(self.approved_export_runtime.name)
        require(self.approved_export_parent.is_absolute() and
                not self.approved_export_parent.is_relative_to(ROOT),
                "approved export fixture must be outside the project workspace")
        self.approved_export_dir = self.approved_export_parent / "approved-export"
        self.outside_export_dir = self.approved_export_parent / "outside"
        self.gateway_dir = self.socket_runtime_dir / "gateway"
        self.debug_socket = self.socket_runtime_dir / "debug.sock"
        self.gateway_socket = self.socket_runtime_dir / "not-started.sock"
        self.evidence_path = self.out / "evidence.json"
        self.log_path = self.out / "private-desktop-log-unlinked"
        self.log_file = tempfile.TemporaryFile(mode="w+b")  # never persisted
        self.proc: subprocess.Popen[bytes] | None = None
        self.bridge = None
        self.client: DivisiClient | None = None
        self.clients: list[DivisiClient] = []
        self.grant_files: list[Path] = []
        self.grants: dict[str, dict[str, Any]] = {}
        self.service_started = False
        self.phase = "preflight"
        self.reader_identity = "a14-reader-" + self.run_id.replace("-", "")[-12:]
        self.seed_identity = "a14-seed-" + self.run_id.replace("-", "")[-12:]
        self.worker_identity = "a14-worker-" + self.run_id.replace("-", "")[-12:]
        self.media_identity = "a14-media-" + self.run_id.replace("-", "")[-12:]
        self.candidate_branch = "a14-private-" + self.run_id.replace("-", "")[-12:]
        self.evidence: dict[str, Any] = {
            "harness": "tests/workflow/access.py",
            "suite": "P2c A14 QHD trusted-UI + SDK/CLI/MCP black-box",
            "run_id": self.run_id,
            "started_utc": datetime.now(timezone.utc).isoformat(),
            "binary": {"id": self.binary_id, "path": str(self.binary_path)},
            "job_scope_mode": "strict_full_preset" if self.strict_job_scopes else "portable_optional",
            "isolation": {
                "display": f"private Xvfb at least {QHD[0]}x{QHD[1]}",
                "qt": "xcb, QSG OpenGL, software Mesa, QT_QUICK_BACKEND unset",
                "pipewire": "tests/pipewire/run-private.sh private null sink; no physical device",
                "home_xdg": "unique owner-only directories; DIVISI_SOCKET/DIVISI_GRANT removed",
                "network": "AF_UNIX gateway only; no external service calls",
                "screenshots": "not captured; no grant UI or credential is recorded",
            },
            "steps": [],
            "optional_modes": [],
            "status": "running",
        }
        self.flush()

    def flush(self) -> None:
        super().flush()
        if self.evidence_path.exists():
            self.evidence_path.chmod(0o600)

    def start_desktop(self) -> None:
        require(self.binary_path.is_file() and os.access(self.binary_path, os.X_OK),
                "selected opt-in workflow binary is not an executable file")
        self.private.mkdir(mode=0o700, exist_ok=True)
        home = self.private / "home"
        xdg = self.private / "xdg"
        for folder in (home, xdg, xdg / "config", xdg / "data", xdg / "cache", xdg / "state",
                       self.gateway_dir, self.private / "grant-files"):
            folder.mkdir(mode=0o700, parents=True, exist_ok=True)
            folder.chmod(0o700)
        env = os.environ.copy()
        env.update({
            "QT_QPA_PLATFORM": "xcb",
            "QSG_RHI_BACKEND": "opengl",
            "LIBGL_ALWAYS_SOFTWARE": "1",
            "QT_SCALE_FACTOR": "1",
            "DIVISI_DEV_BRIDGE": "1",
            "PYTHONPATH": str(ROOT / "python"),
            "PYTHONDONTWRITEBYTECODE": "1",
            "HOME": str(home),
            "XDG_CONFIG_HOME": str(xdg / "config"),
            "XDG_DATA_HOME": str(xdg / "data"),
            "XDG_CACHE_HOME": str(xdg / "cache"),
            "XDG_STATE_HOME": str(xdg / "state"),
        })
        for key in ("QT_QUICK_BACKEND", "WAYLAND_DISPLAY", "DIVISI_SOCKET", "DIVISI_GRANT",
                    "PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR", "PIPEWIRE_CONFIG_PREFIX",
                    "PIPEWIRE_CONFIG_NAME", "Wl_DISPLAY"):
            env.pop(key, None)
        command = [
            str(PIPEWIRE_RUNNER), "env",
            f"HOME={home}", f"XDG_CONFIG_HOME={xdg / 'config'}",
            f"XDG_DATA_HOME={xdg / 'data'}", f"XDG_CACHE_HOME={xdg / 'cache'}",
            f"XDG_STATE_HOME={xdg / 'state'}",
            "xvfb-run", "-a", "-s", f"-screen 0 {self.xvfb_screen}",
            str(self.binary_path), "--demo", "--debug-socket", str(self.debug_socket),
        ]
        # Intentionally omit --socket: a gateway must be enabled in trusted UI.
        self.proc = subprocess.Popen(command, cwd=ROOT, env=env, stdout=self.log_file,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.bridge = self.connect_bridge(timeout=45)
        self.wait_for("private demo project ready", lambda: (
            state if (state := self.stats().get("project", {})).get("loading") is False
            and state.get("projectName") else None), timeout=60)
        self.record("private_qhd_desktop_ready", {
            "pid": self.proc.pid if self.proc else None,
            "qhd": True, "private_pipewire_null_graph": True,
            "software_mesa": True, "gateway_cli_socket_argument": False,
            "binary_id": self.binary_id, "binary_path": str(self.binary_path),
        })

    def read(self, name: str, *properties: str) -> dict[str, Any]:
        return self.dbg("read", objectName=name, properties=list(properties)).get("values", {})

    def safe_bounds(self, name: str) -> dict[str, Any] | None:
        try:
            return self.dbg("bounds", objectName=name)
        except RuntimeError:
            return None

    def policy_button_layout(self, policy: str) -> dict[str, Any]:
        """Measure the radio center against the actual clipped help viewport."""
        panel = self.safe_bounds("access.panel")
        guide = self.safe_bounds("access.guide")
        button = self.safe_bounds("access.policy." + policy)
        if panel is None or guide is None or button is None:
            return {"layout_available": False}
        panel_box = panel.get("bounds", {})
        guide_box = guide.get("bounds", {})
        button_box = button.get("bounds", {})
        x = float(button_box.get("x", -1))
        y = float(button_box.get("y", -1))
        width = float(button_box.get("width", 0))
        height = float(button_box.get("height", 0))
        center_x = x + width / 2
        center_y = y + height / 2
        guide_x = float(guide_box.get("x", -1))
        guide_y = float(guide_box.get("y", -1))
        guide_width = float(guide_box.get("width", 0))
        guide_height = float(guide_box.get("height", 0))
        panel_x = float(panel_box.get("x", -1))
        panel_y = float(panel_box.get("y", -1))
        panel_width = float(panel_box.get("width", 0))
        panel_height = float(panel_box.get("height", 0))
        return {
            "layout_available": True,
            "guide_visible": guide.get("visible") is True,
            "button_visible": button.get("visible") is True,
            "button_enabled": button.get("enabled") is True,
            "center_x": center_x,
            "center_y": center_y,
            "guide_y": guide_y,
            "center_inside_guide": (
                guide_x <= center_x <= guide_x + guide_width and
                guide_y <= center_y <= guide_y + guide_height
            ),
            "center_inside_panel": (
                panel_x <= center_x <= panel_x + panel_width and
                panel_y <= center_y <= panel_y + panel_height
            ),
        }

    def wait_policy_button_in_clip(self, policy: str) -> dict[str, Any]:
        for _ in range(36):
            self.dbg("waitFrame", timeoutMs=2000)
            layout = self.policy_button_layout(policy)
            if not layout.get("layout_available"):
                raise AssertionError("trusted policy control is missing from the visible help panel")
            if (layout.get("guide_visible") is True and layout.get("button_visible") is True and
                    layout.get("button_enabled") is True and
                    layout.get("center_inside_guide") is True and
                    layout.get("center_inside_panel") is True):
                return layout
            guide_y = float(layout.get("guide_y", 0.0))
            center_y = float(layout.get("center_y", guide_y))
            key = "Up" if center_y < guide_y else "Down"
            self.dbg("key", objectName="access.guide", key=key)
        raise AssertionError("trusted policy control center never entered the visible help clip")

    def click_ui(self, name: str, *, scroll: str | None = None, optional: bool = False) -> bool:
        """Click only named, enabled, on-screen QML controls using QtTest input."""
        last = None
        for _ in range(36 if scroll else 1):
            item = self.safe_bounds(name)
            last = item
            if item and item.get("visible") is True:
                box = item.get("bounds", {})
                screen_w, screen_h = (int(part) for part in self.xvfb_screen.split("x")[:2])
                onscreen = (float(box.get("x", -1)) >= 0 and float(box.get("y", -1)) >= 0 and
                            float(box.get("x", -1)) + float(box.get("width", 0)) <= screen_w and
                            float(box.get("y", -1)) + float(box.get("height", 0)) <= screen_h)
                if onscreen:
                    if item.get("enabled") is not True:
                        if optional:
                            return False
                        raise AssertionError(f"trusted UI control {name} is disabled")
                    self.dbg("click", objectName=name)
                    return True
            if not scroll:
                break
            try:
                self.dbg("key", objectName=scroll, key="Down")
            except RuntimeError:
                break
        if optional:
            return False
        raise AssertionError(f"trusted UI control is not available on screen: {name}")

    def set_text(self, name: str, value: str, *, scroll: str | None = None) -> None:
        require(self.click_ui(name, scroll=scroll), f"could not focus trusted UI field {name}")
        # TextInput is initially empty after the trusted panel's clear action.
        self.dbg("key", objectName=name, text=value)

    def access_event_indexes(self) -> list[int]:
        tree = self.dbg("tree", root="access.log", maxDepth=28)
        indexes: set[int] = set()
        for node in tree_nodes(tree):
            name = str(node.get("objectName", ""))
            match = re.fullmatch(r"access\.event:(\d+)", name)
            if match:
                indexes.add(int(match.group(1)))
        return sorted(indexes)

    def access_events(self) -> list[dict[str, Any]]:
        properties = (
            "clientIdentity", "method", "sourceMethod", "stage", "outcome",
            "audioDelivery", "imageDelivery", "heard", "hasAudio", "hasImage",
            "localFileRefs", "inlineMedia", "observe", "sharedMonitor",
            "metricsDelivered", "epoch",
        )
        string_properties = {
            "clientIdentity", "method", "sourceMethod", "stage", "outcome",
            "audioDelivery", "imageDelivery",
        }
        boolean_properties = {
            "heard", "hasAudio", "hasImage", "localFileRefs", "inlineMedia",
            "observe", "sharedMonitor", "metricsDelivered",
        }
        result: list[dict[str, Any]] = []
        for index in self.access_event_indexes():
            values = self.read(f"access.event:{index}", *properties)
            require(set(values) == set(properties),
                    "trusted activity projection exposed an unexpected field")
            require(all(name in values for name in properties),
                    "typed trusted activity properties are unavailable")
            require(all(isinstance(values.get(name), str) for name in string_properties),
                    "typed trusted activity strings have invalid values")
            require(all(type(values.get(name)) is bool for name in boolean_properties),
                    "typed trusted activity booleans have invalid values")
            require(isinstance(values.get("epoch"), (int, float)) and
                    not isinstance(values.get("epoch"), bool),
                    "typed trusted activity epoch has an invalid value")
            item = {**values, "_ui_index": index}
            assert_no_authority_or_path_fields(
                item, "trusted activity projection",
                (self.private, self.gateway_dir, self.approved_export_dir, self.outside_export_dir))
            result.append(item)
        return result

    def event_for(self, identity: str, method: str, *, source_method: str | None = None,
                  stage: str | None = None, timeout: float = 8.0) -> tuple[int, dict[str, Any]]:
        selected: tuple[int, dict[str, Any]] | None = None
        def poll() -> bool:
            nonlocal selected
            for index, event in enumerate(self.access_events()):
                if event.get("clientIdentity") != identity or event.get("method") != method:
                    continue
                if source_method is not None and event.get("sourceMethod") != source_method:
                    continue
                if stage is not None and event.get("stage") != stage:
                    continue
                selected = (int(event.get("_ui_index", index)), event)
            return selected is not None
        try:
            self.wait_for(f"safe activity row {method}", poll, timeout=timeout)
        except TimeoutError:
            safe_methods = {"analyze", "observe", "listen", "observation.get",
                            "observation.status", "media.chunk", "render", "execute",
                            "gateway.focus"}
            safe_stages = {"jobAccepted", "jobStatus", "resultDelivered",
                           "resultFailed", "cancelled"}
            row_indexes = self.access_event_indexes()
            events = self.access_events()
            observed = [
                {"method": event.get("method"),
                 "sourceMethod": event.get("sourceMethod")
                 if event.get("sourceMethod") in {"analyze", "observe", "listen", "render", "execute"}
                 else None,
                 "stage": event.get("stage") if event.get("stage") in safe_stages else None}
                for event in events
                if event.get("clientIdentity") == identity and event.get("method") in safe_methods
            ][-12:]
            self.record("activity_lookup_missing", {
                "requested_method": method,
                "requested_source_method": source_method,
                "requested_stage": stage,
                "ui_row_count": len(row_indexes), "ui_row_indexes": row_indexes,
                "observed": observed,
            })
            raise
        assert selected is not None
        return selected

    def assert_activity(self, identity: str, method: str, *, audio: bool,
                        expected_delivery: str | None = None,
                        source_method: str | None = None,
                        expected_stage: str | None = None) -> dict[str, Any]:
        index, event = self.event_for(identity, method, source_method=source_method,
                                      stage=expected_stage)
        require(event.get("heard") is False, f"{method} activity must explicitly keep heard=false")
        capabilities = {
            "audio": event.get("hasAudio"),
            "image": event.get("hasImage"),
            "localFileRefs": event.get("localFileRefs"),
            "inlineMedia": event.get("inlineMedia"),
            "observe": event.get("observe"),
            "sharedMonitor": event.get("sharedMonitor"),
        }
        require(capabilities["audio"] is audio,
                f"{method} activity audio negotiation is inaccurate")
        if method in {"analyze", "observe", "listen"} or source_method in {"analyze", "observe", "listen"}:
            require(capabilities["observe"] is True,
                    f"{method} activity did not report its explicit observation grant")
        if method == "gateway.focus":
            require(capabilities["sharedMonitor"] is True,
                    "focus activity did not report its explicit shared-monitor grant")
        audio_delivery = str(event.get("audioDelivery", ""))
        image_delivery = str(event.get("imageDelivery", ""))
        metrics_delivered = event.get("metricsDelivered") is True
        modalities = ["metrics"] if metrics_delivered else []
        if audio_delivery in {"generated_not_delivered", "local_reference_provided", "chunks_delivered"}:
            modalities.append("audio")
        if image_delivery in {"generated_not_delivered", "local_reference_provided", "chunks_delivered"}:
            modalities.append("image")
        delivery = {"audio": audio_delivery, "image": image_delivery}
        if not audio:
            require(audio_delivery not in {"local_reference_provided", "chunks_delivered"},
                    "no-audio client was recorded as receiving audio")
        if expected_delivery == "metrics_only":
            require(metrics_delivered or audio_delivery == "metrics_only" or
                    image_delivery == "metrics_only",
                    f"{method} activity did not report metrics-only delivery")
        elif expected_delivery:
            require(audio_delivery == expected_delivery or image_delivery == expected_delivery,
                    f"{method} activity did not report the expected actual delivery")
        operation = self.read(f"access.operation:{index}", "text").get("text", "")
        require(method in operation, f"{method} is not visibly identified in the trusted activity UI")
        if source_method and source_method != method:
            require(f"{source_method} → {method}" in operation,
                    "trusted activity UI does not distinguish source method from result delivery")
        if expected_stage == "resultDelivered":
            require("结果交付" in operation and event.get("outcome") == "成功",
                    "trusted activity UI does not visibly report successful result delivery")
        negotiated = self.read(f"access.negotiated:{index}", "text").get("text", "")
        visible_delivery = self.read(f"access.delivery:{index}", "text").get("text", "")
        if expected_delivery == "metrics_only":
            require("基于指标" in visible_delivery,
                    "metrics-only mode is not visible in the trusted activity UI")
        elif expected_delivery == "chunks_delivered":
            require("已提供音频分块" in visible_delivery,
                    "actual chunk delivery is not visible in the trusted activity UI")
        notice = self.read("access.hearingNotice", "text").get("text", "")
        require("未协商音频接收" in negotiated if not audio else "音频" in negotiated,
                f"{method} activity does not visibly distinguish audio capability")
        require("提供音频不代表客户端已听取" in notice,
                "activity UI must not imply a human heard generated/provided media")
        safe_event = {
            "identity": identity, "method": event.get("method"),
            "sourceMethod": event.get("sourceMethod"), "stage": event.get("stage"),
            "outcome": event.get("outcome"), "modalities": modalities,
            "delivery": delivery, "capabilities": capabilities,
            "heard": event.get("heard"), "epoch": event.get("epoch"),
            "visible_operation": operation, "visible_delivery": visible_delivery,
        }
        return safe_event

    def open_access(self) -> None:
        if not self.safe_bounds("access.panel") or self.safe_bounds("access.panel").get("visible") is not True:
            workspace = self.safe_bounds("workspace.studio")
            require(workspace is not None and workspace.get("visible") is True,
                    "trusted Studio workspace is not integrated")
            self.click_ui("workspace.studio")
            self.wait_for("Studio access dock control", lambda: (
                item if (item := self.safe_bounds("dock.access")) and item.get("visible") is True
                and item.get("enabled") is True else None))
            self.click_ui("dock.access")
        self.wait_for("trusted access panel visible", lambda: (
            item if (item := self.safe_bounds("access.panel")) and item.get("visible") is True else None))

    def open_access_scope_form(self) -> None:
        self.open_access()
        if self.read("access.help", "checked").get("checked") is True:
            self.click_ui("access.help")
        scope_tab = self.safe_bounds("access.scopeTab")
        if scope_tab is not None and scope_tab.get("visible") is True and \
                self.read("access.scopeTab", "checked").get("checked") is not True:
            self.click_ui("access.scopeTab")
        self.wait_for("trusted grant-scope form visible", lambda: (
            item if (item := self.safe_bounds("access.clear")) and item.get("visible") is True else None))

    def access_state(self) -> str:
        return str(self.read("access.state", "text").get("text", ""))

    def socket_path_from_help(self, *, expect_started: bool) -> Path | None:
        help_was_open = self.read("access.help", "checked").get("checked") is True
        if not help_was_open:
            self.click_ui("access.help")
        self.dbg("waitFrame", timeoutMs=2000)
        text = str(self.read("access.socket", "text").get("text", ""))
        if not expect_started:
            if not help_was_open:
                self.click_ui("access.help")
            require(not text.startswith("/"), "gateway socket path is exposed before explicit Enable")
            return None
        require(text.startswith("/"), "enabled trusted UI did not expose an absolute AF_UNIX socket")
        path = Path(text)
        if not path.exists() and path.name != "gateway.sock":
            path = path / "gateway.sock"
        if path.is_dir():
            path = path / "gateway.sock"
        info = path.lstat()
        require(stat.S_ISSOCK(info.st_mode) and info.st_uid == os.geteuid(),
                "gateway is not a current-user AF_UNIX socket")
        require(stat.S_IMODE(info.st_mode) == 0o600, "gateway socket must be owner-only mode 0600")
        require(stat.S_IMODE(path.parent.stat().st_mode) == 0o700,
                "gateway runtime directory must be owner-only mode 0700")
        if not help_was_open:
            self.click_ui("access.help")
        return path

    def start_access(self) -> Path:
        if self.access_state() != "已开启":
            self.click_ui("access.start")
            self.wait_for("trusted UI enabled gateway", lambda: self.access_state() == "已开启", timeout=30)
        socket_path = self.socket_path_from_help(expect_started=True)
        assert socket_path is not None
        self.gateway_socket = socket_path
        self.gateway_dir = socket_path.parent
        self.service_started = True
        return socket_path

    def stop_access(self) -> None:
        if self.access_state() == "已开启":
            self.click_ui("access.stop")
            self.wait_for("trusted UI stopped gateway", lambda: self.access_state() == "已关闭", timeout=30)
        self.service_started = False

    def select_policy(self, policy: str) -> None:
        require(policy in {"grantsOnly", "readOnlyMain", "privateCandidates"},
                "invalid anonymous-policy test value")
        if self.access_state() == "已开启":
            raise AssertionError("anonymous policy may be changed only while service is stopped")
        self.open_access()
        if self.read("access.help", "checked").get("checked") is not True:
            self.click_ui("access.help")
        before_click = self.wait_policy_button_in_clip(policy)
        self.record("trusted_ui_anonymous_policy_button_in_clip", {
            "requested_policy": policy, "guide_visible": before_click["guide_visible"],
            "button_visible": before_click["button_visible"],
            "button_enabled": before_click["button_enabled"],
            "center_inside_guide": before_click["center_inside_guide"],
            "center_inside_panel": before_click["center_inside_panel"],
        })
        self.dbg("click", windowX=before_click["center_x"], windowY=before_click["center_y"])
        self.dbg("waitFrame", timeoutMs=2000)
        after_click = self.policy_button_layout(policy)
        selected = self.read("access.policy." + policy, "checked").get("checked")
        actual_policy = self.read("access.panel", "policy").get("policy")
        self.record("trusted_ui_anonymous_policy_control_state", {
            "requested_policy": policy, "active_policy": actual_policy,
            "target_radio_checked": selected is True,
            "post_click_center_inside_guide": after_click.get("center_inside_guide") is True,
        })
        require(selected is True and actual_policy == policy and
                after_click.get("center_inside_guide") is True,
                "trusted UI did not retain the requested anonymous policy")
        self.record("trusted_ui_anonymous_policy_selected", {"policy": policy, "selected": True})

    def current_grant_ids(self) -> set[str]:
        tree = self.dbg("tree", root="access.log", maxDepth=28)
        result: set[str] = set()
        for node in tree_nodes(tree):
            name = str(node.get("objectName", ""))
            match = re.fullmatch(r"access\.grant:(.+)", name)
            if match:
                result.add(match.group(1))
        return result

    def refresh_branch_projection(self) -> None:
        was_open = self.read("sidebar.collaboration", "checked").get("checked") is True
        if not was_open:
            self.click_ui("sidebar.collaboration")
        self.wait_for("collaboration refresh button visible", lambda: (
            item if (item := self.safe_bounds("branch.refresh")) and item.get("visible") is True
            and item.get("enabled") is True else None))
        self.click_ui("branch.refresh")
        self.wait_for("collaboration branch refresh complete", lambda: (
            item if (item := self.safe_bounds("branch.refresh")) and item.get("enabled") is True else None))
        if not was_open:
            self.click_ui("sidebar.collaboration")

    def click_branch_option(self, object_name: str) -> None:
        for _ in range(32):
            if self.click_ui(object_name, scroll="access.scope", optional=True):
                return
            # A missing delegate means the requested branch is on another page;
            # return to the form top before using the real page-forward Pad.
            for _ in range(36):
                self.dbg("key", objectName="access.scope", key="Up")
            next_page = self.safe_bounds("access.next")
            if next_page and next_page.get("visible") and next_page.get("enabled"):
                self.click_ui("access.next")
                continue
            break
        raise AssertionError("requested branch is not selectable in trusted UI")

    def issue_grant(self, identity: str, *, reads: list[str], writes: list[str] | None = None,
                    create_branch: bool = False, rewind: bool = False, observe: bool = False,
                    monitor: bool = False, render: bool = False, execute: bool = False,
                    audio: bool = False, image: bool = False,
                    local_file_refs: bool = False, inline_media: bool = False,
                    preflight_render_without_write: bool = False,
                    label: str) -> tuple[str, Path, dict[str, bool]]:
        self.open_access_scope_form()
        if not self.safe_bounds("access.clear") or self.safe_bounds("access.clear").get("visible") is not True:
            raise AssertionError("trusted grant form is unavailable")
        self.click_ui("access.clear", scroll="access.scope")
        cleared_options = (
            "access.create", "access.rewind", "access.observe", "access.monitor",
            "access.audio", "access.image", "access.refs", "access.inline",
            "access.render", "access.execute",
        )
        self.wait_for("all grant-scope options cleared", lambda: all(
            self.read(name, "checked").get("checked") is False for name in cleared_options),
            timeout=5)
        self.set_text("access.identity", identity, scroll="access.scope")
        for branch in reads:
            self.click_branch_option("access.read:" + branch)
        for branch in writes or []:
            self.click_branch_option("access.write:" + branch)
        if create_branch:
            require(self.click_ui("access.create", scroll="access.scope"),
                    "private candidate creation is not grantable")
            create_state = self.read("access.create", "label", "checked")
            require(create_state.get("checked") is True and
                    isinstance(create_state.get("label"), str) and
                    "私有候选" in create_state["label"] and "写入" in create_state["label"],
                    "createBranch UI omitted its own-private-write wording or checked state")
            if not rewind:
                require(self.read("access.rewind", "checked").get("checked") is False,
                        "least-privilege candidate grant unexpectedly includes rewind")
        if rewind:
            require(create_branch, "rewind permission must be paired with candidate creation")
            require(self.click_ui("access.rewind", scroll="access.scope"),
                    "historical branching permission is not grantable")
        if observe:
            require(self.click_ui("access.observe", scroll="access.scope"),
                    "observation permission is not grantable")
        if preflight_render_without_write:
            require(render and not execute and not create_branch and not (writes or []),
                    "render-only preflight fixture unexpectedly has write/script scope")
            execute_control = self.safe_bounds("access.execute")
            require(execute_control is None or execute_control.get("visible") is not True or
                    execute_control.get("enabled") is not True,
                    "script remained enabled without create/write scope")
            if execute_control is not None and execute_control.get("visible") is True:
                execute_state = self.read("access.execute", "checked").get("checked")
                require(execute_state is False,
                        "script checkbox remained selected without create/write scope")
        caps = {"observe": observe, "rewind": rewind, "sharedMonitor": False,
                "render": False, "execute": False, "audio": False, "image": False,
                "localFileRefs": False, "inlineMedia": False}
        if monitor:
            caps["sharedMonitor"] = self.click_ui("access.monitor", scroll="access.scope", optional=True)
        if render:
            caps["render"] = self.click_ui("access.render", scroll="access.scope", optional=True)
            if caps["render"]:
                render_state = self.read("access.render", "label", "checked")
                require(render_state.get("checked") is True and
                        isinstance(render_state.get("label"), str) and "导出" in render_state["label"],
                        "trusted render checkbox did not retain its explicit selected state")
                require(self.approved_export_dir.is_absolute() and self.approved_export_dir.is_dir(),
                        "trusted export directory must be an existing absolute directory")
                require(not self.approved_export_dir.is_relative_to(self.private),
                        "trusted export directory must be outside private credentials/runtime")
                self.set_text("access.exportDirectory", str(self.approved_export_dir),
                              scroll="access.scope")
        if execute:
            caps["execute"] = self.click_ui("access.execute", scroll="access.scope", optional=True)
            if caps["execute"]:
                execute_state = self.read("access.execute", "label", "checked")
                require(type(execute_state.get("checked")) is bool and
                        execute_state.get("checked") is True and
                        isinstance(execute_state.get("label"), str) and
                        "隔离" in execute_state["label"] and "脚本" in execute_state["label"],
                        "execute permission must be an explicitly checked boolean UI control")
        if audio:
            caps["audio"] = self.click_ui("access.audio", scroll="access.scope", optional=True)
        if image:
            caps["image"] = self.click_ui("access.image", scroll="access.scope", optional=True)
        if local_file_refs and (caps["audio"] or caps["image"]):
            # The delivery row becomes visible only after a modality is selected;
            # wait for its relayout before sending the named press.
            self.dbg("waitFrame", timeoutMs=1000)
            self.wait_for("local-reference option after media selection", lambda: (
                item if (item := self.safe_bounds("access.refs")) and
                item.get("visible") is True and item.get("enabled") is True else None))
            caps["localFileRefs"] = self.click_ui("access.refs", scroll="access.scope")
        if inline_media and (caps["audio"] or caps["image"]):
            caps["inlineMedia"] = self.click_ui("access.inline", scroll="access.scope", optional=True)
        if (caps["audio"] or caps["image"]) and not (
                caps["localFileRefs"] or caps["inlineMedia"]):
            if caps["audio"]:
                self.click_ui("access.audio", scroll="access.scope")
                caps["audio"] = False
            if caps["image"]:
                self.click_ui("access.image", scroll="access.scope")
                caps["image"] = False
        for key, object_name in (
                ("audio", "access.audio"), ("image", "access.image"),
                ("localFileRefs", "access.refs"), ("inlineMedia", "access.inline")):
            expected = caps[key]
            checked = lambda name=object_name, state=expected: (
                self.read(name, "checked").get("checked") is state)
            try:
                self.wait_for(f"{object_name} checked state", checked, timeout=1.5)
            except TimeoutError:
                if not expected:
                    self.record("trusted_media_checkbox_state_mismatch", {
                        "control": object_name, "expected_checked": False,
                        "checked": self.read(object_name, "checked").get("checked"),
                    })
                    raise
                # Retry only through another named UI click, after confirming
                # the first press left the real checkbox unchecked.
                self.click_ui(object_name, scroll="access.scope")
                try:
                    self.wait_for(f"{object_name} checked state", checked, timeout=5)
                except TimeoutError:
                    self.record("trusted_media_checkbox_state_mismatch", {
                        "control": object_name, "expected_checked": True,
                        "checked": self.read(object_name, "checked").get("checked"),
                    })
                    raise
        grant_file = self.private / "grant-files" / (label + ".grant")
        require(not grant_file.exists(), "grant file path must be new")
        self.grant_files.append(grant_file)
        self.set_text("access.file", str(grant_file), scroll="access.scope")
        review_bounds = self.safe_bounds("access.review")
        if not review_bounds or review_bounds.get("enabled") is not True:
            problem = str(self.read("access.problem", "text").get("text", ""))[:128]
            self.record("trusted_ui_grant_scope_rejected", {
                "problem": problem, "observe": caps["observe"], "audio": caps["audio"],
                "localFileRefs": caps["localFileRefs"], "inlineMedia": caps["inlineMedia"],
                "audio_selected": self.read("access.audio", "checked").get("checked"),
                "image_selected": self.read("access.image", "checked").get("checked"),
                "refs_selected": self.read("access.refs", "checked").get("checked"),
                "inline_selected": self.read("access.inline", "checked").get("checked"),
                "render_selected": self.read("access.render", "checked").get("checked"),
                "execute_selected": self.read("access.execute", "checked").get("checked"),
            })
            raise AssertionError(
                "trusted UI rejected grant scope "
                f"(problem={problem!r}, observe={caps['observe']}, audio={caps['audio']}, "
                f"image={caps['image']}, localFileRefs={caps['localFileRefs']}, "
                f"inlineMedia={caps['inlineMedia']})")
        self.click_ui("access.review", scroll="access.scope")
        before_ids = self.current_grant_ids()
        self.click_ui("access.issue", scroll="access.scope")
        try:
            new_ids = self.wait_for("host-issued opaque grant metadata", lambda: (
                current - before_ids if (current := self.current_grant_ids()) - before_ids else None),
                timeout=20)
        except TimeoutError:
            status_text = str(self.read("access.status", "text").get("text", ""))
            self.record("trusted_ui_issue_rejection_diagnostic", {
                "grant_rows_unchanged": self.current_grant_ids() == before_ids,
                "token_file_absent": not grant_file.exists(),
                "status_mentions_export": "导出" in status_text,
                "status_mentions_project": "工程" in status_text,
                "status_mentions_private_runtime": "运行时" in status_text or "用户主目录" in status_text,
                "status_mentions_file_io": "授权文件" in status_text or "写入" in status_text,
            })
            raise
        require(len(new_ids) == 1, "one trusted issue action must add exactly one grant")
        info = grant_file.lstat()
        require(stat.S_ISREG(info.st_mode) and info.st_uid == os.geteuid(),
                "trusted UI did not create an owner-owned regular grant file")
        require(stat.S_IMODE(info.st_mode) == 0o600, "trusted UI grant file must be mode 0600")
        # The generated ID is safe revocation metadata, not the bearer credential.
        available = {"readable": reads, "writable": writes or [], **caps}
        grant_id = next(iter(new_ids))
        self.grants[grant_id] = {"identity": identity, "file": grant_file, "scope": available}
        self.record("trusted_ui_issued_least_privilege_grant", {
            "client_identity": identity, "read_branch_count": len(reads),
            "write_branch_count": len(writes or []), "create_branch": create_branch,
            "rewind": caps["rewind"],
            "observe": caps["observe"], "shared_monitor": caps["sharedMonitor"],
            "render_available_and_granted": caps["render"],
            "script_available_and_granted": caps["execute"],
            "audio_available_and_granted": caps["audio"],
            "image_available_and_granted": caps["image"],
            "local_reference_available_and_granted": caps["localFileRefs"],
            "inline_media_available_and_granted": caps["inlineMedia"],
            "grant_file_owner_only_0600": True,
        })
        return grant_id, grant_file, caps

    def verify_existing_grant_path_rejected(self) -> None:
        self.open_access_scope_form()
        sentinel = self.private / "grant-files" / "existing-path-sentinel"
        sentinel.write_bytes(b"A14 sentinel; never a credential\n")
        sentinel.chmod(0o600)
        before_hash = hashlib.sha256(sentinel.read_bytes()).hexdigest()
        grants_before = self.current_grant_ids()
        self.click_ui("access.clear", scroll="access.scope")
        self.set_text("access.identity", self.reader_identity + "-path-test", scroll="access.scope")
        self.click_branch_option("access.read:main")
        self.set_text("access.file", str(sentinel), scroll="access.scope")
        self.click_ui("access.review", scroll="access.scope")
        self.click_ui("access.issue", scroll="access.scope")
        self.wait_for("host rejected existing credential destination", lambda: (
            text if (text := self.read("access.status", "text").get("text", "")) else None),
            timeout=15)
        require(self.current_grant_ids() == grants_before,
                "trusted UI issued a grant to an existing file path")
        require(hashlib.sha256(sentinel.read_bytes()).hexdigest() == before_hash,
                "trusted grant issuance overwrote a pre-existing file")
        sentinel.unlink()
        self.click_ui("access.back", scroll="access.scope", optional=True)
        self.click_ui("access.clear", scroll="access.scope")
        self.record("trusted_ui_refuses_existing_grant_path", {
            "existing_file_rejected": True, "sentinel_unchanged": True,
            "no_grant_issued": True,
        })

    def verify_invalid_export_directory_rejected(self) -> None:
        self.open_access_scope_form()
        cases = (
            ("missing", self.out / "missing-export"),
            ("private_runtime", self.private),
        )
        grants_before = self.current_grant_ids()
        for label, directory in cases:
            if label == "missing":
                require(not directory.exists(), "invalid export fixture unexpectedly exists")
            else:
                require(directory.is_dir(), "protected runtime fixture must be an existing directory")
            grant_file = self.private / "grant-files" / f"invalid-export-{label}.grant"
            require(not grant_file.exists(), "invalid export test grant file must be new")
            self.grant_files.append(grant_file)
            self.click_ui("access.clear", scroll="access.scope")
            self.set_text("access.identity", self.reader_identity + "-invalid-" + label,
                          scroll="access.scope")
            self.click_branch_option("access.read:main")
            render_selected = self.click_ui("access.render", scroll="access.scope", optional=True)
            if not render_selected:
                if self.strict_job_scopes:
                    raise AssertionError("strict full-preset run requires the trusted render UI control")
                self.click_ui("access.clear", scroll="access.scope")
                self.evidence["optional_modes"].append({
                    "mode": "invalid_export_directory_preflight", "status": "render_unavailable",
                })
                return
            self.set_text("access.exportDirectory", str(directory), scroll="access.scope")
            self.set_text("access.file", str(grant_file), scroll="access.scope")
            require(self.click_ui("access.review", scroll="access.scope"),
                    "absolute export-path fixture was rejected before the host security check")
            before_ids = self.current_grant_ids()
            issue_clicked = self.click_ui("access.issue", scroll="access.scope", optional=True)
            if not issue_clicked:
                issue = self.safe_bounds("access.issue")
                require(issue is None or issue.get("enabled") is not True,
                        "trusted UI declined an enabled invalid-export issue action")
            stable_since: float | None = None

            def rejected_without_side_effects() -> bool:
                nonlocal stable_since
                unchanged = self.current_grant_ids() == before_ids and not grant_file.exists()
                if not unchanged:
                    stable_since = None
                    return False
                if stable_since is None:
                    stable_since = time.monotonic()
                return time.monotonic() - stable_since >= 0.25

            self.wait_for("invalid export path creates neither grant nor token file",
                          rejected_without_side_effects, timeout=3)
            self.click_ui("access.back", scroll="access.scope", optional=True)
            grants_before = self.current_grant_ids()
        self.click_ui("access.clear", scroll="access.scope")
        require(self.current_grant_ids() == grants_before,
                "invalid export path added a grant during trusted form cleanup")
        self.record("trusted_ui_rejects_unsafe_export_directories", {
            "missing_absolute_directory_rejected": True,
            "private_runtime_directory_rejected": True,
            "no_grant_or_token_file_created": True,
        })

    def verify_grant_file_write_failure(self, *, include_job_authority: bool = False) -> None:
        require(os.geteuid() != 0,
                "grant file write-failure fixture requires a non-root workflow user")
        failure_directory = self.private / "grant-write-failure"
        failure_directory.mkdir(mode=0o700)
        failure_directory.chmod(0o500)
        grant_file = failure_directory / "must-not-exist.grant"
        require(not grant_file.exists() and not os.access(failure_directory, os.W_OK),
                "read-only grant destination fixture is unexpectedly writable")
        if include_job_authority:
            require(self.approved_export_dir.is_dir(),
                    "job-authority file-failure fixture requires the trusted export directory")
        self.grant_files.append(grant_file)
        try:
            self.click_ui("access.clear", scroll="access.scope")
            self.set_text("access.identity", self.reader_identity + "-write-failure",
                          scroll="access.scope")
            self.click_branch_option("access.read:main")
            if include_job_authority:
                render_selected = self.click_ui("access.render", scroll="access.scope", optional=True)
                require(render_selected, "render scope disappeared from the write-failure fixture")
                self.set_text("access.exportDirectory", str(self.approved_export_dir),
                              scroll="access.scope")
            self.set_text("access.file", str(grant_file), scroll="access.scope")
            require(self.click_ui("access.review", scroll="access.scope"),
                    "grant destination write failure was rejected before the host file operation")
            grants_before = self.current_grant_ids()
            issue_clicked = self.click_ui("access.issue", scroll="access.scope", optional=True)
            require(issue_clicked,
                    "grant destination write failure did not reach trusted file creation")
            stable_since: float | None = None

            def failed_write_has_no_side_effects() -> bool:
                nonlocal stable_since
                unchanged = self.current_grant_ids() == grants_before and not grant_file.exists()
                if not unchanged:
                    stable_since = None
                    return False
                if stable_since is None:
                    stable_since = time.monotonic()
                return time.monotonic() - stable_since >= 0.25

            self.wait_for("failed 0600 write leaves no grant row or credential file",
                          failed_write_has_no_side_effects, timeout=3)
        finally:
            failure_directory.chmod(0o700)
        self.click_ui("access.back", scroll="access.scope", optional=True)
        self.click_ui("access.clear", scroll="access.scope")
        self.record("grant_file_write_failure_fails_closed", {
            "no_grant_row": True, "no_credential_file": True,
            "job_authority_scope_requested": include_job_authority,
            "job_revocation_handle_not_exposed": True,
            "job_authority_handle_not_exposed": True,
        })

    def connect_grant(self, identity: str, grant_file: Path, *, audio: bool = False,
                      inline_media: bool = False, image: bool = False,
                      local_file_refs: bool = False) -> DivisiClient:
        # SDK's trusted helper reads the opaque file into process memory only.
        client = DivisiClient(
            str(self.gateway_socket), client_identity=identity,
            grant=read_grant_file(grant_file),
            capabilities={"audio": audio, "image": image, "structured_data": True,
                          "local_file_refs": local_file_refs, "inline_media": inline_media},
            timeout=45,
        )
        client.connect()
        self.clients.append(client)
        return client

    def poll_job(self, client: DivisiClient, submission: dict[str, Any], *, label: str,
                 timeout: float = 120) -> dict[str, Any]:
        job_id = submission.get("observation_id") or submission.get("job_id")
        require(isinstance(job_id, str) and job_id, f"{label}: provider omitted job identity")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            state = client.observation_status(job_id)
            name = str(state.get("state", ""))
            if name == "completed":
                response = client.observation_get(job_id)
                if not isinstance(response, dict):
                    return {}
                result = response.get("result", response)
                if not isinstance(result, dict):
                    return {}
                result = dict(result)
                # Gateway attestation is attached to the outer response wrapper;
                # keep it when projecting the provider's nested result payload.
                for key in ("modality_activity", "heard", "listening_confirmed"):
                    if key in response:
                        result[key] = response[key]
                return result
            if name in {"failed", "cancelled"}:
                raise AssertionError(f"{label}: bounded provider job did not complete")
            time.sleep(0.15)
        raise TimeoutError(f"{label}: bounded provider job timed out")

    def run_cli(self, identity: str, grant_file: Path, args: list[str]) -> tuple[int, Any]:
        env = os.environ.copy()
        env.update({"PYTHONPATH": str(ROOT / "python"), "HOME": str(self.private / "home"),
                    "XDG_CONFIG_HOME": str(self.private / "xdg" / "config"),
                    "XDG_DATA_HOME": str(self.private / "xdg" / "data"),
                    "XDG_CACHE_HOME": str(self.private / "xdg" / "cache"),
                    "XDG_STATE_HOME": str(self.private / "xdg" / "state")})
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        env.pop("DIVISI_GRANT", None)
        command = [sys.executable, "-m", "divisi", "--socket", str(self.gateway_socket),
                   "--client-identity", identity, "--grant-file", str(grant_file), *args]
        process = subprocess.run(command, cwd=ROOT, env=env, text=True, capture_output=True,
                                 timeout=90, check=False)
        raw = process.stdout.strip() or process.stderr.strip()
        try:
            parsed = json.loads(raw)
        except json.JSONDecodeError:
            parsed = None
        return process.returncode, parsed

    def run_mcp_probe(self, identity: str, grant_file: Path, main_revision: str) -> dict[str, Any]:
        requests = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-03-26", "capabilities": {},
                        "clientInfo": {"name": "a14-workflow", "version": "1"}}},
            {"jsonrpc": "2.0", "method": "notifications/initialized"},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}},
            {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
             "params": {"name": "inspect", "arguments": {"branch": "main", "revision": main_revision,
                                                               "object": "summary"}}},
            {"jsonrpc": "2.0", "id": 4, "method": "tools/call",
             "params": {"name": "edit", "arguments": {"branch": "main", "base_revision": main_revision,
                                                            "ops": [{"op": "parameter.set",
                                                                     "target": "demo.chord_bus.filter/cutoff",
                                                                     "value": 10500.0, "unit": "Hz"}]}}},
            {"jsonrpc": "2.0", "id": 5, "method": "tools/call",
             "params": {"name": "merge", "arguments": {
                 "source_branch": self.candidate_branch,
                 "source_revision": self.candidate_revision,
                 "target_branch": "main", "expected_head": main_revision,
                 "base_revision": main_revision, "selections": []}}},
            {"jsonrpc": "2.0", "id": 6, "method": "tools/call",
             "params": {"name": "listen", "arguments": {
                 "branch": "main", "revision": main_revision, "signal": "master",
                 "duration_seconds": 0.1, "sample_rate": 48000, "format": "float32"}}},
        ]
        env = os.environ.copy()
        env.update({"PYTHONPATH": str(ROOT / "python"), "HOME": str(self.private / "home"),
                    "XDG_CONFIG_HOME": str(self.private / "xdg" / "config"),
                    "XDG_DATA_HOME": str(self.private / "xdg" / "data"),
                    "XDG_CACHE_HOME": str(self.private / "xdg" / "cache"),
                    "XDG_STATE_HOME": str(self.private / "xdg" / "state")})
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        env.pop("DIVISI_GRANT", None)
        command = [sys.executable, "-m", "divisi.mcp", "--socket", str(self.gateway_socket),
                   "--client-identity", identity, "--grant-file", str(grant_file)]
        process = subprocess.Popen(
            command, cwd=ROOT, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, bufsize=0)
        if process.stdin is None or process.stdout is None:
            process.kill()
            process.wait()
            raise AssertionError("MCP stdio pipes were not created")
        replies: dict[int, dict[str, Any]] = {}
        stdout_buffer = bytearray()
        selector = selectors.DefaultSelector()
        selector.register(process.stdout, selectors.EVENT_READ)

        def next_line(deadline: float) -> bytes:
            while True:
                newline = stdout_buffer.find(b"\n")
                if newline >= 0:
                    line = bytes(stdout_buffer[:newline])
                    del stdout_buffer[:newline + 1]
                    return line
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not selector.select(remaining):
                    raise AssertionError("MCP stdio response timed out")
                chunk = os.read(process.stdout.fileno(), 8192)
                if not chunk:
                    raise AssertionError("MCP stdio exited before replying")
                stdout_buffer.extend(chunk)

        try:
            for request in requests:
                wire = (json.dumps(request, ensure_ascii=False) + "\n").encode("utf-8")
                process.stdin.write(wire)
                process.stdin.flush()
                request_id = request.get("id")
                if not isinstance(request_id, int):
                    continue
                deadline = time.monotonic() + 90
                while True:
                    line = next_line(deadline)
                    try:
                        message = json.loads(line)
                    except json.JSONDecodeError:
                        continue
                    if isinstance(message, dict) and isinstance(message.get("id"), int):
                        replies[message["id"]] = message
                        if message["id"] == request_id:
                            break
            process.stdin.close()
            process.communicate(timeout=90)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate()
            raise AssertionError("MCP stdio client did not exit after all responses") from None
        finally:
            selector.close()
            if process.poll() is None:
                if process.stdin is not None and not process.stdin.closed:
                    process.stdin.close()
                process.kill()
                process.communicate()
        require(process.returncode == 0, "actual MCP stdio client exited unsuccessfully")
        tools = replies.get(2, {}).get("result", {}).get("tools", [])
        require(isinstance(tools, list) and any(item.get("name") == "inspect" for item in tools),
                "MCP did not advertise scoped read-only inspection")
        inspect_reply = replies.get(3, {})
        inspect_result = inspect_reply.get("result", {})
        inspect = inspect_result if isinstance(inspect_result, dict) else {}
        inspect_content = inspect.get("structuredContent", {})
        inspect_error = inspect_content.get("error", {}) if isinstance(inspect_content, dict) else {}
        jsonrpc_error = inspect_reply.get("error", {})
        self.record("mcp_inspect_safe_envelope", {
            "reply_received": 3 in replies,
            "tool_is_error": inspect.get("isError") is True,
            "structured_content_is_object": isinstance(inspect_content, dict),
            "jsonrpc_error_code": jsonrpc_error.get("code") if isinstance(jsonrpc_error, dict) else None,
            "tool_error_code": inspect_error.get("code") if isinstance(inspect_error, dict) else None,
        })
        require("error" not in inspect and isinstance(inspect.get("structuredContent"), dict),
                "MCP could not inspect the explicitly readable main revision")
        edit = replies.get(4, {}).get("result", {})
        edit_denied = edit.get("isError") is True or "error" in replies.get(4, {})
        require(edit_denied, "MCP read-only edit of main unexpectedly succeeded")
        merge = replies.get(5, {}).get("result", {})
        merge_denied = merge.get("isError") is True or "error" in replies.get(5, {})
        require(merge_denied, "MCP read-only merge into main unexpectedly succeeded")
        listen_reply = replies.get(6, {})
        listen_result = listen_reply.get("result", {})
        listen_denied = "error" in listen_reply or listen_result.get("isError") is True
        if not listen_denied:
            safe_content = listen_result.get("structuredContent", {})
            require(isinstance(safe_content, dict), "MCP listen returned no structured result")
            assert_no_media_path(safe_content, "MCP client without audio input")
            require(safe_content.get("heard") is not True,
                    "MCP no-audio request invented human perception")
            modality = safe_content.get("modality_activity", {})
            if isinstance(modality, dict):
                require(modality.get("audio") not in {"local_reference_provided", "chunks_delivered"},
                        "MCP client without audio input received audio")
            for part in listen_result.get("content", []):
                text = part.get("text", "") if isinstance(part, dict) else ""
                if text:
                    try:
                        assert_no_media_path(json.loads(text), "MCP rendered no-audio content")
                    except json.JSONDecodeError:
                        require("data_base64" not in text and "audio_base64" not in text,
                                "MCP text content contained inline audio")
        return {"initialize": 1 in replies, "inspect": True,
                "edit_denied": True, "merge_denied": True,
                "no_audio_listen_denied_or_media_safe": True,
                "edit_tool_advertised": any(item.get("name") == "edit" for item in tools),
                "merge_tool_advertised": any(item.get("name") == "merge" for item in tools)}

    def check_denied(self, label: str, action: Callable[[], Any], *,
                     allow_not_found: bool = False) -> dict[str, Any]:
        result = require_denied(label, action, allow_not_found=allow_not_found)
        self.record("denied:" + label, result)
        return result

    def verify_activity_capability(self, identity: str, method: str, *,
                                   expected_audio: bool, expected_delivery: str | None = None,
                                   source_method: str | None = None,
                                   expected_stage: str | None = None) -> dict[str, Any]:
        event = self.assert_activity(identity, method, audio=expected_audio,
                                     expected_delivery=expected_delivery,
                                     source_method=source_method, expected_stage=expected_stage)
        self.record("capability_activity:" + method, event)
        return event

    @staticmethod
    def monitor_poll_rows(response: Any, label: str, after_sequence: int) -> tuple[
            list[tuple[int, dict[str, Any]]], int]:
        require(isinstance(response, dict) and
                set(response) == {"events", "next_sequence", "lost_events"},
                f"{label}: monitor poll omitted its bounded event envelope")
        events = response.get("events")
        next_sequence = response.get("next_sequence")
        require(isinstance(events, list), f"{label}: monitor events were not an array")
        require(isinstance(next_sequence, int) and not isinstance(next_sequence, bool) and
                next_sequence >= after_sequence,
                f"{label}: monitor cursor was invalid")
        require(type(response.get("lost_events")) is bool,
                f"{label}: monitor loss indicator was not boolean")
        rows: list[tuple[int, dict[str, Any]]] = []
        previous = after_sequence
        for item in events:
            require(isinstance(item, dict) and set(item) == {"sequence", "event"},
                    f"{label}: monitor event envelope contained unexpected fields")
            sequence = item.get("sequence")
            event = item.get("event")
            require(isinstance(sequence, int) and not isinstance(sequence, bool) and
                    sequence > previous and sequence <= next_sequence and isinstance(event, dict),
                    f"{label}: monitor sequence or event was invalid")
            rows.append((sequence, event))
            previous = sequence
        return rows, next_sequence

    def wait_monitor_snapshot(self, client: DivisiClient, *, branch: str, revision: str,
                              after_sequence: int = 0,
                              expected_reference: Mapping[str, Any] | None = None,
                              expected_review: Mapping[str, Any] | None = None,
                              timeout: float = 8.0) -> tuple[int, dict[str, Any]]:
        deadline = time.monotonic() + timeout
        cursor = after_sequence
        while time.monotonic() < deadline:
            response = client.monitor(after_sequence=cursor, limit=100)
            assert_no_media_path(response, "gateway.monitor.poll")
            rows, next_sequence = self.monitor_poll_rows(
                response, "gateway.monitor.poll", cursor)
            require(response.get("lost_events") is False,
                    "gateway monitor event queue reported lost events")
            for sequence, event in rows:
                if (event.get("kind") != "studio_snapshot" or
                        event.get("branch") != branch or event.get("revision") != revision):
                    continue
                if expected_reference is not None:
                    reference = event.get("reference_context")
                    if not isinstance(reference, dict) or any(
                            reference.get(key) != value
                            for key, value in expected_reference.items()):
                        continue
                if expected_review is not None:
                    review = event.get("review_window")
                    if not isinstance(review, dict) or any(
                            review.get(key) != value for key, value in expected_review.items()):
                        continue
                return sequence, event
            cursor = max(cursor, next_sequence)
            time.sleep(0.12)
        raise TimeoutError(
            "bounded studio_snapshot poll did not observe the current branch/revision")

    def verify_unshared_monitor_denial(self, client: DivisiClient) -> None:
        require(client.supports("gateway.monitor.poll") is False,
                "client without sharedMonitor advertised gateway.monitor.poll")
        result = self.check_denied("monitor_poll_without_shared_monitor",
                                   lambda: client.monitor(limit=1))
        require(result.get("code") == "PERMISSION_DENIED" or
                result.get("rpc_code") == -32004,
                "unshared monitor poll did not return PERMISSION_DENIED")
        self.record("monitor_poll_requires_shared_monitor", {
            "method_unadvertised": True, "direct_call_denied": True,
        })

    def validate_snapshot_event(self, event: Mapping[str, Any], *,
                                project: Mapping[str, Any], branch: str, revision: str,
                                expected_epoch: int,
                                state: Mapping[str, Any]) -> int:
        required = {"kind", "project_epoch", "branch", "revision",
                    "project_id", "sample_rate", "loop_enabled"}
        allowed = required | {
            "frame_start", "frame_end", "review_window",
            "selected_track_id", "selected_clip_id", "reference_context",
            "transport", "meters",
        }
        require(required <= set(event) <= allowed,
                "studio_snapshot exposed an unapproved field or omitted safe identity fields")
        require(event.get("kind") == "studio_snapshot" and
                event.get("branch") == branch and event.get("revision") == revision,
                "studio_snapshot branch or revision did not match the active readable head")
        require(event.get("project_id") == project.get("id"),
                "studio_snapshot project identity did not match the current readable project")
        rate = project.get("sample_rate")
        require(isinstance(rate, (int, float)) and not isinstance(rate, bool) and
                math.isfinite(float(rate)) and float(rate).is_integer() and
                event.get("sample_rate") == int(rate),
                "studio_snapshot sample rate did not match the current project")
        epoch = event.get("project_epoch")
        require(isinstance(epoch, (int, float)) and not isinstance(epoch, bool) and
                math.isfinite(float(epoch)) and float(epoch).is_integer() and epoch >= 0,
                "studio_snapshot project epoch was invalid")
        epoch_value = int(epoch)
        require(epoch_value == expected_epoch,
                "studio_snapshot epoch did not match the trusted focus activity epoch")

        transport_state = state.get("transport", {})
        require(isinstance(transport_state, dict),
                "snapshot transport comparison state was unavailable")
        require(type(event.get("loop_enabled")) is bool and
                event.get("loop_enabled") is transport_state.get("loopEnabled"),
                "studio_snapshot loop-enabled state did not match Studio")
        tempo_map = project.get("tempo_map", [])
        require(isinstance(tempo_map, list),
                "snapshot loop-boundary validation prerequisites were unavailable")
        start_qn = transport_state.get("loopStartQuarterNotes")
        end_qn = transport_state.get("loopEndQuarterNotes")
        expected_frames: tuple[int, int] | None = None
        if (len(tempo_map) == 1 and isinstance(tempo_map[0], dict) and
                qn(tempo_map[0].get("at")) == 0.0):
            bpm = tempo_map[0].get("bpm")
            if (isinstance(bpm, (int, float)) and not isinstance(bpm, bool) and
                    math.isfinite(float(bpm)) and float(bpm) > 0 and
                    isinstance(start_qn, (int, float)) and not isinstance(start_qn, bool) and
                    isinstance(end_qn, (int, float)) and not isinstance(end_qn, bool) and
                    math.isfinite(float(start_qn)) and math.isfinite(float(end_qn)) and
                    start_qn >= 0 and end_qn > start_qn):
                frames_per_beat = float(rate) * 60.0 / float(bpm)
                frame_start = math.floor(float(start_qn) * frames_per_beat + 0.5)
                frame_end = math.floor(float(end_qn) * frames_per_beat + 0.5)
                if 0 <= frame_start < frame_end <= 9007199254740991:
                    expected_frames = (int(frame_start), int(frame_end))
        if expected_frames is None:
            require("frame_start" not in event and "frame_end" not in event,
                    "studio_snapshot published loop frames without valid fixed-tempo bounds")
        else:
            require(event.get("frame_start") == expected_frames[0] and
                    event.get("frame_end") == expected_frames[1],
                    "studio_snapshot loop frame bounds did not match the current fixed tempo")
        require(("frame_start" in event) == ("frame_end" in event),
                "studio_snapshot published only one loop frame boundary")

        tracks = project.get("tracks", [])
        clips = project.get("clips", [])
        require(isinstance(tracks, list) and isinstance(clips, list),
                "snapshot identity validation could not read the current track/clip lists")
        track_ids = {item.get("id") for item in tracks if isinstance(item, dict)}
        clip_tracks = {item.get("id"): item.get("track_id")
                       for item in clips if isinstance(item, dict)}
        selected_tracks = state.get("selected_tracks", [])
        selected_clips = state.get("selected_clip_ids", [])
        require(isinstance(selected_tracks, list) and isinstance(selected_clips, list),
                "snapshot selection comparison state was invalid")
        if "selected_track_id" in event:
            selected_track = event["selected_track_id"]
            require(isinstance(selected_track, str) and selected_track in track_ids and
                    (not selected_tracks or selected_track in selected_tracks),
                    "studio_snapshot selected track did not match current project/UI selection")
        elif selected_tracks:
            raise AssertionError("studio_snapshot omitted the current selected track")
        if "selected_clip_id" in event:
            selected_clip = event["selected_clip_id"]
            require(isinstance(selected_clip, str) and selected_clip in clip_tracks and
                    (not selected_clips or selected_clip in selected_clips),
                    "studio_snapshot selected clip did not match current project/UI selection")

        if "review_window" in event:
            window = event.get("review_window")
            require(isinstance(window, dict) and
                    set(window) == {"frame_start", "frame_end", "sample_rate"},
                    "studio_snapshot review window contained unapproved fields")
            first, last, window_rate = (
                window.get("frame_start"), window.get("frame_end"), window.get("sample_rate"))
            require(all(isinstance(value, (int, float)) and not isinstance(value, bool) and
                        math.isfinite(float(value)) and float(value).is_integer()
                        for value in (first, last, window_rate)) and
                    first >= 0 and last > first and int(window_rate) == int(rate),
                    "studio_snapshot review window was invalid or used a mismatched sample rate")

        if "reference_context" in event:
            reference = event.get("reference_context")
            fields = {"track_id", "work_frame", "reference_frame", "offset_frames"}
            require(isinstance(reference, dict) and
                    fields <= set(reference) <= fields | {"clip_id", "marker_frame"},
                    "studio_snapshot reference context contained unapproved fields")
            reference_tracks = {
                item.get("id") for item in tracks
                if isinstance(item, dict) and item.get("kind") == "reference"
            }
            work, ref, offset = (
                reference.get("work_frame"), reference.get("reference_frame"),
                reference.get("offset_frames"))
            require(reference.get("track_id") in reference_tracks and
                    all(isinstance(value, (int, float)) and not isinstance(value, bool) and
                        math.isfinite(float(value)) and float(value).is_integer()
                        for value in (work, ref, offset)) and
                    work >= 0 and ref >= 0 and ref - work == offset,
                    "studio_snapshot reference alignment did not match a current reference track")
            if "clip_id" in reference:
                clip_id = reference.get("clip_id")
                require(isinstance(clip_id, str) and
                        clip_tracks.get(clip_id) == reference.get("track_id"),
                        "studio_snapshot reference clip did not belong to its current reference track")
            if "marker_frame" in reference:
                marker = reference.get("marker_frame")
                require(isinstance(marker, (int, float)) and not isinstance(marker, bool) and
                        math.isfinite(float(marker)) and float(marker).is_integer() and marker >= 0,
                        "studio_snapshot reference marker was not a safe frame coordinate")

        if "transport" in event:
            projected_transport = event.get("transport")
            require(isinstance(projected_transport, dict) and
                    set(projected_transport) == {"playing", "playhead_qn"} and
                    type(projected_transport.get("playing")) is bool,
                    "studio_snapshot transport contained unapproved fields")
            playhead = projected_transport.get("playhead_qn")
            current_playhead = transport_state.get("playheadQuarterNotes")
            require(isinstance(playhead, (int, float)) and not isinstance(playhead, bool) and
                    math.isfinite(float(playhead)) and
                    projected_transport["playing"] is transport_state.get("playing") and
                    isinstance(current_playhead, (int, float)) and
                    math.isclose(float(playhead), float(current_playhead),
                                 rel_tol=1e-9, abs_tol=1e-7),
                    "studio_snapshot transport disagreed with the current Studio state")

        if "meters" in event:
            meters = event.get("meters")
            require(isinstance(meters, dict) and
                    set(meters) == {"master_peak_left", "master_peak_right"} and
                    all(isinstance(value, (int, float)) and not isinstance(value, bool) and
                        math.isfinite(float(value)) and 0 <= value <= 64
                        for value in meters.values()),
                    "studio_snapshot meters contained unapproved or invalid values")
        assert_no_authority_or_path_fields(
            dict(event), "studio_snapshot",
            (self.private, self.gateway_dir, self.approved_export_dir, self.outside_export_dir))
        assert_no_media_path(dict(event), "studio_snapshot")
        return epoch_value

    def set_numeric_ui_field(self, name: str, value: int) -> None:
        self.dbg("key", objectName=name, key="Return")
        input_name = name + ".input"
        self.wait_for("numeric QML field entered edit mode",
                      lambda: (item if (item := self.safe_bounds(input_name)) and
                               item.get("visible") is True and item.get("enabled") is True
                               else None))
        self.dbg("key", objectName=input_name, key="A", modifiers=["Control"])
        self.dbg("key", objectName=input_name, text=str(value))
        self.dbg("key", objectName=input_name, key="Return")
        self.wait_for("numeric QML field committed",
                      lambda: True if self.read(name, "value").get("value") == str(value) else None)

    def verify_studio_snapshot_monitor(self, client: DivisiClient,
                                       no_monitor_client: DivisiClient,
                                       project: dict[str, Any], revision: str,
                                       focus_epoch: int) -> tuple[int, dict[str, Any], dict[str, Any]]:
        require(client.supports("gateway.monitor.poll") is True,
                "trusted sharedMonitor selection did not advertise monitor.poll")
        before = self.user_state(client)
        first_sequence, first_event = self.wait_monitor_snapshot(
            client, branch="main", revision=revision)
        epoch = self.validate_snapshot_event(
            first_event, project=project, branch="main", revision=revision,
            expected_epoch=focus_epoch, state=before)
        require("reference_context" not in first_event and
                "review_window" not in first_event,
                "unselected AnalysisSources state exposed a reference or review window")
        require("transport" in first_event and
                first_event["transport"].get("playing") is False,
                "idle studio_snapshot omitted the current stopped transport state")

        reference_tracks = [
            item for item in project.get("tracks", [])
            if isinstance(item, dict) and item.get("kind") == "reference"
        ]
        require(bool(reference_tracks),
                "bounded reference-context check needs the demo reference track")
        reference_id = str(reference_tracks[0].get("id", ""))
        require(reference_id, "demo reference track omitted its stable ID")

        self.click_ui("dock.analysis")
        self.wait_for("real AnalysisPanel visible for monitor reference context", lambda: (
            item if (item := self.safe_bounds("analysis.panel")) and
            item.get("visible") is True else None))
        source = self.safe_bounds("analysis.source")
        if not source or source.get("visible") is not True:
            self.click_ui("analysis.settings")
        self.wait_for("AnalysisSources source picker visible", lambda: (
            item if (item := self.safe_bounds("analysis.source")) and
            item.get("visible") is True and item.get("enabled") is True else None))
        self.click_ui("analysis.source")
        self.wait_for("reference source option visible", lambda: (
            item if (item := self.safe_bounds("analysis.source.reference")) and
            item.get("visible") is True and item.get("enabled") is True else None))
        self.click_ui("analysis.source.reference")
        self.click_ui("analysis.track")
        self.wait_for("explicit current reference track option visible", lambda: (
            item if (item := self.safe_bounds("analysis.track." + reference_id)) and
            item.get("visible") is True and item.get("enabled") is True else None))
        self.click_ui("analysis.track." + reference_id)
        current_revision = self.read("analysis.revision", "value").get("value")
        require(current_revision == "",
                "reference context was pinned to a historical/non-current revision")

        units = self.read("analysis.units", "label").get("label")
        if units != "帧":
            self.click_ui("analysis.units")
        require(self.read("analysis.units", "label").get("label") == "帧",
                "AnalysisSources did not enter exact project-frame units")
        work_frame, reference_frame = 12345, 45678
        offset_frames = reference_frame - work_frame
        sample_rate = int(project["sample_rate"])
        tempo_points = project.get("tempo_map", [])
        require(isinstance(tempo_points, list) and len(tempo_points) == 1 and
                isinstance(tempo_points[0], dict) and qn(tempo_points[0].get("at")) == 0.0,
                "reference marker fixture requires the demo's fixed tempo at QN zero")
        bpm = float(tempo_points[0].get("bpm", 0.0))
        require(math.isfinite(bpm) and bpm > 0 and sample_rate > 0,
                "reference marker fixture has invalid tempo or sample rate")
        frames_per_beat = sample_rate * 60.0 / bpm
        reference_tone_start = math.floor(64 * frames_per_beat + 0.5)
        reference_tone_end = math.floor(80 * frames_per_beat + 0.5)
        analysis_start = reference_tone_start - offset_frames
        analysis_end = analysis_start + sample_rate // 2
        require(analysis_start >= 0 and analysis_end > analysis_start and
                analysis_end + offset_frames <= reference_tone_end,
                "0.5-second reference analysis window is outside the known demo tone")

        self.set_numeric_ui_field("analysis.workBeat", work_frame)
        self.set_numeric_ui_field("analysis.referenceBeat", reference_frame)
        self.set_numeric_ui_field("analysis.start", analysis_start)
        self.set_numeric_ui_field("analysis.end", analysis_end)
        require(self.read("analysis.source", "value").get("value") == "reference" and
                self.read("analysis.track", "value").get("value") == reference_id and
                self.read("analysis.revision", "value").get("value") == "",
                "AnalysisSources did not retain the current explicit reference-track context")

        expected_reference = {
            "track_id": reference_id,
            "work_frame": work_frame,
            "reference_frame": reference_frame,
            "offset_frames": offset_frames,
        }
        analysis_window = {
            "frame_start": analysis_start,
            "frame_end": analysis_end,
            "sample_rate": sample_rate,
        }
        run_button = self.safe_bounds("analysis.run")
        require(run_button is not None and run_button.get("visible") is True and
                run_button.get("enabled") is True,
                "real offline reference analysis control was not available")
        self.click_ui("analysis.run")

        def reference_viewer_ready() -> dict[str, Any] | None:
            panel = self.read("analysis.panel", "busy", "complete", "problem")
            if panel.get("problem"):
                raise AssertionError("real reference analysis UI reported a provider failure")
            if panel.get("complete") is not True or panel.get("busy") is True:
                return None
            bounds = self.safe_bounds("analysis.viewer")
            if not bounds or bounds.get("visible") is not True:
                return None
            viewer = self.read("analysis.viewer", "loaded", "timed")
            return viewer if viewer.get("loaded") is True and viewer.get("timed") is True else None

        self.wait_for("real reference analysis image loaded with a timed axis",
                      reference_viewer_ready, timeout=120)
        self.click_ui("analysis.image")
        self.dbg("waitFrame", timeoutMs=2000)
        marker_value = self.read("analysis.viewer", "marker").get("marker")
        require(isinstance(marker_value, (int, float)) and not isinstance(marker_value, bool) and
                math.isfinite(float(marker_value)) and float(marker_value).is_integer(),
                "real analysis.image click did not set an integer viewer marker")
        marker_frame = int(marker_value)
        reference_range_start = analysis_start + offset_frames
        reference_range_end = analysis_end + offset_frames
        require(reference_range_start == reference_tone_start and
                reference_range_start <= marker_frame < reference_range_end and
                marker_frame != reference_frame,
                "viewer marker was not in the offset-adjusted reference-result frame range")
        expected_reference["marker_frame"] = marker_frame

        state = self.user_state(client)
        require(self.invariant_state(state) == self.invariant_state(before),
                "offline analysis or image marker changed branch, transport, or selection")
        marker_sequence, marker_event = self.wait_monitor_snapshot(
            client, branch="main", revision=revision,
            after_sequence=first_sequence, expected_reference=expected_reference,
            expected_review=analysis_window)
        self.validate_snapshot_event(
            marker_event, project=project, branch="main", revision=revision,
            expected_epoch=epoch, state=state)
        marker_context = marker_event.get("reference_context")
        require(isinstance(marker_context, dict) and
                all(marker_context.get(key) == value
                    for key, value in expected_reference.items()) and
                marker_context.get("marker_frame") == marker_value and
                analysis_window == marker_event.get("review_window"),
                "fresh authorized snapshot marker did not match the timed viewer/reference window")
        require(marker_event.get("frame_start") == first_event.get("frame_start") and
                marker_event.get("frame_end") == first_event.get("frame_end"),
                "reference analysis window overwrote loop-derived frame boundaries")

        review_start, review_end = 1024, 4096
        if (first_event.get("frame_start"), first_event.get("frame_end")) == (
                review_start, review_end):
            review_end += 1
        self.set_numeric_ui_field("analysis.start", review_start)
        self.set_numeric_ui_field("analysis.end", review_end)
        expected_review = {
            "frame_start": review_start,
            "frame_end": review_end,
            "sample_rate": sample_rate,
        }
        compare_button = self.safe_bounds("analysis.compare")
        require(compare_button is not None and compare_button.get("visible") is True and
                compare_button.get("enabled") is True,
                "independent ReviewDock frame window was not valid")
        self.click_ui("analysis.compare")

        review_state = self.user_state(client)
        require(self.invariant_state(review_state) == self.invariant_state(before),
                "selecting the independent ReviewDock range changed transport or selection")
        reference_sequence, reference_event = self.wait_monitor_snapshot(
            client, branch="main", revision=revision,
            after_sequence=marker_sequence, expected_reference=expected_reference,
            expected_review=expected_review)
        self.validate_snapshot_event(
            reference_event, project=project, branch="main", revision=revision,
            expected_epoch=epoch, state=review_state)
        final_context = reference_event.get("reference_context")
        require(isinstance(final_context, dict) and
                all(final_context.get(key) == value
                    for key, value in expected_reference.items()),
                "final studio_snapshot lost the current reference alignment or picked marker")
        review = reference_event.get("review_window")
        require(isinstance(review, dict) and
                all(review.get(key) == value for key, value in expected_review.items()),
                "studio_snapshot review_window did not preserve the independent ReviewDock range")
        require((review_start, review_end) !=
                (first_event.get("frame_start"), first_event.get("frame_end")),
                "test ReviewDock range must differ from loop-derived frame bounds")
        require(reference_event.get("frame_start") == first_event.get("frame_start") and
                reference_event.get("frame_end") == first_event.get("frame_end"),
                "independent ReviewDock range overwrote loop-derived frame boundaries")
        self.verify_unshared_monitor_denial(no_monitor_client)
        after = self.user_state(client)
        require(self.invariant_state(after) == self.invariant_state(before),
                "monitor polling or reference projection changed branch, transport, or selection")
        self.record("gateway_monitor_studio_snapshot", {
            "authorized_method_advertised": True,
            "unshared_method_unadvertised_and_denied_after_marker": True,
            "current_project_branch_revision_epoch_checked": True,
            "fixed_tempo_loop_frames_checked_independently_of_review_window": True,
            "selected_track_clip_and_transport_fields_checked": True,
            "reference_alignment_pair_and_offset_checked": True,
            "real_reference_analysis_and_timed_viewer_loaded": True,
            "named_analysis_image_click_set_the_viewer_marker": True,
            "authorized_snapshot_marker_matches_viewer_in_offset_reference_range": True,
            "independent_review_window_has_its_own_frame_bounds_and_sample_rate": True,
            "privacy_allowlist_no_path_or_authority_fields": True,
            "analysis_marker_poll_did_not_change_transport_or_selection": True,
            "snapshot_sequence_advanced": reference_sequence > marker_sequence > first_sequence,
        })
        return marker_frame, expected_reference, expected_review

    def verify_monitor_revoke_reissue(
            self, peer: tuple[str, Path, DivisiClient, str], project: dict[str, Any],
            revision: str, expected_epoch: int,
            expected_reference: Mapping[str, Any],
            expected_review: Mapping[str, Any]) -> None:
        revoked_id, _, revoked_client, identity = peer
        try:
            revoked_client.monitor(limit=1)
        except (DivisiError, OSError):
            # verify_live_revoke has already checked the stale reconnect rejection;
            # either protocol denial or socket closure means this old session got no events.
            pass
        else:
            raise AssertionError("revoked shared-monitor session still polled gateway events")

        replacement_id, replacement_file, caps = self.issue_grant(
            identity, reads=["main"], monitor=True, label="focus-peer-reissue")
        require(replacement_id != revoked_id,
                "replacement grant reused the revoked shared-monitor grant ID")
        require(caps.get("sharedMonitor") is True,
                "replacement trusted grant did not reissue sharedMonitor")
        replacement = self.connect_grant(identity, replacement_file)
        require(replacement.supports("gateway.monitor.poll") is True,
                "reissued monitor grant did not negotiate monitor.poll")
        state = self.user_state(replacement)
        sequence, snapshot = self.wait_monitor_snapshot(
            replacement, branch="main", revision=revision,
            expected_reference=expected_reference, expected_review=expected_review)
        self.validate_snapshot_event(snapshot, project=project, branch="main",
                                     revision=revision, expected_epoch=expected_epoch,
                                     state=state)

        context = snapshot.get("reference_context")
        require(isinstance(context, dict) and
                all(context.get(key) == value for key, value in expected_reference.items()),
                "reissued authorized client did not receive the current aligned marker snapshot")
        after = self.user_state(replacement)
        require(self.invariant_state(after) == self.invariant_state(state),
                "reissued monitor.poll changed transport or selection")
        self.revoke_grant(replacement_id)
        self.verify_live_revoke(replacement_id, replacement_file, replacement, identity)
        self.record("gateway_monitor_revoke_reissue_isolation", {
            "revoked_session_poll_denied": True,
            "new_grant_separately_advertised_and_polled": True,
            "reissued_snapshot_matches_current_marker_and_review_bounds": True,
            "reissued_snapshot_sequence_positive": sequence > 0,
            "reissued_session_revoked_cleanly": True,
        })

    def create_candidate(self, client: DivisiClient, main_revision: str) -> tuple[str, str]:
        result = client.branch(self.candidate_branch, from_revision=main_revision,
                               idempotency_key="a14-branch-" + self.run_id)
        head = str(result.get("head_revision", ""))
        require(head == main_revision, "private candidate did not start from main")
        staged = client.edit(self.candidate_branch, head, [{
            "op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
            "value": 11500.0, "unit": "Hz",
        }], label="A14 isolated candidate fixture", idempotency_key="a14-edit-" + self.run_id)
        transaction = str(staged.get("transaction_id", ""))
        require(bool(transaction), "private candidate edit did not return a transaction")
        first_revision = str(client.commit(
            self.candidate_branch, transaction, head,
            idempotency_key="a14-commit-first-" + self.run_id).get("revision", ""))
        require(bool(first_revision) and first_revision != main_revision,
                "private candidate first commit omitted a distinct revision")
        second_stage = client.edit(self.candidate_branch, first_revision, [{
            "op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
            "value": 11000.0, "unit": "Hz",
        }], label="A14 historical rewind guard fixture", idempotency_key="a14-edit-second-" + self.run_id)
        second_transaction = str(second_stage.get("transaction_id", ""))
        require(bool(second_transaction), "private candidate second edit did not stage")
        candidate_revision = str(client.commit(
            self.candidate_branch, second_transaction, first_revision,
            idempotency_key="a14-commit-second-" + self.run_id).get("revision", ""))
        require(bool(candidate_revision) and candidate_revision != first_revision,
                "private candidate second commit did not create a historical base")
        require(str(client.inspect(branch="main", object="summary").get("data", {}).get("revision", ""))
                == main_revision, "creating a private candidate changed main")
        return first_revision, candidate_revision

    def verify_no_rewind_historical_branch(self, client: DivisiClient,
                                           historical_revision: str,
                                           candidate_head: str) -> None:
        require(client.supports("rewind") is not True,
                "grant without rewind advertised the historical-branch method")
        history = client.history(self.candidate_branch, limit=1000).get("revisions", [])
        revisions = {str(item.get("revision", "")) for item in history if isinstance(item, dict)}
        require(historical_revision in revisions and historical_revision != candidate_head,
                "rewind fixture is not an accessible historical candidate revision")
        before = sorted(item.get("name") for item in client.branches().get("branches", [])
                        if isinstance(item, dict))
        self.check_denied("branch_from_historical_revision_without_rewind", lambda: client.branch(
            "a14-no-rewind-escape-" + self.run_id.replace("-", ""),
            from_revision=historical_revision,
            idempotency_key="a14-no-rewind-escape-" + self.run_id))
        after = sorted(item.get("name") for item in client.branches().get("branches", [])
                       if isinstance(item, dict))
        require(after == before, "historical branch creation bypassed missing rewind permission")
        self.record("branch_from_historical_revision_requires_rewind", {
            "historical_revision_readable": True, "rewind_not_granted": True,
            "branch_creation_denied": True, "visible_branches_unchanged": True,
        })

    def verify_readonly_denials(self, client: DivisiClient, main_revision: str,
                                candidate_revision: str) -> None:
        operation = [{"op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
                      "value": 10000.0, "unit": "Hz"}]
        self.check_denied("sdk_edit_main", lambda: client.edit(
            "main", main_revision, operation, idempotency_key="a14-deny-edit-main-" + self.run_id))
        self.check_denied("sdk_edit_candidate", lambda: client.edit(
            self.candidate_branch, candidate_revision, operation,
            idempotency_key="a14-deny-edit-candidate-" + self.run_id))
        self.check_denied("sdk_merge_main", lambda: client.merge(
            self.candidate_branch, candidate_revision, "main", main_revision,
            base_revision=main_revision, selections=[], idempotency_key="a14-deny-merge-" + self.run_id))
        self.check_denied("sdk_create_candidate", lambda: client.branch(
            "a14-deny-new-" + self.run_id.replace("-", ""), from_revision=main_revision,
            idempotency_key="a14-deny-branch-" + self.run_id))
        self.check_denied("sdk_render_without_grant", lambda: client.render(
            branch="main", revision=main_revision, start_frame=0, end_frame=480,
            name="A14-not-authorized"))
        require(not self.outside_export_dir.exists() and not self.approved_export_dir.exists(),
                "unprivileged render attempt created an export directory or file")
        self.record("no_render_scope_created_no_export", {
            "render_denied_without_grant": True, "outside_directory_absent": True,
            "approved_directory_absent": True, "destination_controlled_by_gateway": True,
        })
        self.check_denied("sdk_execute_without_grant", lambda: client.raw(
            "execute", {"branch": self.candidate_branch, "base_revision": candidate_revision,
             "source": SAFE_SCRIPT, "context": {}}))
        self.check_denied("sdk_chunk_without_media_capability", lambda: client.raw(
            "media.chunk", {"job_id": "a14-unknown-job", "artifact_id": "a14-unknown-artifact",
             "offset": 0, "max_bytes": 1024}), allow_not_found=True)

    def verify_cli_mcp(self, reader_file: Path, main_revision: str) -> None:
        code, response = self.run_cli(self.reader_identity, reader_file,
                                      ["inspect", "--branch", "main", "--revision", main_revision,
                                       "--object", "summary"])
        require(code == 0 and isinstance(response, dict), "actual CLI could not inspect authorized main")
        code, response = self.run_cli(self.reader_identity, reader_file,
                                      ["edit", "--branch", "main", "--base-revision", main_revision,
                                       "--idempotency-key", "a14-cli-deny-" + self.run_id,
                                       "--ops", json.dumps([{"op": "parameter.set",
                                                             "target": "demo.chord_bus.filter/cutoff",
                                                             "value": 10000.0, "unit": "Hz"}])])
        require(code != 0 and isinstance(response, dict) and "error" in response,
                "actual CLI read-only edit of main unexpectedly succeeded")
        self.record("actual_cli_read_and_denial", {"inspect": True, "edit_denied": True,
                                                    "edit_code": response.get("error", {}).get("code")})
        code, merge_response = self.run_cli(
            self.reader_identity, reader_file,
            ["merge", "--source-branch", self.candidate_branch,
             "--source-revision", self.candidate_revision, "--target-branch", "main",
             "--expected-head", main_revision, "--base-revision", main_revision,
             "--selections", "[]", "--idempotency-key", "a14-cli-merge-deny-" + self.run_id])
        require(code != 0 and isinstance(merge_response, dict) and "error" in merge_response,
                "actual CLI read-only merge into main unexpectedly succeeded")
        self.record("actual_cli_merge_denied", {"merge_denied": True,
                                                "error_code": merge_response.get("error", {}).get("code")})
        self.record("actual_mcp_read_and_denial",
                    self.run_mcp_probe(self.reader_identity, reader_file, main_revision))
        mismatch = self.run_cli(self.reader_identity + "-wrong", reader_file,
                                ["inspect", "--branch", "main", "--object", "summary"])
        require(mismatch[0] != 0, "grant bound to one identity was accepted for another identity")
        self.record("cli_grant_identity_binding", {"mismatched_identity_rejected": True})

    def verify_metrics_only(self, client: DivisiClient, *, main_revision: str) -> dict[str, Any] | None:
        if client.supports("analyze") is not True:
            self.evidence["optional_modes"].append({"mode": "metrics_only_analyze", "status": "not_advertised"})
            if client.supports("observe") is True:
                try:
                    submission = client.observe(branch="main", revision=main_revision,
                                                view="arrangement", width=320, height=240,
                                                start_beat=0, duration_beats=4)
                except DivisiError as error:
                    code, rpc_code = auth_error(error)
                    self.record("no_image_observe_denied", {"code": code, "rpc_code": rpc_code})
                else:
                    try:
                        result = self.poll_job(client, submission, label="no-image observe")
                    except (DivisiError, AssertionError) as error:
                        code, rpc_code = auth_error(error)
                        self.record("no_image_observe_not_delivered", {
                            "code": code, "rpc_code": rpc_code,
                        })
                    else:
                        assert_no_media_path(result, "no-image observer")
                        require(result.get("heard") is not True,
                                "no-image observation invented human perception")
                        modalities = result.get("modality_activity", {})
                        if isinstance(modalities, dict):
                            require(modalities.get("image") not in
                                    {"local_reference_provided", "chunks_delivered"},
                                    "no-image client was recorded as receiving image media")
            return None
        submission = client.analyze(branch="main", revision=main_revision,
                                    start_frame=0, end_frame=4800, signal={"kind": "master"},
                                    outputs=["metrics"], views=[])
        result = self.poll_job(client, submission, label="A14 metrics-only analysis")
        assert_no_media_path(result, "metrics-only analysis")
        modality = result.get("modality_activity", {})
        require(isinstance(modality, dict) and modality.get("metrics") == "metrics_only",
                "metrics-only analysis did not explicitly report its modality")
        require(result.get("heard") is False, "analysis must not invent that a client heard media")
        require("audio" not in result.get("artifacts", []) and
                not any(isinstance(item, dict) and str(item.get("mime_type", "")).startswith("audio/")
                        for item in result.get("artifacts", [])),
                "metrics-only analysis unexpectedly returned an audio artifact")
        self.verify_activity_capability(
            self.reader_identity, "observation.get", expected_audio=False,
            expected_delivery="metrics_only", source_method="analyze",
            expected_stage="resultDelivered")
        return result

    def verify_no_audio_media_denials(self, client: DivisiClient, main_revision: str,
                                     metrics_result: dict[str, Any] | None) -> None:
        if client.supports("analyze") is True:
            submission: dict[str, Any] | None = None
            try:
                submission = client.analyze(branch="main", revision=main_revision,
                                            start_frame=0, end_frame=4800, signal={"kind": "master"},
                                            outputs=["audio"], views=[])
                result = self.poll_job(client, submission, label="unauthorized no-audio output")
                assert_no_media_path(result, "no-audio analysis")
                require(result.get("heard") is False, "no-audio result must not claim to be heard")
                modality = result.get("modality_activity", {})
                if isinstance(modality, dict):
                    require(modality.get("audio") not in {"local_reference_provided", "chunks_delivered"},
                            "no-audio client was granted audio delivery")
                artifacts = result.get("artifacts", [])
                if isinstance(artifacts, list):
                    audio_ids = [item.get("artifact_id") for item in artifacts
                                 if isinstance(item, dict) and str(item.get("mime_type", "")).startswith("audio/")]
                    if audio_ids:
                        job_id = str(result.get("observation_id") or result.get("job_id") or
                                     submission.get("observation_id") or submission.get("job_id") or "")
                        self.check_denied("sdk_chunk_no_audio_artifact", lambda: client.raw(
                            "media.chunk", {"job_id": job_id, "artifact_id": audio_ids[0],
                             "offset": 0, "max_bytes": 1024}), allow_not_found=True)
            except DivisiError as error:
                code, rpc_code = auth_error(error)
                require(code in DENIED_CODES or rpc_code in DENIED_CODES,
                        "audio output request failed for a non-capability reason")
                self.record("no_audio_output_denied", {"code": code, "rpc_code": rpc_code})
        else:
            self.check_denied("sdk_listen_without_audio", lambda: client.listen(
                branch="main", revision=main_revision, signal="master", duration_seconds=0.1,
                sample_rate=48000, format="float32"))
        self.check_denied("sdk_chunk_without_audio", lambda: client.raw(
            "media.chunk", {"job_id": "a14-no-audio-job", "artifact_id": "a14-audio-artifact",
             "offset": 0, "max_bytes": 1024}), allow_not_found=True)

    def verify_render_and_execute(self, worker: DivisiClient, candidate_revision: str,
                                  main_revision: str, caps: dict[str, bool], *,
                                  identity: str, render_branch: str | None = None,
                                  render_revision: str | None = None,
                                  render_name: str = "A14-approved-tiny",
                                  test_invalid_path: bool = False) -> None:
        render_branch = render_branch or self.candidate_branch
        render_revision = render_revision or candidate_revision
        approved = self.approved_export_dir
        outside = self.outside_export_dir
        require(not outside.exists(), "outside export directory unexpectedly exists")
        before_main = str(worker.inspect(branch="main", object="summary").get("data", {}).get("revision", ""))
        require(before_main == main_revision, "main head changed before authorized jobs")
        if caps.get("render") is True:
            require(approved.is_dir() and approved.is_absolute() and
                    not approved.is_relative_to(self.private),
                    "trusted export directory is not an existing external sibling")
            before_render_head = str(worker.inspect(branch=render_branch, object="summary")
                                     .get("data", {}).get("revision", ""))
            require(before_render_head == render_revision,
                    "render base does not match its explicit branch revision")

        if caps.get("render") is True:
            require(worker.supports("render") is True,
                    "UI-selected render scope did not enable the SDK render method")
            before_entries = {path.name for path in approved.iterdir()}
            submission = worker.render(
                branch=render_branch, revision=render_revision, start_frame=0, end_frame=4800,
                name=render_name, tail={"mode": "none"},
                idempotency_key="a14-render-" + render_name + "-" + self.run_id)
            require(isinstance(submission, dict) and submission.get("accepted") is True,
                    "authorized render did not return an accepted asynchronous job")
            job_id = submission.get("observation_id") or submission.get("job_id")
            require(isinstance(job_id, str) and bool(job_id),
                    "authorized render submission omitted its job identity")
            self.record("authorized_render_job_accepted", {"accepted": True, "job_id_present": True})
            result = self.poll_job(worker, submission, label="A14 authorized tiny render")
            assert_no_media_path(result, "path-free authorized render result")
            assert_no_authority_or_path_fields(
                result, "authorized render result",
                (self.private, self.gateway_dir, approved, outside))
            require(result.get("published") is True and result.get("revision") == render_revision,
                    "authorized tiny render was not published from its pinned revision")
            require(result.get("name") == render_name, "render changed the caller's safe name")
            artifacts = result.get("artifacts", [])
            artifact_count = result.get("artifact_count")
            require(isinstance(artifacts, list) and artifacts and
                    isinstance(artifact_count, int) and not isinstance(artifact_count, bool) and
                    artifact_count >= len(artifacts),
                    "authorized tiny render returned no bounded published artifact summary")
            if result.get("artifacts_truncated") is False:
                require(artifact_count == len(artifacts),
                        "untruncated render artifact count did not match its safe summary")
            artifact_names: set[str] = set()
            for item in artifacts:
                require(isinstance(item, dict) and isinstance(item.get("file_name"), str),
                        "render artifact summary did not use a safe child filename")
                basename = item["file_name"]
                require(basename not in {"", ".", ".."} and Path(basename).name == basename and
                        "/" not in basename and "\\" not in basename and not Path(basename).is_absolute(),
                        "render summary returned a path instead of a child basename")
                require(isinstance(item.get("frames"), int) and item["frames"] > 0 and
                        isinstance(item.get("sample_rate"), int) and item["sample_rate"] > 0,
                        "render artifact summary omitted its bounded shape")
                if item.get("kind") != "midi":
                    require(item.get("channels") == 2,
                            "audio render summary omitted its stereo shape")
                artifact_names.add(basename)
            after_entries = {path.name for path in approved.iterdir()}
            created = after_entries - before_entries
            require(created == {render_name},
                    "published render did not create exactly its approved output directory")
            output_directory = approved / render_name
            directory_info = output_directory.lstat()
            require(stat.S_ISDIR(directory_info.st_mode) and not stat.S_ISLNK(directory_info.st_mode) and
                    directory_info.st_uid == os.geteuid(),
                    "approved render output was not an owner-owned real directory")
            artifact_files = {path.name for path in output_directory.iterdir() if path.is_file()}
            names_matched = artifact_names.issubset(artifact_files)
            self.record("render_artifact_file_presence", {
                "approved_new_directory_count": len(created),
                "summary_artifact_count": len(artifact_names),
                "summary_names_matched": names_matched,
                "directory_contains_files": bool(artifact_files),
            })
            require(artifact_names and names_matched,
                    "published artifacts were not written under the approved directory")
            for basename in artifact_names:
                info = (output_directory / basename).lstat()
                require(stat.S_ISREG(info.st_mode) and info.st_uid == os.geteuid() and info.st_size > 0,
                        "approved render output was not a non-empty owner-owned regular file")
            require(not outside.exists() or not any(outside.rglob("*")),
                    "render wrote outside the UI-approved directory")
            main_after_render = str(worker.inspect(branch="main", object="summary")
                                    .get("data", {}).get("revision", ""))
            render_head_after = str(worker.inspect(branch=render_branch, object="summary")
                                    .get("data", {}).get("revision", ""))
            require(main_after_render == main_revision and render_head_after == render_revision,
                    "authorized render changed a project branch head")
            self.verify_activity_capability(
                identity, "observation.get", expected_audio=False,
                source_method="render", expected_stage="resultDelivered")
            self.record("authorized_tiny_render_in_approved_directory", {
                "accepted_job_completed": True, "published": True,
                "artifact_count": artifact_count, "safe_basenames_only": True,
                "approved_directory_only": True, "outside_directory_unchanged": True,
                "project_heads_unchanged": True,
            })
            if test_invalid_path:
                before_invalid = {path.name for path in approved.iterdir()}
                failure = require_rejected("render_path_traversal", lambda: worker.render(
                    branch=render_branch, revision=render_revision, start_frame=0,
                    end_frame=4800, name="../outside/A14-escape", tail={"mode": "none"},
                    idempotency_key="a14-invalid-render-" + self.run_id))
                after_invalid = {path.name for path in approved.iterdir()}
                require(after_invalid == before_invalid and
                        (not outside.exists() or not any(outside.rglob("*"))),
                        "invalid render traversal created an outside or approved file")
                self.record("authorized_render_rejects_path_traversal", failure)
        else:
            require(worker.supports("render") is not True,
                    "render method appeared without its selected trusted grant")
            self.evidence["optional_modes"].append({"mode": "render", "status": "not_selected"})

        if caps.get("execute") is True:
            require(worker.supports("execute") is True,
                    "UI-selected execute=true scope did not enable the SDK method")
            before_summary = worker.inspect(branch=self.candidate_branch, object="summary").get("data", {})
            candidate_before = str(before_summary.get("revision", ""))
            require(candidate_before == candidate_revision,
                    "script base is not the authorized pinned non-main revision")
            candidate_snapshot_before = worker.inspect(
                branch=self.candidate_branch, revision=candidate_before, object="project").get("data", {})
            history_before = worker.history(self.candidate_branch, limit=1000).get("revisions", [])
            submission = worker.execute(
                branch=self.candidate_branch, base_revision=candidate_before,
                source=SAFE_SCRIPT, context={},
                idempotency_key="a14-execute-" + self.run_id)
            require(isinstance(submission, dict) and submission.get("accepted") is True,
                    "authorized execute did not return an accepted asynchronous job")
            job_id = submission.get("observation_id") or submission.get("job_id")
            require(isinstance(job_id, str) and bool(job_id),
                    "authorized execute submission omitted its job identity")
            self.record("authorized_execute_job_accepted", {"accepted": True, "job_id_present": True})
            proposal = self.poll_job(worker, submission, label="A14 isolated script proposal")
            assert_no_media_path(proposal, "path-free script proposal result")
            assert_no_authority_or_path_fields(
                proposal, "script proposal result",
                (self.private, self.gateway_dir, approved, outside))
            require(proposal.get("base_revision") == candidate_before and
                    proposal.get("published") is False,
                    "sandbox proposal lost its pinned revision or attempted publication")
            ops = proposal.get("proposed_ops")
            require(isinstance(ops, list) and len(ops) == 1 and
                    proposal.get("operation_count") == 1,
                    "sandbox did not return exactly one validated proposal")
            operation = ops[0]
            require(isinstance(operation, dict) and operation.get("op") == "parameter.set" and
                    operation.get("target") == "demo.chord_bus.filter/cutoff" and
                    operation.get("value") == 10000.0 and operation.get("unit") == "Hz",
                    "sandbox proposal did not match the static safe one-op fixture")
            require("transaction_id" not in proposal and "revision" not in proposal,
                    "script execution implicitly staged or published its proposal")
            candidate_after_summary = worker.inspect(
                branch=self.candidate_branch, object="summary").get("data", {})
            candidate_after = str(candidate_after_summary.get("revision", ""))
            candidate_snapshot_after = worker.inspect(
                branch=self.candidate_branch, revision=candidate_after, object="project").get("data", {})
            history_after = worker.history(self.candidate_branch, limit=1000).get("revisions", [])
            main_after = str(worker.inspect(branch="main", object="summary").get("data", {}).get("revision", ""))
            require(candidate_after == candidate_before and main_after == main_revision and
                    digest_json(candidate_snapshot_after) == digest_json(candidate_snapshot_before) and
                    len(history_after) == len(history_before),
                    "execute wrote/staged operations instead of returning proposals")
            self.verify_activity_capability(
                identity, "observation.get", expected_audio=False,
                source_method="execute", expected_stage="resultDelivered")
            self.record("isolated_script_proposal_without_project_write", {
                "accepted_job_completed": True, "proposal_count": len(ops),
                "pinned_revision_unchanged": True, "candidate_snapshot_unchanged": True,
                "candidate_history_unchanged": True, "main_revision_unchanged": True,
            })
        else:
            require(worker.supports("execute") is not True,
                    "script method appeared without an explicit execute=true scope")
            self.record("script_preflight_disabled_without_write_scope", {
                "execute_not_advertised": True, "render_provider_available": worker.supports("render") is True,
            })

    def verify_chunk_integrity(self, media_client: DivisiClient,
                              main_revision: str) -> tuple[str, str]:
        submission = media_client.analyze(branch="main", revision=main_revision,
                                          start_frame=0, end_frame=4800, signal={"kind": "master"},
                                          outputs=["audio"], views=[])
        result = self.poll_job(media_client, submission, label="authorized inline audio")
        assert_no_media_path(result, "inline audio descriptor")
        artifacts = result.get("artifacts", [])
        audio = next((item for item in artifacts if isinstance(item, dict) and
                      str(item.get("mime_type", "")).startswith("audio/")), None)
        require(isinstance(audio, dict) and isinstance(audio.get("artifact_id"), str),
                "authorized inline-media analysis omitted server-issued audio artifact ID")
        job_id = str(result.get("observation_id") or result.get("job_id") or
                     submission.get("observation_id") or submission.get("job_id") or "")
        require(bool(job_id), "authorized audio artifact has no canonical job identity")
        sha = hashlib.sha256()
        offset = 0
        count = 0
        sizes: list[int] = []
        full_digest = str(audio.get("sha256", ""))
        for chunk in media_client.iter_media_artifact(job_id, str(audio["artifact_id"]),
                                                      max_bytes=4096, max_total_bytes=2 * 1024 * 1024):
            require(chunk.offset == offset, "media chunk offset was not contiguous")
            require(1 <= chunk.chunk_bytes <= 4096, "media chunk exceeded negotiated bounded size")
            require(chunk.job_id == job_id and chunk.artifact_id == audio["artifact_id"],
                    "media chunk was not bound to the requested artifact")
            require(chunk.sha256 == full_digest, "media chunk repeated an inconsistent full-artifact hash")
            require(chunk.next_offset == chunk.offset + len(chunk.data), "media chunk next offset was invalid")
            sha.update(chunk.data)
            offset = chunk.next_offset
            count += 1
            sizes.append(chunk.chunk_bytes)
            if chunk.done:
                break
        require(count >= 2, "chunk integrity test did not cover multiple bounded chunks")
        require(sha.hexdigest() == full_digest, "reassembled audio artifact SHA-256 mismatch")
        require(offset == audio.get("bytes"), "reassembled chunk length differs from descriptor bytes")
        require(result.get("heard") is False, "chunk delivery must not claim a client heard audio")
        modality = result.get("modality_activity", {})
        require(isinstance(modality, dict), "authorized media result omitted explicit modality activity")
        self.verify_activity_capability(
            self.media_identity, "media.chunk", expected_audio=True,
            expected_delivery="chunks_delivered", source_method="analyze",
            expected_stage="resultDelivered")
        self.record("authorized_inline_media_chunk_integrity", {
            "chunk_count": count, "byte_count": offset, "sha256_verified": True,
            "each_chunk_bounded": True, "heard": False,
        })
        return job_id, str(audio["artifact_id"])

    def verify_local_image_reference(self, client: DivisiClient, identity: str,
                                     main_revision: str) -> None:
        submission = client.observe(branch="main", revision=main_revision,
                                    view="arrangement", width=320, height=240,
                                    start_beat=0, duration_beats=4)
        result = self.poll_job(client, submission, label="image-only local reference")
        job_id = str(submission.get("observation_id") or submission.get("job_id") or "")
        require(bool(job_id), "image observation omitted its canonical job identity")

        def descriptors(value: Any) -> list[dict[str, Any]]:
            found: list[dict[str, Any]] = []
            if isinstance(value, dict):
                mime = value.get("mime_type", value.get("mime", ""))
                if isinstance(mime, str) and mime.startswith(("audio/", "image/")):
                    found.append(value)
                for child in value.values():
                    found.extend(descriptors(child))
            elif isinstance(value, list):
                for child in value:
                    found.extend(descriptors(child))
            return found

        image = next((item for item in descriptors(result)
                      if item.get("mime_type", item.get("mime", "")) == "image/png" and
                      isinstance(item.get("artifact_id"), str)), None)
        require(isinstance(image, dict) and isinstance(image.get("path"), str),
                "image-only local-reference job did not return its authorized PNG path")
        image_path = Path(image["path"])
        require(image_path.is_absolute(), "authorized PNG reference was not an absolute local path")
        try:
            image_status = image_path.lstat()
            with image_path.open("rb") as image_stream:
                png_signature = image_stream.read(8)
        except OSError as error:
            raise AssertionError("authorized PNG reference does not exist or cannot be read") from error
        require(stat.S_ISREG(image_status.st_mode) and image_status.st_size >= 8 and
                png_signature == b"\x89PNG\r\n\x1a\n",
                "authorized image reference is not an existing PNG file")
        require(not any(str(item.get("mime_type", item.get("mime", ""))).startswith("audio/") and
                        isinstance(item.get("path"), str)
                        for item in descriptors(result)),
                "image-only grant received an audio local reference")
        modality = result.get("modality_activity", {})
        require(isinstance(modality, dict) and
                modality.get("image") == "local_reference_provided" and
                modality.get("audio") not in {"local_reference_provided", "chunks_delivered"},
                "image-only job did not report MIME-specific local-reference delivery")
        require(modality.get("heard") is False,
                "image observation must not claim that a human heard audio")

        status = client.observation_status(job_id)
        require(isinstance(status, dict) and status.get("state") == "completed",
                "image-only result status did not report completion")
        status_result = status.get("result", {})
        require(not any(str(item.get("mime_type", item.get("mime", ""))).startswith("audio/") and
                        isinstance(item.get("path"), str)
                        for item in descriptors(status_result)),
                "image-only status response exposed an audio reference")
        activity = self.verify_activity_capability(
            identity, "observation.get", expected_audio=False,
            expected_delivery="local_reference_provided", source_method="observe",
            expected_stage="resultDelivered")
        capabilities = activity.get("capabilities", {})
        delivery = activity.get("delivery", {})
        require(isinstance(capabilities, dict) and capabilities.get("image") is True and
                capabilities.get("localFileRefs") is True and
                capabilities.get("inlineMedia") is False,
                "image reference activity did not report image-only local-reference negotiation")
        require(isinstance(delivery, dict) and
                delivery.get("image") == "local_reference_provided" and
                delivery.get("audio") not in {"local_reference_provided", "chunks_delivered"},
                "trusted activity did not specifically attribute image reference delivery")
        require(activity.get("heard") is False and modality.get("heard") is False,
                "image result or activity claimed human audio perception")
        self.record("image_only_local_reference_delivery", {
            "actual_observation_job_completed": True,
            "image_path_authorized": True, "image_png_signature_verified": True,
            "audio_path_absent": True, "heard": False,
        })

    def user_state(self, client: DivisiClient) -> dict[str, Any]:
        project = self.sdk_project(client, branch="main")
        track_ids = [str(track.get("id", "")) for track in project.get("tracks", []) if track.get("id")]
        return self.a07_user_state(client, track_ids)

    @staticmethod
    def invariant_state(state: Mapping[str, Any]) -> dict[str, Any]:
        transport = state.get("transport", {})
        controller = state.get("controller_project", {})
        return {
            "branch": controller.get("branchName"),
            "revision": controller.get("revisionId"),
            "playing": transport.get("playing"),
            "playhead": transport.get("playheadQuarterNotes"),
            "loopEnabled": transport.get("loopEnabled"),
            "loopStart": transport.get("loopStartQuarterNotes"),
            "loopEnd": transport.get("loopEndQuarterNotes"),
            "selectedTracks": state.get("selected_tracks"),
            "selectedClips": state.get("selected_clip_ids"),
            "pianoClip": state.get("piano_clip_id"),
            "selectedNotes": state.get("piano_selected_note_ids"),
        }

    def verify_opt_in_focus(self, client: DivisiClient, main_revision: str,
                            project: dict[str, Any], enabled: bool,
                            peer: tuple[str, Path, DivisiClient, str] | None = None) -> int | None:
        if not enabled or client.supports("gateway.focus") is not True:
            self.evidence["optional_modes"].append({"mode": "focus_follow", "status": "not_available"})
            return None
        before = self.user_state(client)
        require(before.get("transport", {}).get("playing") is False,
                "focus invariant requires stopped transport")
        rate = int(project.get("sample_rate", 48000))
        tempo_points = sorted(project.get("tempo_map", []), key=lambda item: qn(item.get("at")))
        bpm = float(tempo_points[0].get("bpm", 120.0)) if tempo_points else 120.0
        start_frame = int(8.0 * 60.0 / bpm * rate)
        end_frame = int(12.0 * 60.0 / bpm * rate)
        peer_start_frame = int(16.0 * 60.0 / bpm * rate)
        peer_end_frame = int(20.0 * 60.0 / bpm * rate)
        before_view = self.read("timeline.arrange", "visibleStartQuarterNotes", "pixelsPerQuarter", "width")
        viewport_before = float(before_view.get("visibleStartQuarterNotes", 0.0))
        client.focus(branch="main", revision=main_revision, start_frame=start_frame,
                     end_frame=end_frame)
        if peer is not None:
            _, _, peer_client, peer_identity = peer
            require(peer_client.supports("gateway.focus") is True,
                    "second authorized focus client did not receive the shared-monitor method")
            peer_client.focus(branch="main", revision=main_revision,
                              start_frame=peer_start_frame, end_frame=peer_end_frame)
            self.verify_activity_capability(peer_identity, "gateway.focus", expected_audio=False)
        after_request = self.user_state(client)
        after_request_view = self.read("timeline.arrange", "visibleStartQuarterNotes", "pixelsPerQuarter", "width")
        require(self.invariant_state(after_request) == self.invariant_state(before),
                "unfollowed gateway.focus changed branch, transport, or selection")
        require(float(after_request_view.get("visibleStartQuarterNotes", 0.0)) == viewport_before,
                "gateway.focus moved the viewport before an explicit follow click")
        focus_activity = self.verify_activity_capability(
            self.worker_identity, "gateway.focus", expected_audio=False)
        epoch = focus_activity.get("epoch")
        require(isinstance(epoch, (int, float)) and not isinstance(epoch, bool) and
                math.isfinite(float(epoch)) and float(epoch).is_integer() and epoch >= 0,
                "focus activity did not expose a valid project epoch")
        focus_epoch = int(epoch)
        self.record("shared_focus_waits_for_user_opt_in", {"no_implicit_viewport_change": True})
        was_open = self.read("sidebar.collaboration", "checked").get("checked") is True
        if not was_open:
            self.click_ui("sidebar.collaboration")
        self.click_ui("follow.menu")
        self.wait_for("shared focus presenter menu opened", lambda: (
            item if (item := self.safe_bounds("follow.presenter:0")) and item.get("visible") is True
            and item.get("enabled") is True else None))
        if peer is not None:
            self.wait_for("both authorized focus presenters visible", lambda: (
                item if (item := self.safe_bounds("follow.presenter:1")) and item.get("visible") is True
                and item.get("enabled") is True else None))
        start_qn = start_frame / rate * bpm / 60.0
        end_qn = end_frame / rate * bpm / 60.0
        peer_start_qn = peer_start_frame / rate * bpm / 60.0
        peer_end_qn = peer_end_frame / rate * bpm / 60.0

        def viewport_presenter() -> str | None:
            view = self.read("timeline.arrange", "visibleStartQuarterNotes", "pixelsPerQuarter", "width")
            scale = float(view.get("pixelsPerQuarter", 0.0))
            width = float(view.get("width", 0.0))
            def matches(start: float, end: float) -> bool:
                expected_scale = max(4.0, min(1024.0, width / (end - start)))
                return (abs(float(view.get("visibleStartQuarterNotes", 0.0)) - start) < 0.05 and
                        abs(scale - expected_scale) < 1.0)
            if matches(start_qn, end_qn):
                return "worker"
            if peer is not None and matches(peer_start_qn, peer_end_qn):
                return "peer"
            return None

        worker_following = False
        for presenter_index in range(2 if peer is not None else 1):
            self.click_ui(f"follow.presenter:{presenter_index}")
            selected = self.wait_for("explicit focus presenter viewport selected",
                                     viewport_presenter, timeout=12)
            selected_state = self.user_state(client)
            require(self.invariant_state(selected_state) == self.invariant_state(before),
                    "selecting a focus presenter changed branch, transport, or selection")
            if selected == "worker":
                worker_following = True
                break
            require(peer is not None and selected == "peer",
                    "focus follow selected a presenter outside the authorized two-client set")
            # Presenter order is host-owned; stop the peer candidate and try the
            # next visible presenter rather than assuming list sort order.
            self.click_ui("follow.stop")
            if presenter_index + 1 < 2:
                self.click_ui("follow.menu")
        require(worker_following, "the first grant's focus presenter could not be followed")
        after_follow = self.user_state(client)
        require(self.invariant_state(after_follow) == self.invariant_state(before),
                "opt-in focus-follow changed branch, transport, or selection")
        if peer is not None:
            peer_grant_id, peer_file, peer_client, peer_identity = peer
            race_stop = threading.Event()
            race_started = threading.Event()
            race_first_sent = threading.Event()
            race_sent: list[int] = []

            def publish_peer_race() -> None:
                race_started.set()
                for sequence in range(256):
                    if race_stop.is_set():
                        break
                    try:
                        peer_client.focus(branch="main", revision=main_revision,
                                          start_frame=peer_start_frame, end_frame=peer_end_frame)
                    except (DivisiError, OSError):
                        break
                    race_sent.append(sequence)
                    if sequence == 0:
                        race_first_sent.set()
                    time.sleep(0.005)

            focus_race = threading.Thread(target=publish_peer_race, name="a14-peer-focus-race")
            focus_race.start()
            try:
                require(race_started.wait(timeout=2), "peer focus race did not start")
                require(race_first_sent.wait(timeout=5),
                        "peer focus race did not publish a request before revoke")
                self.revoke_grant(peer_grant_id)
            finally:
                race_stop.set()
                focus_race.join(timeout=5)
            require(not focus_race.is_alive() and bool(race_sent),
                    "peer focus request race did not drain after revoke")
            self.verify_live_revoke(peer_grant_id, peer_file, peer_client, peer_identity)
            self.wait_for("worker focus survives peer grant revoke",
                          lambda: viewport_presenter() == "worker", timeout=12)
            stop_control = self.safe_bounds("follow.stop")
            require(stop_control is not None and stop_control.get("visible") is True and
                    stop_control.get("enabled") is True,
                    "revoking the peer grant incorrectly cleared the remaining client's follow")
            self.click_ui("follow.menu")
            self.wait_for("remaining worker presenter stays available", lambda: (
                item if (item := self.safe_bounds("follow.presenter:0")) and item.get("visible") is True
                and item.get("enabled") is True else None))
            second_presenter = self.safe_bounds("follow.presenter:1")
            require(second_presenter is None or second_presenter.get("visible") is not True,
                    "revoked client presenter remained visible after revoke")
            # Let UI activity delivery drain after the revoke and all in-flight
            # peer RPCs have stopped; a queued stale focus must not reappear.
            time.sleep(0.2)
            second_presenter = self.safe_bounds("follow.presenter:1")
            require(second_presenter is None or second_presenter.get("visible") is not True,
                    "revoked client's queued focus reappeared after the activity drain")
            self.click_ui("follow.menu")
            update_start_frame = int(24.0 * 60.0 / bpm * rate)
            update_end_frame = int(28.0 * 60.0 / bpm * rate)
            client.focus(branch="main", revision=main_revision,
                         start_frame=update_start_frame, end_frame=update_end_frame)
            updated_start = update_start_frame / rate * bpm / 60.0
            updated_end = update_end_frame / rate * bpm / 60.0
            def worker_update_applied() -> bool:
                view = self.read("timeline.arrange", "visibleStartQuarterNotes", "pixelsPerQuarter", "width")
                expected_scale = max(4.0, min(1024.0,
                                    float(view.get("width", 0)) / (updated_end - updated_start)))
                return (abs(float(view.get("visibleStartQuarterNotes", 0.0)) - updated_start) < 0.05 and
                        abs(float(view.get("pixelsPerQuarter", 0.0)) - expected_scale) < 1.0)
            self.wait_for("remaining client can publish focus after peer revoke",
                          worker_update_applied, timeout=12)
            after_peer_revoke = self.user_state(client)
            require(self.invariant_state(after_peer_revoke) == self.invariant_state(before),
                    "peer grant revoke or surviving focus update changed branch, transport, or selection")
            self.verify_activity_capability(self.worker_identity, "gateway.focus", expected_audio=False)
            self.record("two_client_focus_survives_single_grant_revoke", {
                "remaining_presenter_visible": True,
                "revoked_presenter_absent": True,
                "remaining_client_update_accepted": True,
                "branch_transport_selection_unchanged": True,
                "peer_focus_requests_before_revoke": len(race_sent),
            })
        self.click_ui("follow.stop")
        after_stop = self.user_state(client)
        require(self.invariant_state(after_stop) == self.invariant_state(before),
                "stopping follow changed branch, transport, or selection")
        if not was_open:
            self.click_ui("sidebar.collaboration")
        self.record("opt_in_focus_viewport_only", {
            "viewport_changed_after_follow_click": True,
            "branch_transport_selection_unchanged": True,
            "follow_stopped_by_user": True,
        })
        return focus_epoch

    def popup_children(self, node: dict[str, Any]) -> list[dict[str, Any]]:
        return [child for child in node.get("children", []) if isinstance(child, dict)]

    def confirm_new_project(self, old_revision: str) -> str:
        self.click_ui("project.menu")
        self.click_ui("project.new")
        tree = self.dbg("tree", maxDepth=18)
        screen_w, screen_h = (int(part) for part in self.xvfb_screen.split("x")[:2])
        popups: list[tuple[dict[str, Any], dict[str, float]]] = []
        for node in tree_nodes(tree):
            if "PopupItem" not in str(node.get("type", "")) or node.get("visible") is not True:
                continue
            box = node.get("bounds", {})
            geometry = {key: float(box.get(key, 0.0)) for key in ("x", "y", "width", "height")}
            if 250 <= geometry["width"] <= 700 and 100 <= geometry["height"] <= 350 and \
                    abs(geometry["x"] + geometry["width"] / 2 - screen_w / 2) < screen_w * 0.2 and \
                    abs(geometry["y"] + geometry["height"] / 2 - screen_h / 2) < screen_h * 0.2:
                popups.append((node, geometry))
        require(len(popups) == 1, "project replacement did not show a unique measured confirmation popup")
        popup, geometry = popups[0]
        buttons = []
        for node in node_children(popup):
            box = node.get("bounds", {})
            x, y, width, height = (float(box.get(key, 0.0)) for key in ("x", "y", "width", "height"))
            if (node.get("visible") is True and node.get("enabled") is True and 34 <= width <= 120 and
                    20 <= height <= 54 and y + height / 2 >= geometry["y"] + geometry["height"] * 0.58 and
                    x + width / 2 >= geometry["x"] + geometry["width"] * 0.50):
                buttons.append((x + width / 2, y + height / 2))
        require(bool(buttons), "confirmation popup had no unique enabled continue control")
        # Same real QtTest click approach as acceptance.py's New Project helper.
        x, y = max(buttons, key=lambda point: point[0])
        self.dbg("click", windowX=x, windowY=y)
        def replaced() -> bool:
            state = self.stats().get("project", {})
            return (state.get("revisionId") not in {None, "", old_revision} and
                    state.get("branchName") == "main" and state.get("loading") is False)
        self.wait_for("trusted GUI replaced the project epoch", replaced, timeout=45)
        return str(self.stats().get("project", {}).get("revisionId", ""))

    def verify_grants_only_anonymous_denial(self) -> None:
        client = DivisiClient(str(self.gateway_socket), client_identity="a14-anonymous-default",
                              capabilities={"audio": False, "image": False,
                                            "structured_data": True, "local_file_refs": False,
                                            "inline_media": False}, timeout=10)
        try:
            client.connect()
        except (DivisiError, OSError) as error:
            code, rpc_code = auth_error(error)
            self.record("grants_only_rejects_anonymous_handshake", {"rejected": True,
                                                                     "code": code, "rpc_code": rpc_code})
        else:
            client.close()
            raise AssertionError("GUI grantsOnly accepted an anonymous session")
        invalid = DivisiClient(str(self.gateway_socket), client_identity="a14-invalid-grant",
                               grant="not-a-real-host-issued-grant",
                               capabilities={"audio": False, "image": False}, timeout=10)
        try:
            invalid.connect()
        except (DivisiError, OSError) as error:
            code, rpc_code = auth_error(error)
            self.record("invalid_grant_does_not_fall_back_to_anonymous", {
                "rejected": True, "code": code, "rpc_code": rpc_code,
            })
        else:
            invalid.close()
            raise AssertionError("invalid grant silently fell back to anonymous access")

    def verify_read_only_policy(self, main_revision: str) -> None:
        self.stop_access()
        self.select_policy("readOnlyMain")
        self.start_access()
        anonymous = DivisiClient(str(self.gateway_socket), client_identity="a14-readonly-policy",
                                 capabilities={"audio": False, "image": False,
                                               "structured_data": True, "local_file_refs": False,
                                               "inline_media": False}, timeout=20)
        self.clients.append(anonymous)
        try:
            anonymous.connect()
        except DivisiError as error:
            self.record("readOnlyMain_anonymous_connection_denied", {
                "code": error.code, "rpc_code": error.rpc_code,
            })
            raise
        summary = anonymous.inspect(branch="main", object="summary").get("data", {})
        require(summary.get("revision") == main_revision,
                "readOnlyMain anonymous policy cannot read the authorized main snapshot")
        self.check_denied("readOnlyMain_cannot_create_candidate", lambda: anonymous.branch(
            "a14-readonly-policy-branch-" + self.run_id.replace("-", ""),
            from_revision=main_revision, idempotency_key="a14-readonly-policy-create-" + self.run_id))
        self.check_denied("readOnlyMain_cannot_write_main", lambda: anonymous.edit(
            "main", main_revision, [{"op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
                                     "value": 9000.0, "unit": "Hz"}],
            idempotency_key="a14-readonly-policy-edit-" + self.run_id))
        self.record("readOnlyMain_policy", {"main_read": True, "candidate_create_denied": True,
                                             "main_write_denied": True})
        anonymous.close()

    def verify_private_candidates_policy(self, main_revision: str) -> None:
        self.stop_access()
        self.select_policy("privateCandidates")
        self.start_access()
        anonymous = DivisiClient(str(self.gateway_socket), client_identity="a14-compat-anonymous",
                                 capabilities={"audio": False, "image": False,
                                               "structured_data": True, "local_file_refs": False,
                                               "inline_media": False}, timeout=30)
        self.clients.append(anonymous)
        anonymous.connect()
        new_branch = "a14-anon-candidate-" + self.run_id.replace("-", "")[-10:]
        branch = anonymous.branch(new_branch, from_revision=main_revision,
                                  idempotency_key="a14-anon-branch-" + self.run_id)
        head = str(branch.get("head_revision", ""))
        require(head == main_revision, "anonymous compatibility candidate did not start at main")
        staged = anonymous.edit(new_branch, head, [{"op": "track.create",
            "track": {"id": "a14.anon.track", "name": "A14 private candidate", "kind": "audio"}}],
            idempotency_key="a14-anon-edit-" + self.run_id)
        transaction = str(staged.get("transaction_id", ""))
        require(bool(transaction), "privateCandidates anonymous session could not stage its own candidate")
        committed = anonymous.commit(new_branch, transaction, head,
                                    idempotency_key="a14-anon-commit-" + self.run_id)
        require(bool(committed.get("revision")), "anonymous private candidate did not commit")
        main_after = anonymous.inspect(branch="main", object="summary").get("data", {})
        require(main_after.get("revision") == main_revision,
                "privateCandidates anonymous candidate changed main")
        self.check_denied("privateCandidates_anonymous_merge_main", lambda: anonymous.merge(
            new_branch, str(committed["revision"]), "main", main_revision,
            base_revision=main_revision, selections=[], idempotency_key="a14-anon-merge-" + self.run_id))
        compat_identity = "a14-compatible-grant-" + self.run_id.replace("-", "")[-8:]
        compat_id, compat_file, _ = self.issue_grant(
            compat_identity, reads=["main"], label="compat-revoked")
        compat_client = self.connect_grant(compat_identity, compat_file)
        require(bool(compat_client.inspect(branch="main", object="summary").get("data")),
                "separate compatible-mode grant was not usable before revoke")
        self.revoke_grant(compat_id)
        self.verify_live_revoke(compat_id, compat_file, compat_client, compat_identity)
        require(anonymous.inspect(branch="main", object="summary").get("data", {}).get("revision") == main_revision,
                "revoking a specific grant removed privateCandidates anonymous read scope")
        second = "a14-anon-after-revoke-" + self.run_id.replace("-", "")[-8:]
        second_branch = anonymous.branch(second, from_revision=main_revision,
                                         idempotency_key="a14-after-revoke-branch-" + self.run_id)
        require(second_branch.get("head_revision") == main_revision,
                "revoking one bearer grant removed anonymous private-candidate permission")
        self.record("privateCandidates_policy", {"private_candidate_write": True,
                                                  "main_read": True, "main_merge_denied": True,
                                                  "single_grant_revoke_keeps_anonymous_policy": True})

    def verify_project_epoch_revokes(self, worker_file: Path, worker: DivisiClient,
                                     old_revision: str) -> str:
        # Keep worker live until this real UI project replacement invalidates the epoch.
        new_revision = self.confirm_new_project(old_revision)
        require(bool(new_revision), "new project exposed no current main revision")
        self.wait_for("epoch switch cleared grant and activity rows", lambda: (
            not self.current_grant_ids() and not self.access_events()))
        if self.access_state() != "已开启":
            self.start_access()
        else:
            # The runtime may have restarted at a different per-epoch socket path.
            socket_path = self.socket_path_from_help(expect_started=True)
            assert socket_path is not None
            self.gateway_socket = socket_path
            self.gateway_dir = socket_path.parent
        try:
            worker.inspect(branch="main", object="summary")
        except (DivisiError, OSError):
            active_closed = True
        else:
            active_closed = False
        require(active_closed, "project epoch replacement kept an old granted socket usable")
        stale = DivisiClient(str(self.gateway_socket), client_identity=self.worker_identity,
                             grant=read_grant_file(worker_file),
                             capabilities={"audio": False, "image": False}, timeout=15)
        try:
            stale.connect()
        except (DivisiError, OSError) as error:
            code, rpc_code = auth_error(error)
            self.record("project_epoch_rejects_stale_grant_reconnect", {
                "active_socket_closed": True, "stale_reconnect_rejected": True,
                "code": code, "rpc_code": rpc_code,
            })
        else:
            stale.close()
            raise AssertionError("stale project grant reconnected after epoch replacement")
        return new_revision
    def run_policy_repro(self) -> int:
        """Token-free private UI repro for the anonymous-policy help radio."""
        outcome = 1
        self.evidence["isolation"]["screenshots"] = "policy-only UI images; no gateway or credentials"
        try:
            self.phase = "policy_ui_repro"
            self.start_desktop()
            self.open_access()
            require(self.access_state() == "已关闭" and not self.gateway_socket.exists() and
                    not self.grant_files,
                    "policy repro must not start the gateway or create grant files")
            if self.read("access.help", "checked").get("checked") is not True:
                self.click_ui("access.help")
            self.dbg("waitFrame", timeoutMs=2000)
            initial = self.policy_button_layout("readOnlyMain")
            self.record("policy_repro_initial_layout", {
                "layout_available": initial.get("layout_available") is True,
                "guide_visible": initial.get("guide_visible") is True,
                "button_visible": initial.get("button_visible") is True,
                "center_inside_guide": initial.get("center_inside_guide") is True,
                "center_inside_panel": initial.get("center_inside_panel") is True,
            })
            before_record = self.capture("policy-repro-initial")
            Path(before_record["file"]).chmod(0o600)
            before_click = self.wait_policy_button_in_clip("readOnlyMain")
            self.record("policy_repro_button_before_click", {
                "guide_visible": before_click["guide_visible"],
                "button_visible": before_click["button_visible"],
                "button_enabled": before_click["button_enabled"],
                "center_inside_guide": before_click["center_inside_guide"],
                "center_inside_panel": before_click["center_inside_panel"],
            })
            visible_record = self.capture("policy-repro-before-click")
            Path(visible_record["file"]).chmod(0o600)
            self.dbg("click", windowX=before_click["center_x"],
                     windowY=before_click["center_y"])
            self.dbg("waitFrame", timeoutMs=2000)
            after = self.policy_button_layout("readOnlyMain")
            selected = self.read("access.policy.readOnlyMain", "checked").get("checked")
            actual_policy = self.read("access.panel", "policy").get("policy")
            after_record = self.capture("policy-repro-after-click")
            Path(after_record["file"]).chmod(0o600)
            self.record("policy_repro_after_click", {
                "requested_policy": "readOnlyMain", "active_policy": actual_policy,
                "target_radio_checked": selected is True,
                "center_inside_guide_after_frame": after.get("center_inside_guide") is True,
                "center_inside_panel_after_frame": after.get("center_inside_panel") is True,
                "gateway_started": self.access_state() == "已开启",
                "grant_files_created": bool(self.grant_files),
            })
            require(selected is True and actual_policy == "readOnlyMain" and
                    after.get("center_inside_guide") is True and
                    after.get("center_inside_panel") is True and
                    self.access_state() == "已关闭" and not self.grant_files,
                    "token-free UI did not select the readOnlyMain radio")
            self.evidence["status"] = "passed"
            outcome = 0
        except Exception as error:
            self.evidence["status"] = "failed"
            self.evidence["failure"] = {
                "phase": self.phase, "type": type(error).__name__,
                "source": [
                    {"file": Path(frame.filename).name, "function": frame.name,
                     "line": frame.lineno}
                    for frame in traceback.extract_tb(error.__traceback__)[-3:]
                ],
            }
        finally:
            self.close()
        self.evidence["no_grant_issued"] = not self.grant_files
        self.evidence["screenshots_persisted"] = any(
            self.out.glob("policy-repro-*.png"))
        self.evidence["finished_utc"] = datetime.now(timezone.utc).isoformat()
        if self.evidence.get("cleanup_errors"):
            self.evidence["status"] = "failed_cleanup"
            outcome = 1
        self.flush()
        print(f"A14 policy repro status: {self.evidence['status']}")
        print(f"Evidence: {self.evidence_path}")
        print(f"Screenshots: {self.out}/policy-repro-*.png")
        return outcome


    def run(self) -> int:
        outcome = 1
        try:
            self.phase = "desktop_and_default_policy"
            self.start_desktop()
            self.open_access()
            initial_state = self.access_state()
            require(initial_state == "已关闭", "GUI gateway must remain off until a trusted UI click")
            self.click_ui("access.help")
            prestart = str(self.read("access.socket", "text").get("text", ""))
            require(not prestart.startswith("/"), "socket location exists before optional service start")
            self.click_ui("access.help")
            self.record("optional_gateway_default_off", {"state_closed": True,
                                                           "no_socket_argument": True,
                                                           "no_prestop_socket": True})
            self.select_policy("grantsOnly")
            self.start_access()
            self.verify_grants_only_anonymous_denial()

            self.phase = "invalid_ui_scope_and_seed_candidate"
            # Empty read scope must remain unissuable; this tests the real form guard.
            self.open_access_scope_form()
            self.click_ui("access.clear", scroll="access.scope")
            review = self.safe_bounds("access.review")
            require(review is not None and review.get("enabled") is False,
                    "trusted UI allowed issuing a grant without a readable branch")
            self.record("trusted_ui_rejects_empty_read_scope", {"review_disabled": True})
            self.verify_existing_grant_path_rejected()
            self.verify_invalid_export_directory_rejected()
            seed_id, seed_file, _ = self.issue_grant(
                self.seed_identity, reads=["main"], create_branch=True, label="seed")
            seed_client = self.connect_grant(self.seed_identity, seed_file)
            main_summary = seed_client.inspect(branch="main", object="summary").get("data", {})
            main_revision = str(main_summary.get("revision", ""))
            require(bool(main_revision), "seed client did not read authorized main revision")
            historical_revision, self.candidate_revision = self.create_candidate(seed_client, main_revision)
            self.refresh_branch_projection()
            self.record("authorized_seed_private_candidate", {"candidate": self.candidate_branch,
                                                               "candidate_written": True,
                                                               "main_unchanged": True})
            rewind_identity = self.seed_identity + "-no-rewind"
            no_rewind_id, no_rewind_file, no_rewind_caps = self.issue_grant(
                rewind_identity, reads=["main", self.candidate_branch],
                create_branch=True, rewind=False, label="no-rewind")
            require(no_rewind_caps.get("rewind") is False,
                    "no-rewind grant accidentally enabled the rewind scope")
            no_rewind_client = self.connect_grant(rewind_identity, no_rewind_file)
            self.verify_no_rewind_historical_branch(
                no_rewind_client, historical_revision, self.candidate_revision)
            self.revoke_grant(no_rewind_id)
            self.verify_live_revoke(
                no_rewind_id, no_rewind_file, no_rewind_client, rewind_identity)
            # Revoke the create-capable fixture grant live after branch setup.
            self.revoke_grant(seed_id)
            self.verify_live_revoke(seed_id, seed_file, seed_client, self.seed_identity)

            self.phase = "read_only_no_audio_sdk_cli_mcp"
            reader_id, reader_file, _ = self.issue_grant(
                self.reader_identity, reads=["main", self.candidate_branch], observe=True, label="reader")
            reader = self.connect_grant(self.reader_identity, reader_file)
            current_main = reader.inspect(branch="main", object="summary").get("data", {})
            main_revision = str(current_main.get("revision", ""))
            require(bool(main_revision), "read-only client could not inspect main")
            self.verify_readonly_denials(reader, main_revision, self.candidate_revision)
            require(reader.supports("render") is not True and reader.supports("execute") is not True,
                    "read-only client advertised an ungranted render/script method")
            self.verify_cli_mcp(reader_file, main_revision)
            metrics = self.verify_metrics_only(reader, main_revision=main_revision)
            self.verify_no_audio_media_denials(reader, main_revision, metrics)
            if metrics is not None:
                self.verify_activity_capability(
                    self.reader_identity, "observation.get", expected_audio=False,
                    source_method="analyze", expected_stage="resultDelivered")
            else:
                visible_media_events = [
                    event for event in self.access_events()
                    if event.get("clientIdentity") == self.reader_identity and
                    (event.get("method") in {"analyze", "observe", "listen",
                                             "observation.get", "observation.status", "media.chunk"} or
                     event.get("sourceMethod") in {"analyze", "observe", "listen"})
                ]
                if visible_media_events:
                    event = visible_media_events[-1]
                    source_method = event.get("sourceMethod")
                    self.verify_activity_capability(
                        self.reader_identity, str(event.get("method", "")),
                        expected_audio=False,
                        source_method=source_method if isinstance(source_method, str) else None,
                        expected_stage=event.get("stage") if isinstance(source_method, str) else None)
                else:
                    self.evidence["optional_modes"].append({
                        "mode": "metrics_only_activity", "status": "media_method_not_advertised",
                    })
            main_after_denials = reader.inspect(branch="main", object="summary").get("data", {})
            require(str(main_after_denials.get("revision", "")) == main_revision,
                    "read-only SDK/CLI/MCP/analysis attempts changed main")
            self.record("read_only_main_and_no_audio_denials", {
                "main_write_denied": True, "candidate_write_denied": True,
                "main_merge_denied": True, "outside_export_denied": True,
                "script_denied": True, "media_chunk_denied": True,
                "main_revision_unchanged": True,
            })

            self.phase = "authorized_render_script_focus"
            require(not self.approved_export_dir.exists() and not self.outside_export_dir.exists(),
                    "private run export fixtures unexpectedly exist before authorized grant")
            self.approved_export_dir.mkdir(mode=0o700)
            self.approved_export_dir.chmod(0o700)
            require(self.approved_export_dir.is_dir() and
                    self.approved_export_dir.stat().st_uid == os.geteuid(),
                    "approved export directory is not an owner-controlled existing directory")
            preflight_identity = self.worker_identity + "-render-only"
            preflight_id, preflight_file, preflight_caps = self.issue_grant(
                preflight_identity, reads=["main"], render=True,
                preflight_render_without_write=True, label="render-preflight")
            if self.strict_job_scopes:
                require(preflight_caps.get("render") is True,
                        "strict full-preset run requires the render-only positive preflight grant")
            require(preflight_caps.get("execute") is False,
                    "render-only UI grant unexpectedly included execute")
            preflight = self.connect_grant(preflight_identity, preflight_file)
            self.verify_grant_file_write_failure(
                include_job_authority=preflight_caps.get("render") is True)
            require(preflight.supports("execute") is not True,
                    "script preflight disabled without write scope but execute remained advertised")
            require((preflight.supports("render") is True) == (preflight_caps.get("render") is True),
                    "render grant UI state did not match the client method negotiation")
            self.verify_render_and_execute(
                preflight, self.candidate_revision, main_revision, preflight_caps,
                identity=preflight_identity, render_branch="main",
                render_revision=main_revision, render_name="A14-approved-preflight",
                test_invalid_path=preflight_caps.get("render") is True)
            self.revoke_grant(preflight_id)
            self.verify_live_revoke(preflight_id, preflight_file, preflight, preflight_identity)
            if preflight_caps.get("render") is True:
                self.record("renderer_available_when_script_preflight_disabled", {
                    "render_job_completed": True, "execute_not_advertised": True,
                    "export_path_approved": True, "grant_revoked_live": True,
                })
            else:
                self.evidence["optional_modes"].append({
                    "mode": "render_with_script_preflight_disabled",
                    "status": "render_provider_unavailable_in_portable_mode",
                })

            worker_id, worker_file, worker_caps = self.issue_grant(
                self.worker_identity, reads=["main", self.candidate_branch],
                writes=[self.candidate_branch], observe=True, monitor=True,
                render=True, execute=True, label="worker")
            if self.strict_job_scopes:
                require(worker_caps.get("render") is True and worker_caps.get("execute") is True,
                        "strict full-preset run requires both selected render and execute scopes")
            worker = self.connect_grant(self.worker_identity, worker_file)
            if worker_caps.get("render") is True:
                require(worker.supports("render") is True,
                        "UI-selected render permission did not enable the SDK method")
            else:
                require(worker.supports("render") is not True,
                        "render method was advertised without a trusted export grant")
                self.evidence["optional_modes"].append({
                    "mode": "authorized_render", "status": "render_provider_unavailable_in_portable_mode",
                })
            if worker_caps.get("execute") is True:
                require(worker.supports("execute") is True,
                        "writable non-main grant did not negotiate execute=true")
            else:
                require(worker.supports("execute") is not True,
                        "execute method was advertised without literal UI opt-in")
                self.evidence["optional_modes"].append({
                    "mode": "isolated_script", "status": "script_provider_unavailable_in_portable_mode",
                })
            self.verify_render_and_execute(
                worker, self.candidate_revision, main_revision, worker_caps,
                identity=self.worker_identity, render_name="A14-approved-worker")
            focus_peer: tuple[str, Path, DivisiClient, str] | None = None
            if worker_caps.get("sharedMonitor") and worker.supports("gateway.focus") is True:
                peer_identity = "a14-focus-peer-" + self.run_id.replace("-", "")[-8:]
                peer_id, peer_file, peer_caps = self.issue_grant(
                    peer_identity, reads=["main"], monitor=True, label="focus-peer")
                require(peer_caps.get("sharedMonitor") is True,
                        "second focus client did not receive a shared-monitor grant")
                peer_client = self.connect_grant(peer_identity, peer_file)
                focus_peer = (peer_id, peer_file, peer_client, peer_identity)
            else:
                self.evidence["optional_modes"].append({
                    "mode": "two_client_focus_revoke", "status": "shared_monitor_unavailable",
                })
            focus_project = self.sdk_project(worker, branch="main")
            focus_epoch = self.verify_opt_in_focus(
                worker, main_revision, focus_project,
                worker_caps.get("sharedMonitor", False), peer=focus_peer)
            if worker_caps.get("sharedMonitor") is True:
                self.phase = "authorized_gateway_monitor_poll"
                require(focus_epoch is not None,
                        "shared-monitor snapshot needs a trusted focus activity epoch")
                require(worker.supports("gateway.monitor.poll") is True,
                        "sharedMonitor grant did not advertise gateway.monitor.poll")
                viewer_marker, monitor_reference, monitor_review = \
                    self.verify_studio_snapshot_monitor(
                        worker, reader, focus_project, main_revision, focus_epoch)
                require(monitor_reference.get("marker_frame") == viewer_marker,
                        "authorized monitor snapshot lost the verified viewer marker")
                if focus_peer is not None:
                    self.verify_monitor_revoke_reissue(
                        focus_peer, focus_project, main_revision, focus_epoch,
                        monitor_reference, monitor_review)

            self.phase = "authorized_media_chunk_integrity"
            media_id, media_file, media_caps = self.issue_grant(
                self.media_identity, reads=["main"], observe=True, audio=True,
                inline_media=True, label="media")
            if media_caps.get("audio") and media_caps.get("inlineMedia") and media_file:
                media_client = self.connect_grant(self.media_identity, media_file,
                                                  audio=True, inline_media=True)
                chunk_job_id, chunk_artifact_id = self.verify_chunk_integrity(media_client, main_revision)
                self.check_denied("no_audio_reader_foreign_artifact_chunk", lambda: reader.raw(
                    "media.chunk", {"job_id": chunk_job_id, "artifact_id": chunk_artifact_id,
                                    "offset": 0, "max_bytes": 1024}), allow_not_found=True)
                self.record("no_audio_client_cannot_read_foreign_media_chunk", {
                    "known_authorized_artifact_denied": True, "audio_capability": False,
                    "chunk_bytes_not_delivered": True,
                })
                self.revoke_grant(str(media_id))
                self.verify_live_revoke(str(media_id), media_file, media_client, self.media_identity)
            else:
                self.evidence["optional_modes"].append({"mode": "inline_audio_chunks",
                                                         "status": "host_or_transport_unavailable"})

            image_identity = self.media_identity + "-image-reference"
            image_id, image_file, image_caps = self.issue_grant(
                image_identity, reads=["main"], observe=True, image=True,
                local_file_refs=True, label="image-reference")
            image_client: DivisiClient | None = None
            if image_caps.get("image") and image_caps.get("localFileRefs") and image_file:
                image_client = self.connect_grant(image_identity, image_file, image=True,
                                                  local_file_refs=True)
                self.verify_local_image_reference(image_client, image_identity, main_revision)
            else:
                self.evidence["optional_modes"].append({
                    "mode": "image_local_file_references",
                    "status": "host_or_transport_unavailable",
                })
            self.revoke_grant(str(image_id))
            if image_file and image_client is not None:
                self.verify_live_revoke(str(image_id), image_file, image_client, image_identity)
            elif image_file:
                image_file.unlink(missing_ok=True)
            self.revoke_grant(reader_id)
            self.verify_live_revoke(reader_id, reader_file, reader, self.reader_identity)

            self.phase = "grant_revoke_and_project_epoch"
            # Reader revocation above covers active sockets and rejected reconnects;
            # keep the authorized worker grant active for epoch invalidation.
            new_revision = self.verify_project_epoch_revokes(worker_file, worker, main_revision)
            stop_identity = self.worker_identity + "-stop"
            stop_id, stop_file, _ = self.issue_grant(
                stop_identity, reads=["main"], label="service-stop")
            stop_client = self.connect_grant(stop_identity, stop_file)
            self.verify_service_stop_revokes_grant(
                stop_id, stop_file, stop_client, stop_identity)
            self.phase = "anonymous_policy_profiles"
            self.verify_read_only_policy(new_revision)
            self.verify_private_candidates_policy(new_revision)
            self.evidence["status"] = "passed"
            outcome = 0
        except Exception as error:
            self.evidence["status"] = "failed"
            safe_trace = [
                {"file": Path(frame.filename).name, "function": frame.name, "line": frame.lineno}
                for frame in traceback.extract_tb(error.__traceback__)[-3:]
            ]
            self.evidence["failure"] = {
                "phase": self.phase, "type": type(error).__name__, "source": safe_trace,
            }
            outcome = 1
        finally:
            self.close()
        if self.evidence.get("cleanup_errors"):
            outcome = 1
            self.evidence["status"] = "failed_cleanup"
        self.evidence["finished_utc"] = datetime.now(timezone.utc).isoformat()
        self.evidence["status"] = "passed" if outcome == 0 else self.evidence.get("status", "failed")
        self.flush()
        print(f"A14 workflow status: {self.evidence['status']}")
        print(f"Evidence: {self.evidence_path}")
        if outcome:
            print(f"Stopped in phase: {self.phase}", file=sys.stderr)
        return outcome

    @property
    def candidate_revision(self) -> str:
        return getattr(self, "_candidate_revision", "")

    @candidate_revision.setter
    def candidate_revision(self, value: str) -> None:
        self._candidate_revision = value

    def revoke_grant(self, grant_id: str) -> None:
        self.open_access()
        self.wait_for("grant revoke control visible", lambda: (
            item if (item := self.safe_bounds("access.revoke:" + grant_id)) and
            item.get("visible") is True and item.get("enabled") is True else None))
        self.click_ui("access.revoke:" + grant_id, scroll="access.log")
        self.wait_for("revoked grant removed from trusted activity UI", lambda: grant_id not in self.current_grant_ids())
        self.record("trusted_ui_revoked_grant", {"revocation_id_used": True})

    def verify_live_revoke(self, grant_id: str, grant_file: Path, client: DivisiClient,
                           identity: str) -> None:
        try:
            client.inspect(branch="main", object="summary")
        except (DivisiError, OSError):
            live_closed = True
        else:
            live_closed = False
        require(live_closed, "revocation did not close the active client connection")
        stale = DivisiClient(str(self.gateway_socket), client_identity=identity,
                             grant=read_grant_file(grant_file),
                             capabilities={"audio": False, "image": False}, timeout=15)
        try:
            stale.connect()
        except (DivisiError, OSError) as error:
            code, rpc_code = auth_error(error)
            self.record("revoked_grant_reconnect_denied", {"active_connection_closed": True,
                                                            "reconnect_rejected": True,
                                                            "code": code, "rpc_code": rpc_code})
        else:
            stale.close()
            raise AssertionError("revoked grant reconnected with its stale secure file")
        grant_file.unlink(missing_ok=True)

    def verify_service_stop_revokes_grant(self, grant_id: str, grant_file: Path,
                                          client: DivisiClient, identity: str) -> None:
        self.open_access()
        self.stop_access()
        try:
            try:
                client.inspect(branch="main", object="summary")
            except (DivisiError, OSError):
                active_closed = True
            else:
                active_closed = False
            require(active_closed, "stopping the trusted service did not close its active grant session")
            require(grant_id not in self.current_grant_ids(),
                    "trusted service stop retained an active grant row")
        finally:
            self.start_access()
        self.verify_live_revoke(grant_id, grant_file, client, identity)
        self.record("service_stop_revokes_active_grant", {
            "active_connection_closed": True, "grant_row_removed": True,
            "stale_reconnect_rejected_after_restart": True,
        })

    def close(self) -> None:
        for client in self.clients:
            try:
                client.close()
            except Exception:
                pass
        self.clients.clear()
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
        for path in (self.debug_socket, self.gateway_socket):
            try:
                info = path.lstat()
                if stat.S_ISSOCK(info.st_mode) and info.st_uid == os.geteuid():
                    path.unlink()
            except FileNotFoundError:
                pass
            except OSError:
                self.evidence.setdefault("cleanup_errors", []).append("private socket cleanup failed")
        for path in self.grant_files:
            try:
                path.unlink(missing_ok=True)
            except OSError:
                self.evidence.setdefault("cleanup_errors", []).append("credential file cleanup failed")
        credential_files_removed = all(not path.exists() for path in self.grant_files)
        try:
            self.log_file.close()
        except Exception:
            pass
        try:
            self.socket_runtime.cleanup()
        except Exception:
            self.evidence.setdefault("cleanup_errors", []).append("private socket runtime cleanup failed")
        try:
            shutil.rmtree(self.private, ignore_errors=False)
        except FileNotFoundError:
            pass
        except OSError:
            self.evidence.setdefault("cleanup_errors", []).append("private run directory cleanup failed")
        try:
            self.approved_export_runtime.cleanup()
        except Exception:
            self.evidence.setdefault("cleanup_errors", []).append("export output cleanup failed")
        self.evidence["credential_files_removed"] = credential_files_removed
        self.evidence["private_outputs_removed"] = not any(
            path.exists() for path in
            (self.private, self.socket_runtime_dir, self.approved_export_parent))
        self.evidence["desktop_log_persisted"] = False
        self.evidence["screenshots_persisted"] = False
        self.evidence["pipewire_teardown"] = "tests/pipewire/run-private.sh EXIT trap"
        self.evidence["desktop_returncode"] = self.proc.returncode if self.proc is not None else None

def run_self_test() -> None:
    require(bool(path_leaks({"media": {"mime_type": "audio/wav", "path": "/tmp/private.wav"}})),
            "path-leak scanner failed to catch a nested media path")
    require(bool(path_leaks({"artifacts": [{"mime_type": "image/png", "data_base64": "AQ=="}]})),
            "path-leak scanner failed to catch inline image data")
    require(not path_leaks({"project": {"root": "/not-media"}}),
            "media path scanner incorrectly treats project metadata as a media leak")
    require(not path_leaks({"metrics": {"rms": 0.2}, "modality_activity": {"metrics": "metrics_only"}}),
            "metrics-only result unexpectedly resembles a media payload")
    require("def generate(context)" in SAFE_SCRIPT and "source_path" not in SAFE_SCRIPT,
            "safe proposal fixture must remain path-free")
    require(qn({"numerator": 8, "denominator": 1}) == 8.0,
            "rational quarter-note conversion self-test failed")
    rows, cursor = AccessHarness.monitor_poll_rows(
        {"events": [{"sequence": 1, "event": {"kind": "studio_snapshot"}}],
         "next_sequence": 1, "lost_events": False}, "self-test", 0)
    require(cursor == 1 and len(rows) == 1 and rows[0][0] == 1,
            "bounded monitor event envelope parser smoke failed")
    try:
        AccessHarness.monitor_poll_rows(
            {"events": [], "next_sequence": 0, "lost_events": False,
             "unexpected": True}, "self-test", 0)
    except AssertionError:
        pass
    else:
        raise AssertionError("monitor poll parser accepted an unapproved envelope field")
    key = "DIVISI_WORKFLOW_BINARY"
    was_set = key in os.environ
    previous = os.environ.get(key)
    try:
        os.environ.pop(key, None)
        binary_id, binary_path = resolve_workflow_binary()
        require(binary_id == "default-build" and
                binary_path == DEFAULT_BINARY.resolve(strict=False),
                "binary resolver did not preserve acceptance.py's default build path")
        expected_override = OUTPUT_DIR / "access-proof" / "resolver-self-test" / "divisi"
        os.environ[key] = str(expected_override)
        binary_id, binary_path = resolve_workflow_binary()
        require(binary_id == "workflow-override" and
                binary_path == expected_override.resolve(strict=False),
                "binary resolver did not preserve the explicit absolute override path")
        os.environ[key] = "divisi"
        try:
            resolve_workflow_binary()
        except AssertionError:
            pass
        else:
            raise AssertionError("binary resolver must reject relative PATH-like values")
    finally:
        if was_set:
            assert previous is not None
            os.environ[key] = previous
        else:
            os.environ.pop(key, None)
    print("A14 access harness self-tests passed")


def main() -> int:
    parser = argparse.ArgumentParser(description="Isolated P2c A14 black-box workflow")
    parser.add_argument("--self-test", action="store_true", help="run deterministic local harness checks only")
    parser.add_argument("--policy-repro", action="store_true",
                        help="run only the private token-free anonymous-policy UI repro")
    parser.add_argument("--screen", help="Xvfb screen; must be at least 2560x1440x16")
    args = parser.parse_args()
    if sys.prefix == sys.base_prefix:
        parser.error("use the project's uv-managed Python environment; do not run with system Python")
    if args.self_test:
        run_self_test()
        return 0
    harness = AccessHarness(args.screen)
    if args.policy_repro:
        return harness.run_policy_repro()
    return harness.run()


if __name__ == "__main__":
    raise SystemExit(main())
