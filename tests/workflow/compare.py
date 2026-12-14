#!/usr/bin/env python3
"""Isolated, real-UI comparison workflow harness.

Project changes use only the application UI and bundled Drop SDK workflow.
--run exit 0 means automated checks passed; inspect manual_review_required before
acceptance. --smoke is always PARTIAL. Default: offline parser/classification self-test.
"""
from __future__ import annotations

import argparse
import base64
import copy
import hashlib
import json
import math
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[2]
PYTHON = ROOT / ".venv/bin/python"
PIPEWIRE_RUNNER = ROOT / "tests/pipewire/run-private.sh"
SCRATCH = ROOT / "build/CompareProof"
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

from workflowctl import DebugBridgeClient  # noqa: E402

_PRIVATE_ENV_REMOVALS = {
    "GIT_PAT", "GIT_CREDENTIALS", "GIT_CREDENTIALS_FILE", "CREDENTIALS", "CREDENTIALS_FILE",
    "GITHUB_TOKEN", "GH_TOKEN", "GITLAB_TOKEN", "AZURE_DEVOPS_EXT_PAT",
    "GIT_ASKPASS", "SSH_ASKPASS", "GIT_CONFIG_COUNT", "GIT_CONFIG_PARAMETERS",
    "GIT_CONFIG_GLOBAL", "GIT_CONFIG_SYSTEM",
}


def sanitized_subprocess_environment() -> dict[str, str]:
    env = os.environ.copy()
    for key in tuple(env):
        if key in _PRIVATE_ENV_REMOVALS or key.startswith(("GIT_CONFIG_KEY_", "GIT_CONFIG_VALUE_")):
            env.pop(key, None)
    return env



class WorkflowFailure(RuntimeError):
    """A fail-closed acceptance failure with a concise evidence record."""


def parse_cli_json(stdout: str, label: str) -> dict[str, Any]:
    """Parse the real CLI's single JSON document; reject warnings/trailing text."""
    try:
        value = json.loads(stdout)
    except json.JSONDecodeError as error:
        raise ValueError(f"{label}: CLI output is not valid JSON at line {error.lineno}, column {error.colno}") from error
    if not isinstance(value, dict):
        raise ValueError(f"{label}: expected a JSON object")
    return value




def selector_key(selector: Any) -> str:
    if not isinstance(selector, dict):
        raise ValueError("diff selector is not an object")
    return json.dumps(selector, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


_GRAPH_COUNTER_FIELDS = (
    "graph_adoptions", "render_failures", "parameter_events_applied", "rendered_callbacks", "xruns",
)
_ENGINE_REQUEST_FIELDS = ("requested_branch", "requested_revision")


def _allowed_engine_request(engine: dict[str, Any]) -> dict[str, Any]:
    return {key: engine[key] for key in _ENGINE_REQUEST_FIELDS if key in engine}


def _allowed_engine_counters(engine: dict[str, Any]) -> dict[str, int | float]:
    counters = engine.get("counters", {})
    return {
        key: counters[key] for key in _GRAPH_COUNTER_FIELDS
        if isinstance(counters, dict) and key in counters
        and isinstance(counters[key], (int, float)) and not isinstance(counters[key], bool)
    }

def classify_workflow_result(*, mode: str, failed_steps: list[str], optional_skips: list[str],
                             manual_review_required: list[dict[str, Any]]) -> tuple[str, int]:
    """Classify automation without treating outstanding human review as an automated failure."""
    if failed_steps:
        return "NOT_PASSED", 1
    if optional_skips:
        return "PARTIAL", 2
    if mode == "smoke":
        return "PARTIAL", 2
    if mode != "run":
        raise ValueError(f"unknown workflow mode: {mode}")
    if not manual_review_required or any(
        not item.get("path") or not item.get("check") or item.get("status") != "NOT_RUN"
        for item in manual_review_required
    ):
        return "NOT_PASSED", 1
    return "AUTOMATION_PASSED_REVIEW_REQUIRED", 0


def _parser_self_test() -> int:
    """Small offline check of CLI parsing and automated-result classification."""
    project = parse_cli_json(
        '{"id":"fresh","revision_id":"r0","sample_rate":48000,"devices":[]}',
        "local snapshot self-test",
    )
    selector = {"entity": "device", "id": "filter-1", "field": "parameters", "key": "cutoff"}
    expected_key = '{"entity":"device","field":"parameters","id":"filter-1","key":"cutoff"}'
    manual = [{"path": "/tmp/blind.png", "check": "confirm redaction", "status": "NOT_RUN"}]
    classifications = {
        "run_review_required": classify_workflow_result(
            mode="run", failed_steps=[], optional_skips=[], manual_review_required=manual),
        "run_optional_gap": classify_workflow_result(
            mode="run", failed_steps=[], optional_skips=["analysis_unavailable"],
            manual_review_required=manual),
        "smoke": classify_workflow_result(
            mode="smoke", failed_steps=[], optional_skips=[], manual_review_required=[]),
        "machine_failure": classify_workflow_result(
            mode="run", failed_steps=["blind_prepare"], optional_skips=[], manual_review_required=manual),
    }
    expected_classifications = {
        "run_review_required": ("AUTOMATION_PASSED_REVIEW_REQUIRED", 0),
        "run_optional_gap": ("PARTIAL", 2),
        "smoke": ("PARTIAL", 2),
        "machine_failure": ("NOT_PASSED", 1),
    }
    diagnostic_fixture = {
        "requested_branch": "drop-base", "requested_revision": "r1",
        "pending_revision": "not-allowlisted",
        "counters": {
            "graph_adoptions": 2, "render_failures": 0, "parameter_events_applied": 5,
            "rendered_callbacks": 11, "xruns": 0, "custom_counter": 17,
        },
    }
    expected_counters = {
        "graph_adoptions": 2, "render_failures": 0, "parameter_events_applied": 5,
        "rendered_callbacks": 11, "xruns": 0,
    }
    allowlist_ok = _allowed_engine_request(diagnostic_fixture) == {
        "requested_branch": "drop-base", "requested_revision": "r1",
    } and _allowed_engine_counters(diagnostic_fixture) == expected_counters
    tempo_points = CompareWorkflow._tempo_points({
        "tempo_map": [{"at": {"numerator": 0, "denominator": 1}, "bpm": 120.0}],
    })
    frame_probe = object.__new__(CompareWorkflow)
    frame_probe.sample_rate = 48_000
    frame_values = (frame_probe._main_frame_at_qn(64, tempo_points),
                    frame_probe._main_frame_at_qn(96, tempo_points))
    frame_conversion_ok = frame_values == (1_536_000, 2_304_000)
    project_ok = project.get("id") == "fresh" and project.get("revision_id") == "r0" \
        and project.get("sample_rate") == 48_000 and selector_key(selector) == expected_key
    passed = project_ok and classifications == expected_classifications \
        and allowlist_ok and frame_conversion_ok
    result = {
        "status": "PASSED" if passed else "NOT_PASSED",
        "test": "offline_parser_status_graph_diagnostics_and_frame_conversion_self_test",
        "project_id": project.get("id"),
        "revision_id": project.get("revision_id"),
        "selector_key": selector_key(selector),
        "classifications": {key: {"status": value[0], "exit_code": value[1]}
                            for key, value in classifications.items()},
        "graph_diagnostic_allowlists": {
            "requested_ref": _allowed_engine_request(diagnostic_fixture),
            "counters": _allowed_engine_counters(diagnostic_fixture),
            "ok": allowlist_ok,
        },
        "frame_conversion": {
            "tempo_map_points": tempo_points, "frames_at_qn_64_and_96": frame_values,
            "ok": frame_conversion_ok,
        },
    }
    print(json.dumps(result, ensure_ascii=False, separators=(",", ":")))
    return 0 if result["status"] == "PASSED" else 1

def _number(value: Any) -> float | None:
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float, str)):
        try:
            number = float(value)
        except (TypeError, ValueError):
            return None
        if math.isfinite(number):
            return number
    return None


def _same_number(left: Any, right: Any, *, tolerance: float = 1e-9) -> bool:
    a, b = _number(left), _number(right)
    return a is not None and b is not None and math.isclose(a, b, rel_tol=0.0, abs_tol=tolerance)


def _children(node: dict[str, Any]) -> list[dict[str, Any]]:
    result: list[dict[str, Any]] = []
    for child in node.get("children", []):
        if isinstance(child, dict):
            result.append(child)
            result.extend(_children(child))
    return result


def _tree_nodes(tree: dict[str, Any]) -> list[dict[str, Any]]:
    root = tree.get("tree")
    return [root, *_children(root)] if isinstance(root, dict) else []


def _clean_semantics(project: dict[str, Any]) -> dict[str, Any]:
    # Undo creates a new immutable revision; semantic project collections are
    # compared canonically by stable id, while ID-bearing order fields remain intact.
    return _normalized_semantics(project)


def _device(project: dict[str, Any], device_id: str) -> dict[str, Any] | None:
    return next((item for item in project.get("devices", [])
                 if isinstance(item, dict) and item.get("id") == device_id), None)


def _parameter(project: dict[str, Any], device_id: str, key: str) -> float | None:
    device = _device(project, device_id)
    parameters = device.get("parameters", {}) if device else {}
    return _number(parameters.get(key)) if isinstance(parameters, dict) else None

_ENTITY_COLLECTIONS = {
    "track": "tracks", "device": "devices", "pattern": "patterns", "clip": "clips",
    "automation": "automation", "modulation": "modulations", "asset": "assets", "output": "outputs",
}


def _selector_entity(project: dict[str, Any], selector: dict[str, Any]) -> tuple[list[dict[str, Any]], dict[str, Any] | None]:
    entity = str(selector.get("entity", ""))
    object_id = str(selector.get("id", ""))
    parent_id = str(selector.get("parent_id", ""))
    if entity == "project":
        return [], project
    if entity in _ENTITY_COLLECTIONS:
        collection = project.get(_ENTITY_COLLECTIONS[entity], [])
        if not isinstance(collection, list):
            return [], None
        return collection, next((item for item in collection if isinstance(item, dict)
                                 and item.get("id") == object_id), None)
    nested = {"send": ("tracks", "sends"), "pad": ("devices", "pads"),
              "note": ("patterns", "notes")}
    if entity in nested:
        parents = project.get(nested[entity][0], [])
        if not isinstance(parents, list):
            return [], None
        parent = next((item for item in parents if isinstance(item, dict)
                       and item.get("id") == parent_id), None) if parent_id else None
        if parent is None:
            for candidate in parents:
                if isinstance(candidate, dict):
                    rows = candidate.get(nested[entity][1], [])
                    item = next((value for value in rows if isinstance(value, dict)
                                 and value.get("id") == object_id), None) if isinstance(rows, list) else None
                    if item is not None:
                        parent = candidate
                        break
        collection = parent.get(nested[entity][1], []) if isinstance(parent, dict) else []
        if not isinstance(collection, list):
            return [], None
        return collection, next((item for item in collection if isinstance(item, dict)
                                 and item.get("id") == object_id), None)
    return [], None


def _selector_value(project: dict[str, Any], selector: dict[str, Any]) -> tuple[bool, Any]:
    _, entity_obj = _selector_entity(project, selector)
    if entity_obj is None:
        return False, None
    field = str(selector.get("field", ""))
    key = str(selector.get("key", ""))
    if field == "$entity":
        return True, copy.deepcopy(entity_obj)
    if field == "parameters":
        values = entity_obj.get("parameters", {})
        return (key in values, copy.deepcopy(values.get(key))) if isinstance(values, dict) else (False, None)
    if field == "$extensions":
        values = entity_obj.get("extensions", {})
        return (key in values, copy.deepcopy(values.get(key))) if isinstance(values, dict) else (False, None)
    if field in {"device_ids", "asset_ids"} and key:
        values = entity_obj.get(field, [])
        return True, key in values if isinstance(values, list) else False
    if field.endswith("/order"):
        parent_field = field.split("/", 1)[0]
        value = entity_obj.get(parent_field, [])
        return True, copy.deepcopy(value) if isinstance(value, list) else []
    current: Any = entity_obj
    for part in field.split("."):
        if not isinstance(current, dict) or part not in current:
            return False, None
        current = current[part]
    if key and isinstance(current, dict):
        return (key in current, copy.deepcopy(current.get(key)))
    if key and isinstance(current, list):
        return True, any(isinstance(item, dict) and item.get("id") == key for item in current)
    return True, copy.deepcopy(current)


def _apply_selector(target: dict[str, Any], selector: dict[str, Any],
                    source: dict[str, Any]) -> None:
    collection, current = _selector_entity(target, selector)
    source_collection, source_entity = _selector_entity(source, selector)
    field = str(selector.get("field", ""))
    object_id = str(selector.get("id", ""))
    key = str(selector.get("key", ""))
    entity = str(selector.get("entity", ""))
    if field == "$entity":
        if source_entity is None:
            collection[:] = [item for item in collection if item.get("id") != object_id]
        elif current is None:
            collection.append(copy.deepcopy(source_entity))
        else:
            collection[collection.index(current)] = copy.deepcopy(source_entity)
        return
    if current is None:
        raise WorkflowFailure(f"cannot apply selected field for missing {entity}:{object_id}")
    present, value = _selector_value(source, selector)
    if field == "parameters":
        values = current.setdefault("parameters", {})
        if not isinstance(values, dict):
            raise WorkflowFailure(f"parameter map is invalid for {object_id}")
        if present:
            values[key] = copy.deepcopy(value)
        else:
            values.pop(key, None)
        return
    if field == "$extensions":
        values = current.setdefault("extensions", {})
        if not isinstance(values, dict):
            raise WorkflowFailure(f"extension map is invalid for {object_id}")
        if present:
            values[key] = copy.deepcopy(value)
        else:
            values.pop(key, None)
        return
    if field in {"device_ids", "asset_ids"} and key:
        values = current.setdefault(field, [])
        if not isinstance(values, list):
            raise WorkflowFailure(f"stable id list is invalid for {object_id}")
        if bool(value) and key not in values:
            values.append(key)
        elif not value:
            values[:] = [item for item in values if item != key]
        return
    if field.endswith("/order"):
        parent_field = field.split("/", 1)[0]
        current[parent_field] = copy.deepcopy(value)
        return
    parts = field.split(".")
    parent: Any = current
    for part in parts[:-1]:
        if not isinstance(parent, dict):
            raise WorkflowFailure(f"nested selector path is invalid: {field}")
        parent = parent.setdefault(part, {})
    if not isinstance(parent, dict):
        raise WorkflowFailure(f"selector path is invalid: {field}")
    if key and isinstance(parent.get(parts[-1]), dict):
        values = parent[parts[-1]]
        if present:
            values[key] = copy.deepcopy(value)
        else:
            values.pop(key, None)
    elif present:
        parent[parts[-1]] = copy.deepcopy(value)
    else:
        parent.pop(parts[-1], None)


def _normalized_semantics(project: dict[str, Any]) -> dict[str, Any]:
    value = copy.deepcopy(project)
    for key in ("revision_id", "revision", "parent_revision_id"):
        value.pop(key, None)
    for key in ("tracks", "devices", "patterns", "clips", "automation",
                "modulations", "assets", "outputs"):
        rows = value.get(key)
        if isinstance(rows, list):
            rows.sort(key=lambda item: str(item.get("id", "")) if isinstance(item, dict) else "")
    for track in value.get("tracks", []) if isinstance(value.get("tracks"), list) else []:
        if isinstance(track, dict) and isinstance(track.get("sends"), list):
            track["sends"].sort(key=lambda item: str(item.get("id", "")) if isinstance(item, dict) else "")
    for device in value.get("devices", []) if isinstance(value.get("devices"), list) else []:
        if isinstance(device, dict) and isinstance(device.get("pads"), list):
            device["pads"].sort(key=lambda item: str(item.get("id", "")) if isinstance(item, dict) else "")
    for pattern in value.get("patterns", []) if isinstance(value.get("patterns"), list) else []:
        if isinstance(pattern, dict) and isinstance(pattern.get("notes"), list):
            pattern["notes"].sort(key=lambda item: str(item.get("id", "")) if isinstance(item, dict) else "")
    return value


def _all_text(value: Any) -> list[str]:
    if isinstance(value, dict):
        found: list[str] = []
        for key, child in value.items():
            found.append(str(key))
            found.extend(_all_text(child))
        return found
    if isinstance(value, list):
        found = []
        for child in value:
            found.extend(_all_text(child))
        return found
    return [str(value)] if isinstance(value, str) else []


def _normalized_text(value: str) -> str:
    return re.sub(r"[^0-9a-z]+", "", value.casefold())


class CompareWorkflow:
    def __init__(self, binary: Path, cli_binary: Path, screen: str) -> None:
        self.binary = binary.resolve(strict=True)
        self.cli_binary = cli_binary.resolve(strict=True)
        self.screen = screen
        self.started = datetime.now(timezone.utc)
        self.run_id = self.started.strftime("%Y%m%dT%H%M%SZ") + "-" + str(os.getpid())
        self.out = SCRATCH / self.run_id
        self.private = self.out / "private"
        self.home = self.private / "home"
        self.xdg = self.private / "xdg"
        self.gateway_dir = self.private / "gateway"
        self.gateway_socket = self.gateway_dir / "gateway.sock"
        self.debug_socket = self.private / "debug.sock"
        self.log_path = self.out / "desktop.log"
        self.evidence_path = self.out / "evidence.json"
        self.prefix = "cp-" + self.started.strftime("%H%M%S") + "-" + str(os.getpid())
        self.sample_rate = 48_000
        self.start_frame = 1_536_000  # bar 17 / QN 64 at 120 BPM, inclusive
        self.end_frame = 2_304_000    # bar 25 / QN 96 at 120 BPM, exclusive
        self.base_branch = "drop-" + self.prefix + "-base"
        self.branch_a = "drop-" + self.prefix + "-A"
        self.branch_b = "drop-" + self.prefix + "-B"
        self.filter_id = "drop." + self.prefix + ".chord_filter"
        self.bus_id = "drop." + self.prefix + ".chord_bus"
        self.saturation_id = "drop." + self.prefix + ".upper.saturation"
        self.automation_id = "drop." + self.prefix + ".kick.recovery"
        self.envelope_id = "drop." + self.prefix + ".chord_envelope"
        self.evidence: dict[str, Any] = {
            "harness": "tests/workflow/compare.py",
            "run_id": self.run_id,
            "started_utc": self.started.isoformat(),
            "status": "RUNNING",
            "binary": str(self.binary),
            "cli_binary": str(self.cli_binary),
            "display": {"expected": "QHD >= 2560x1440", "xvfb_screen": screen,
                        "qt_scale_factor": 1, "text_scale_percent": 125},
            "isolation": {
                "scratch": str(self.out), "private_home": str(self.home),
                "private_xdg": str(self.xdg), "gateway_socket": str(self.gateway_socket),
                "debug_socket": str(self.debug_socket),
                "pipewire": "tests/pipewire/run-private.sh; private silent null sink",
                "display_server": "xvfb-run; no user display/audio session",
                "snapshot_access": "read-only standalone divisi-cli against this run's private .divisi root",
            },
            "expected_public_ui_ids": [
                "workspace.studio|dock.compare", "sidebar.collaboration", "branch.refresh",
                "branch.switch:<private-base>", "compare.panel", "compare.source.0/1/2",
                "compare.startFrame", "compare.endFrame", "compare.prepareBlind",
                "compare.slot.0/1/2", "compare.pause/resume/stop/reveal/match",
                "monitor.exit", "workspace.analyze|dock.analysis", "analysis.run",
                "analysis.view.waveform", "analysis.view.phase", "workspace.arrange",
                "track:<Drop-chord-bus>", "dialValue:<Drop-filter>/cutoff", "project.kit",
                "source.submit", "display.settings/scale", "collaboration.stash/preview/commit",
                "change:<selector>", "keep:<conflicting-selector>", "edit.undo",
            ],
            "steps": [],
            "artifacts": {},
            "evidence_gaps": [],
            "manual_review_required": [],
            "graph_adoption_diagnostics": {},
        }
        self.proc: subprocess.Popen[bytes] | None = None
        self.log_file: Any = None
        self.bridge: DebugBridgeClient | None = None
        self.project_path: Path | None = None
        self.branch_order: list[str] = []
        self.main_initial: dict[str, Any] = {}
        self.main_initial_revision = ""
        self.main_initial_project_id = ""
        self.drop_base_revision = ""
        self.base_manual_revision = ""
        self.current_manual_project: dict[str, Any] = {}
        self.current_manual_revision = ""
        self.selected_source_selectors: dict[str, list[dict[str, Any]]] = {}
        self.selected_source_values: dict[str, list[dict[str, Any]]] = {}
        self.drop_base_project: dict[str, Any] = {}
        self.source_projects: dict[str, dict[str, Any]] = {}
        self.before_monitor: dict[str, Any] = {}
        self.smoke_mode = False

    def flush(self) -> None:
        self.evidence["updated_utc"] = datetime.now(timezone.utc).isoformat()
        self.out.mkdir(mode=0o700, parents=True, exist_ok=True)
        path_tmp = self.evidence_path.with_suffix(".json.tmp")
        path_tmp.write_text(json.dumps(self.evidence, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        path_tmp.chmod(0o600)
        path_tmp.replace(self.evidence_path)
        self.evidence_path.chmod(0o600)

    def step(self, name: str, expected: Any, observed: Any, *, ok: bool,
             artifacts: list[str] | None = None, details: dict[str, Any] | None = None) -> None:
        record: dict[str, Any] = {"step": name, "status": "PASSED" if ok else "NOT_PASSED",
                                  "expected": expected, "observed": observed}
        if artifacts:
            record["artifacts"] = [str(Path(path).resolve()) for path in artifacts]
        if details:
            record["details"] = details
        self.evidence["steps"].append(record)
        if not ok:
            self.evidence["evidence_gaps"].append({"item": name, "status": "NOT_PASSED",
                                                    "expected": expected, "observed": observed})
        self.flush()
        if not ok:
            raise WorkflowFailure(f"{name}: expected {expected!r}, observed {observed!r}")

    def manual_review(self, screenshot: Path, check: str) -> None:
        absolute = str(screenshot.resolve())
        self.require(screenshot.is_file(), "manual_review_screenshot_artifact_exists",
                     True, screenshot.is_file(), artifacts=[absolute])
        self.evidence["manual_review_required"].append({
            "path": absolute, "check": check, "status": "NOT_RUN",
        })
        self.flush()

    def skipped(self, name: str, reason: str) -> None:
        self.evidence["steps"].append({"step": name, "status": "SKIPPED", "expected": "when feasible",
                                        "observed": reason})
        self.evidence["evidence_gaps"].append({"item": name, "status": "SKIPPED", "reason": reason})
        self.flush()

    def note_gap(self, name: str, expected: Any, observed: Any,
                 *, artifacts: list[str] | None = None) -> None:
        record: dict[str, Any] = {"step": name, "status": "NOT_PASSED",
                                  "expected": expected, "observed": observed}
        if artifacts:
            record["artifacts"] = [str(Path(path).resolve()) for path in artifacts]
        self.evidence["steps"].append(record)
        self.evidence["evidence_gaps"].append({"item": name, "status": "NOT_PASSED",
                                               "expected": expected, "observed": observed})
        self.flush()

    def artifact(self, name: str, path: Path) -> str:
        absolute = str(path.resolve())
        self.evidence["artifacts"][name] = absolute
        self.flush()
        return absolute

    def write_json_artifact(self, name: str, value: Any) -> str:
        path = self.out / (re.sub(r"[^A-Za-z0-9_.-]+", "-", name) + ".json")
        path.write_text(json.dumps(value, ensure_ascii=False, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        path.chmod(0o600)
        return self.artifact(name, path)

    def require(self, condition: bool, name: str, expected: Any, observed: Any,
                *, artifacts: list[str] | None = None, details: dict[str, Any] | None = None) -> None:
        self.step(name, expected, observed, ok=bool(condition), artifacts=artifacts, details=details)

    def private_directories(self) -> None:
        self.out.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.out.chmod(0o700)
        for path in (self.private, self.home, self.xdg, self.xdg / "config", self.xdg / "data",
                     self.xdg / "cache", self.xdg / "state", self.gateway_dir):
            path.mkdir(mode=0o700, parents=True, exist_ok=True)
            path.chmod(0o700)
        self.log_file = self.log_path.open("wb")
        os.chmod(self.log_path, 0o600)
        self.flush()


    def start_desktop(self) -> None:
        if not PYTHON.is_file() or not os.access(PYTHON, os.X_OK):
            raise WorkflowFailure(f"uv-managed interpreter is missing: {PYTHON}")
        if not PIPEWIRE_RUNNER.is_file() or not os.access(PIPEWIRE_RUNNER, os.X_OK):
            raise WorkflowFailure(f"private PipeWire runner is unavailable: {PIPEWIRE_RUNNER}")
        if shutil.which("xvfb-run") is None:
            raise WorkflowFailure("required command is unavailable: xvfb-run")
        if self.gateway_socket.exists() or self.debug_socket.exists():
            raise WorkflowFailure("refusing to replace a private gateway or DebugBridge socket")
        home, xdg = self.home, self.xdg
        env = sanitized_subprocess_environment()
        env.update({
            "HOME": str(home), "TMPDIR": "/tmp",
            "XDG_CONFIG_HOME": str(xdg / "config"), "XDG_DATA_HOME": str(xdg / "data"),
            "XDG_CACHE_HOME": str(xdg / "cache"), "XDG_STATE_HOME": str(xdg / "state"),
            "DIVISI_SOCKET": str(self.gateway_socket), "DIVISI_DEV_BRIDGE": "1",
            "PYTHONPATH": str(ROOT / "python"), "QT_QPA_PLATFORM": "xcb",
            "QT_SCALE_FACTOR": "1", "QSG_RHI_BACKEND": "opengl", "LIBGL_ALWAYS_SOFTWARE": "1",
        })
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "QT_QUICK_BACKEND",
                    "PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR", "PIPEWIRE_CONFIG_PREFIX",
                    "PIPEWIRE_CONFIG_NAME", "WIREPLUMBER_CONFIG_DIR", "DBUS_SESSION_BUS_ADDRESS"):
            env.pop(key, None)
        command = [
            str(PIPEWIRE_RUNNER), "env", f"HOME={home}", f"XDG_CONFIG_HOME={xdg / 'config'}",
            f"XDG_DATA_HOME={xdg / 'data'}", f"XDG_CACHE_HOME={xdg / 'cache'}",
            f"XDG_STATE_HOME={xdg / 'state'}", "xvfb-run", "-a", "-s", f"-screen 0 {self.screen}",
            str(self.binary), "--demo", "--socket", str(self.gateway_dir),
            "--debug-socket", str(self.debug_socket),
        ]
        self.evidence["launch"] = {"executable": str(self.binary), "argument_contract": [
            "--demo", "--socket <private gateway directory>", "--debug-socket <private socket>"],
            "working_directory": str(ROOT), "screen": self.screen}
        self.flush()
        self.proc = subprocess.Popen(command, cwd=ROOT, env=env, stdout=self.log_file,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.bridge = self.connect_bridge(45)
        start = time.monotonic()
        def startup_state() -> dict[str, Any] | None:
            ref = self.active_ref()
            if ref.get("branch") and ref.get("revision"):
                return {"active_ref": ref, "status": self.read("status.message", "text").get("text", "")}
            status = self.read("status.message", "text").get("text", "")
            engine = self.engine_ref()
            if isinstance(status, str) and any(word in status for word in ("失败", "错误")):
                return {"startup_error": status, "active_ref": ref, "engine": engine}
            return None

        try:
            startup = self.wait_for("private desktop publishes a project ref or visible startup error",
                                    startup_state, timeout=45)
        except TimeoutError as error:
            try:
                status_text: Any = self.read("status.message", "text").get("text")
            except BaseException as status_error:
                status_text = {"read_error": str(status_error)}
            try:
                screenshot = self.capture("desktop-startup-timeout")
                screenshot_path: str | None = str(screenshot.resolve())
            except BaseException as screenshot_error:
                screenshot_path = None
                status_text = {"status": status_text, "screenshot_error": str(screenshot_error)}
            diagnostics = {"project": self.project_state(), "engine": self.engine_ref(),
                           "status_message": status_text, "screenshot": screenshot_path}
            self.record("private_desktop_startup_timeout_diagnostics", diagnostics)
            raise WorkflowFailure(f"{error}; startup_state={json.dumps(diagnostics, ensure_ascii=False)}") from error
        if "startup_error" in startup:
            self.record("isolated_desktop_visible_startup_error", startup)
            raise WorkflowFailure(f"isolated desktop startup reported: {startup['startup_error']}")
        initial_ref = startup["active_ref"]
        self.record("isolated_desktop_started", {
            "pid": self.proc.pid, "gateway_socket": str(self.gateway_socket),
            "debug_socket": str(self.debug_socket), "active_ref": initial_ref,
            "startup_wait_ms": round((time.monotonic() - start) * 1000),
            "snapshot_inspection": "standalone CLI on the fresh GUI-created project",
        })

    def record(self, name: str, result: Any) -> None:
        self.evidence["steps"].append({"step": name, "status": "PASSED", "expected": "observed action",
                                        "observed": result})
        self.flush()

    def _assert_process(self) -> None:
        if self.proc is not None and self.proc.poll() is not None:
            raise WorkflowFailure(f"isolated desktop exited with status {self.proc.returncode}; see {self.log_path}")

    def connect_bridge(self, timeout: float) -> DebugBridgeClient:
        deadline = time.monotonic() + timeout
        last_error: BaseException | None = None
        while time.monotonic() < deadline:
            self._assert_process()
            try:
                return DebugBridgeClient(str(self.debug_socket), timeout=10)
            except (OSError, TimeoutError) as error:
                last_error = error
                time.sleep(0.1)
        raise WorkflowFailure(f"private DebugBridge did not open: {type(last_error).__name__}")

    def dbg(self, operation: str, **params: Any) -> dict[str, Any]:
        self._assert_process()
        if self.bridge is None:
            raise WorkflowFailure("DebugBridge is not connected")
        return self.bridge.request(operation, **params)

    def stats(self) -> dict[str, Any]:
        result = self.dbg("stats").get("controller", {})
        if not isinstance(result, dict):
            raise WorkflowFailure("DebugBridge controller snapshot is not an object")
        return result

    def transport(self) -> dict[str, Any]:
        value = self.stats().get("transport", {})
        if not isinstance(value, dict):
            raise WorkflowFailure("DebugBridge transport snapshot is unavailable")
        return value

    def project_state(self) -> dict[str, Any]:
        value = self.stats().get("project", {})
        return value if isinstance(value, dict) else {}

    def active_ref(self) -> dict[str, str]:
        value = self.project_state()
        return {"branch": str(value.get("branchName", "")), "revision": str(value.get("revisionId", ""))}

    def engine_ref(self) -> dict[str, Any]:
        engine = self.dbg("stats").get("engine", {})
        if not isinstance(engine, dict):
            return {}
        return {
            "branch": str(engine.get("active_branch", "")),
            "revision": str(engine.get("active_revision", "")),
            "compiling": engine.get("graph_compiling"),
            "has_error": bool(engine.get("graph_error")),
        }

    @staticmethod
    def _safe_diagnostic_value(value: Any) -> Any:
        sensitive = re.compile(r"(?i)(token|password|secret|credential|authorization|cookie|api[_ -]?key)")
        if value is None or isinstance(value, (bool, int, float)):
            return value
        if isinstance(value, str):
            if sensitive.search(value):
                return "[redacted]"
            return value[:240]
        if isinstance(value, dict):
            return {
                str(key)[:80]: CompareWorkflow._safe_diagnostic_value(item)
                for key, item in list(value.items())[:12]
                if not sensitive.search(str(key))
            }
        if isinstance(value, (list, tuple)):
            return [CompareWorkflow._safe_diagnostic_value(item) for item in value[:12]]
        return f"<{type(value).__name__}>"


    def _graph_adoption_snapshot(self, expected_ref: dict[str, str]) -> dict[str, Any]:
        response = self.dbg("stats")
        controller = response.get("controller", {})
        engine = response.get("engine", {})
        controller = controller if isinstance(controller, dict) else {}
        engine = engine if isinstance(engine, dict) else {}
        project = controller.get("project", {})
        transport = controller.get("transport", {})
        project = project if isinstance(project, dict) else {}
        transport = transport if isinstance(transport, dict) else {}
        graph_error = engine.get("graph_error")
        reported_request = {
            key: self._safe_diagnostic_value(value)
            for key, value in _allowed_engine_request(engine).items()
        }
        stats_counters = _allowed_engine_counters(engine)
        try:
            ui_status = self.read("status.message", "text").get("text", "")
        except (OSError, RuntimeError, ValueError, KeyError, TypeError) as error:
            ui_status = f"<unavailable:{type(error).__name__}>"
        engine_ref = {
            "branch": str(engine.get("active_branch", "")),
            "revision": str(engine.get("active_revision", "")),
            "compiling": engine.get("graph_compiling"),
            "has_error": bool(graph_error),
        }
        active_ref = {
            "branch": str(project.get("branchName", "")),
            "revision": str(project.get("revisionId", "")),
        }
        adopted = engine_ref["branch"] == expected_ref["branch"] \
            and engine_ref["revision"] == expected_ref["revision"] \
            and engine_ref["compiling"] is False and engine_ref["has_error"] is False
        return {
            "active_ref": active_ref,
            "requested_ref": {
                "expected": dict(expected_ref),
                "reported": reported_request,
            },
            "engine": {
                "active_ref": engine_ref,
                "graph_compile": {"compiling": engine.get("graph_compiling")},
                "graph_error": self._safe_diagnostic_value(graph_error),
                "counters": stats_counters,
            },
            "project": {
                "id": self._safe_diagnostic_value(project.get("projectId", project.get("id"))),
                "branch": self._safe_diagnostic_value(project.get("branchName")),
                "current_revision": self._safe_diagnostic_value(project.get("revisionId")),
                "loading": project.get("loading"),
            },
            "transport": {
                key: self._safe_diagnostic_value(transport.get(key))
                for key in ("playing", "playheadQuarterNotes", "playheadFrames")
                if key in transport
            },

            "ui_status": self._safe_diagnostic_value(ui_status),
            "graph_adopted": adopted,
            "_engine_ref": engine_ref,
        }

    def wait_for_graph_adoption(self, phase: str, expected_ref: dict[str, str]) -> dict[str, Any]:
        started = time.monotonic()
        transitions: list[dict[str, Any]] = []
        previous_signature: str | None = None
        last_state: dict[str, Any] = {}

        def track_transition(state: dict[str, Any]) -> None:
            nonlocal previous_signature
            payload = {key: value for key, value in state.items()
                       if key not in {"elapsed_seconds", "_engine_ref"}}
            signature_payload = copy.deepcopy(payload)
            engine = signature_payload.get("engine")
            if isinstance(engine, dict) and isinstance(engine.get("counters"), dict):
                engine["counters"].pop("rendered_callbacks", None)
            signature = json.dumps(signature_payload, ensure_ascii=False, sort_keys=True, default=str)
            if signature != previous_signature:
                if len(transitions) < 12:
                    transitions.append(copy.deepcopy(payload))
                else:
                    transitions[-1] = copy.deepcopy(payload)
                previous_signature = signature

        def sample() -> dict[str, Any] | None:
            try:
                state = self._graph_adoption_snapshot(expected_ref)
            except (OSError, RuntimeError, ValueError, KeyError, TypeError) as error:
                state = {"snapshot_error": type(error).__name__}
            state["elapsed_seconds"] = round(time.monotonic() - started, 3)
            last_state.clear()
            last_state.update(state)
            track_transition(state)
            return state if state.get("graph_adopted") is True else None

        label = f"Live main graph adopts {phase} revision"
        try:
            result = self.wait_for(label, sample, timeout=45)
        except TimeoutError:
            try:
                final_state = self._graph_adoption_snapshot(expected_ref)
                final_state["elapsed_seconds"] = round(time.monotonic() - started, 3)
                last_state.clear()
                last_state.update(final_state)
                track_transition(final_state)
            except (OSError, RuntimeError, ValueError, KeyError, TypeError) as error:
                last_state["final_snapshot_error"] = type(error).__name__
            screenshot: str | None = None
            screenshot_error: str | None = None
            try:
                screenshot = str(self.capture(f"{phase}-graph-adoption-timeout").resolve())
            except (OSError, RuntimeError, ValueError, WorkflowFailure) as error:
                screenshot_error = type(error).__name__
            self.evidence.setdefault("graph_adoption_diagnostics", {})[phase] = {
                "status": "NOT_PASSED",
                "timeout_seconds": 45,
                "elapsed_seconds": round(time.monotonic() - started, 3),
                "state_transitions": transitions,
                "last_state": {key: value for key, value in last_state.items() if not key.startswith("_")},
                "screenshot": screenshot,
                "screenshot_error": screenshot_error,
            }
            self.flush()
            raise
        self.evidence.setdefault("graph_adoption_diagnostics", {})[phase] = {
            "status": "PASSED",
            "timeout_seconds": 45,
            "elapsed_seconds": round(time.monotonic() - started, 3),
            "state_transitions": transitions,
            "last_state": {key: value for key, value in result.items() if not key.startswith("_")},
        }
        self.flush()
        return result["_engine_ref"]

    def ui_bounds(self, name: str) -> dict[str, Any] | None:
        try:
            value = self.dbg("bounds", objectName=name)
        except (RuntimeError, OSError, ValueError):
            return None
        return value if isinstance(value, dict) else None

    def wait_for(self, label: str, predicate: Callable[[], Any], timeout: float = 25) -> Any:
        deadline = time.monotonic() + timeout
        last: Any = None
        while time.monotonic() < deadline:
            self._assert_process()
            try:
                last = predicate()
                if last:
                    return last
            except (OSError, RuntimeError, ValueError, KeyError, TypeError):
                pass
            time.sleep(0.12)
        raise TimeoutError(f"timed out waiting for {label}; last observed={last!r}")

    def click(self, name: str, *, timeout: float = 12, x: float | None = None, y: float | None = None) -> dict[str, Any]:
        def ready() -> dict[str, Any] | None:
            item = self.ui_bounds(name)
            if item and item.get("visible") is True and item.get("enabled") is True:
                return item
            return None
        item = self.wait_for(f"public UI control {name} visible and enabled", ready, timeout)
        params: dict[str, Any] = {"objectName": name}
        if x is not None and y is not None:
            params.update({"x": x, "y": y})
        result = self.dbg("click", **params)
        self.record("real_ui_click:" + name, {"bounds": item.get("bounds"), "result": result})
        return result

    def click_at(self, x: float, y: float, label: str) -> None:
        result = self.dbg("click", windowX=float(x), windowY=float(y))
        self.record("real_ui_click_at:" + label, {"x": x, "y": y, "result": result})

    def read(self, name: str, *properties: str) -> dict[str, Any]:
        result = self.dbg("read", objectName=name, properties=list(properties))
        values = result.get("values", {})
        if not isinstance(values, dict):
            raise WorkflowFailure(f"readback for {name} did not return a values object")
        return values

    def click_if_available(self, name: str) -> bool:
        item = self.ui_bounds(name)
        if item and item.get("visible") is True and item.get("enabled") is True:
            self.click(name)
            return True
        return False

    def set_text(self, name: str, value: str, *, entry: bool = False) -> None:
        item = self.wait_for(f"text input {name} visible and enabled", lambda: (
            bounds if (bounds := self.ui_bounds(name)) and bounds.get("visible") is True
            and bounds.get("enabled") is True else None))
        if entry:
            self.dbg("click", objectName=name)
            input_name = name + ".input"
            self.wait_for(f"Entry editor {input_name}", lambda: (
                bounds if (bounds := self.ui_bounds(input_name)) and bounds.get("visible") is True
                and bounds.get("enabled") is True else None))
            target = input_name
        else:
            self.dbg("click", objectName=name)
            target = name
        self.dbg("key", objectName=target, key="A", modifiers=["ctrl"])
        self.dbg("key", objectName=target, text=str(value))
        self.dbg("key", objectName=target, key="Enter")
        self.record("real_ui_text_entry:" + name, {"requested_value": value, "bounds": item.get("bounds")})

    def tree(self, *, label: str, max_depth: int = 16) -> dict[str, Any]:
        response = self.dbg("tree", maxDepth=max_depth)
        path = self.out / (re.sub(r"[^A-Za-z0-9_.-]+", "-", label) + "-ui-tree.json")
        path.write_text(json.dumps(response, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        path.chmod(0o600)
        self.artifact(label + "_ui_tree", path)
        return response

    def capture(self, label: str) -> Path:
        response = self.dbg("screenshot", timeoutMs=5000)
        image = response.get("image", "")
        if response.get("encoding") != "png-base64" or not isinstance(image, str) or not image:
            raise WorkflowFailure(f"screenshot capture failed at {label}")
        data = base64.b64decode(image, validate=True)
        path = self.out / (label + ".png")
        path.write_bytes(data)
        path.chmod(0o600)
        self.artifact("screenshot_" + label, path)
        return path

    def discover_project_root(self) -> Path:
        def found() -> Path | None:
            candidates = list((self.xdg / "data").rglob("Untitled-*.divisi"))
            candidates = [path for path in candidates if path.is_dir() and not path.is_symlink()]
            if len(candidates) == 1:
                root = candidates[0].resolve(strict=True)
                if root.is_relative_to(self.private.resolve()):
                    return root
            if len(candidates) > 1:
                raise WorkflowFailure("more than one GUI-created Untitled project exists in this private run")
            return None

        self.project_path = self.wait_for("fresh GUI-created private .divisi repository", found, timeout=20)
        self.evidence["isolation"]["project_root"] = str(self.project_path)
        self.flush()
        return self.project_path

    def local_cli_environment(self) -> dict[str, str]:
        env = sanitized_subprocess_environment()
        env.update({
            "HOME": str(self.home), "TMPDIR": str(self.private),
            "XDG_CONFIG_HOME": str(self.xdg / "config"), "XDG_DATA_HOME": str(self.xdg / "data"),
            "XDG_CACHE_HOME": str(self.xdg / "cache"), "XDG_STATE_HOME": str(self.xdg / "state"),
        })
        return env

    def local_snapshot(self, *, branch: str | None = None, revision: str | None = None,
                       label: str | None = None) -> dict[str, Any]:
        if self.project_path is None:
            raise WorkflowFailure("local snapshot requires the fresh private GUI project path")
        root = self.project_path.resolve(strict=True)
        if root.is_symlink() or not root.is_relative_to(self.private.resolve()):
            raise WorkflowFailure("refusing local CLI access outside the private run project root")
        if bool(branch) == bool(revision):
            raise WorkflowFailure("local snapshot requires exactly one committed branch or revision selector")
        command = [str(self.cli_binary), "snapshot", "--project", str(root)]
        command.extend(["--branch", branch] if branch else ["--revision", str(revision)])
        result = subprocess.run(command, cwd=ROOT, env=self.local_cli_environment(), text=True, encoding="utf-8",
                                capture_output=True, timeout=120, check=False)
        if result.returncode != 0:
            raise WorkflowFailure(f"standalone divisi-cli snapshot failed for {branch or revision}")
        project = parse_cli_json(result.stdout, "local immutable project snapshot")
        if not isinstance(project.get("revision_id"), str) or not project.get("revision_id"):
            raise WorkflowFailure("standalone divisi-cli snapshot omitted revision_id")
        if revision and project.get("revision_id") != revision:
            raise WorkflowFailure("standalone divisi-cli returned a different immutable revision")
        if label:
            artifact = self.write_json_artifact(label.replace(" ", "_"), project)
            self.record("standalone_cli_immutable_snapshot:" + label, {
                "branch": branch, "revision": project["revision_id"], "project_id": project.get("id"),
                "sample_rate": project.get("sample_rate"), "artifact": artifact,
                "project_root": str(root),
            })
        return project

    def cli_branches(self) -> dict[str, dict[str, Any]]:
        mapped: dict[str, dict[str, Any]] = {}
        for name in ("main", self.base_branch, self.branch_a, self.branch_b):
            project = self.local_snapshot(branch=name)
            mapped[name] = {"name": name, "head_revision": project["revision_id"]}
        return mapped

    def cli_project(self, branch: str, revision: str, *, label: str) -> dict[str, Any]:
        return self.local_snapshot(revision=revision, label=label)

    def cli_head(self, branch: str, inventory: dict[str, dict[str, Any]] | None = None) -> str:
        row = inventory.get(branch) if inventory is not None else None
        if isinstance(row, dict) and isinstance(row.get("head_revision"), str):
            return str(row["head_revision"])
        return str(self.local_snapshot(branch=branch)["revision_id"])

    def record_main_transport(self, label: str) -> dict[str, Any]:
        value = self.transport()
        self.record(label, {"project": self.active_ref(), "transport": value})
        return value

    def ensure_paused_and_measure(self) -> dict[str, Any]:
        value = self.transport()
        if value.get("playing") is True:
            self.click("transport.play")
            self.wait_for("main transport paused", lambda: (
                state if (state := self.transport()).get("playing") is False else None))
        before = self.transport()
        self.click("transport.play")
        started = self.wait_for("main transport started via real Play click", lambda: (
            state if (state := self.transport()).get("playing") is True else None))
        self.wait_for("paused-state playhead moved", lambda: (
            state if (state := self.transport()).get("playing") is True
            and _number(state.get("playheadQuarterNotes")) is not None
            and not _same_number(state.get("playheadQuarterNotes"), started.get("playheadQuarterNotes")) else None),
            timeout=8)
        self.click("transport.play")
        paused = self.wait_for("main transport paused after playhead measurement", lambda: (
            state if (state := self.transport()).get("playing") is False else None))
        time.sleep(0.15)
        later = self.transport()
        self.require(later.get("playing") is False, "transport_still_paused_during_measurement",
                     False, later.get("playing"))
        stable = _same_number(paused.get("playheadQuarterNotes"), later.get("playheadQuarterNotes"))
        self.require(stable, "paused_playhead_measurement", "paused and stable playhead",
                     {"before": before.get("playheadQuarterNotes"),
                      "after_play": started.get("playheadQuarterNotes"),
                      "paused": paused.get("playheadQuarterNotes"),
                      "still_paused": later.get("playing")})
        return paused

    def open_menu_and_create_new(self) -> dict[str, Any]:
        before = self.active_ref()
        before_name = str(self.project_state().get("projectName", ""))
        before_revision = before.get("revision", "")
        self.click("project.menu")
        self.click("project.new")
        popup_tree = self.tree(label="new_project_confirmation", max_depth=18)
        nodes = _tree_nodes(popup_tree)
        screen_width, screen_height = (int(part) for part in self.screen.split("x")[:2])
        popups: list[tuple[dict[str, Any], dict[str, float]]] = []
        for node in nodes:
            box = node.get("bounds", {})
            if "PopupItem" not in str(node.get("type", "")) or node.get("visible") is not True:
                continue
            rect = {key: float(box.get(key, 0.0)) for key in ("x", "y", "width", "height")}
            if 250 <= rect["width"] <= 700 and 100 <= rect["height"] <= 350 and \
                    abs(rect["x"] + rect["width"] / 2 - screen_width / 2) < screen_width * 0.2 and \
                    abs(rect["y"] + rect["height"] / 2 - screen_height / 2) < screen_height * 0.2:
                popups.append((node, rect))
        self.require(len(popups) == 1, "new_project_confirmation_popup",
                     "one measured centered confirmation popup", [item[1] for item in popups],
                     artifacts=[self.evidence["artifacts"]["new_project_confirmation_ui_tree"]])
        popup, box = popups[0]
        buttons: list[tuple[dict[str, Any], dict[str, float]]] = []
        for node in _children(popup):
            rect = node.get("bounds", {})
            measured = {key: float(rect.get(key, 0.0)) for key in ("x", "y", "width", "height")}
            cx = measured["x"] + measured["width"] / 2
            cy = measured["y"] + measured["height"] / 2
            if node.get("visible") is True and node.get("enabled") is True and \
                    34 <= measured["width"] <= 120 and 20 <= measured["height"] <= 54 and \
                    cy >= box["y"] + box["height"] * 0.58 and cx >= box["x"] + box["width"] * 0.5:
                buttons.append((node, measured))
        self.require(bool(buttons), "new_project_continue_button",
                     "measured enabled bottom-right public confirmation control", [b for _, b in buttons],
                     artifacts=[self.evidence["artifacts"]["new_project_confirmation_ui_tree"]])
        button, button_box = max(buttons, key=lambda pair: pair[1]["x"] + pair[1]["width"] / 2)
        screenshot = self.capture("new-project-confirmation")
        self.click_at(button_box["x"] + button_box["width"] / 2,
                      button_box["y"] + button_box["height"] / 2,
                      "measured-new-project-confirmation")
        def new_project_loaded() -> dict[str, Any] | None:
            state = self.project_state()
            engine = self.engine_ref()
            if state.get("loading") is False and state.get("revisionId") \
                    and state.get("revisionId") != before_revision \
                    and engine.get("revision") == state.get("revisionId") \
                    and engine.get("compiling") is False and engine.get("has_error") is False:
                return {"project": state, "engine": engine}
            return None

        new_state = self.wait_for("DebugBridge observes New project graph adoption", new_project_loaded, timeout=50)
        self.discover_project_root()
        project = self.local_snapshot(branch="main", label="fresh_master_only_before_kit")
        revision = str(project.get("revision_id", ""))
        self.require(new_state["project"].get("revisionId") == revision,
                     "new_project_gui_and_local_cli_revision_agree",
                     new_state["project"].get("revisionId"), revision)
        tracks = project.get("tracks", [])
        devices = project.get("devices", [])
        clean = isinstance(tracks, list) and len(tracks) == 1 and \
            sum(track.get("kind") == "master" for track in tracks if isinstance(track, dict)) == 1 and \
            isinstance(devices, list) and not devices and not project.get("clips") and \
            not project.get("automation") and not project.get("modulations") and \
            all(not pattern.get("notes") for pattern in project.get("patterns", []) if isinstance(pattern, dict))
        self.require(clean, "gui_created_fresh_master_only_project",
                     "one Master track, no device, empty arrangement", {
                         "project_id": project.get("id"), "revision": revision,
                         "sample_rate": project.get("sample_rate"),
                         "track_kinds": [t.get("kind") for t in tracks if isinstance(t, dict)],
                         "device_count": len(devices), "clip_count": len(project.get("clips", [])),
                         "automation_count": len(project.get("automation", [])),
                     }, artifacts=[self.evidence["artifacts"]["fresh_master_only_before_kit"],
                                   str(screenshot.resolve())])
        self.require(int(project.get("sample_rate", 0)) == self.sample_rate,
                     "fresh_project_sample_rate", self.sample_rate, project.get("sample_rate"))
        self.record("New_created_fresh_project", {
            "previous_active_ref": before, "previous_project_name": before_name,
            "new_project_path": str(self.project_path), "new_project_id": project.get("id"),
            "new_revision": revision, "engine": new_state["engine"],
        })
        self.main_initial_revision = revision
        self.main_initial = project
        self.main_initial_project_id = str(project.get("id", ""))
        return project

    def install_trusted_drop_kit(self) -> dict[str, Any]:
        before_revision = self.main_initial_revision
        self.require(self.active_ref().get("revision") == before_revision,
                     "kit_install_starts_from_fresh_main_head", before_revision, self.active_ref())
        current = self.local_snapshot(branch="main")
        self.require(current.get("revision_id") == before_revision,
                     "kit_install_local_snapshot_matches_fresh_head", before_revision,
                     current.get("revision_id"))
        self.click("project.menu")
        self.click("project.kit")
        self.wait_for("trusted built-in Drop kit install dialog", lambda: (
            item if (item := self.ui_bounds("source.submit")) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=20)
        form = self.read("source.submit", "label", "enabled")
        self.require(form.get("label") == "生成并安装" and form.get("enabled") is True,
                     "kit_action_is_trusted_builtin_install_form",
                     {"label": "生成并安装", "enabled": True}, form)
        dialog_screenshot = self.capture("trusted-drop-kit-install-dialog")
        self.click("source.submit")
        new_ref = self.wait_for("trusted-kit UI commit is active in Studio", lambda: (
            ref if (ref := self.active_ref()).get("revision")
            and ref.get("revision") != before_revision
            and self.project_state().get("loading") is False
            and self.engine_ref().get("revision") == ref.get("revision")
            and self.engine_ref().get("compiling") is False else None), timeout=90)
        project = self.local_snapshot(branch="main", label="fresh_master_plus_trusted_drop_kit")
        revision = str(project.get("revision_id", ""))
        self.require(new_ref.get("revision") == revision, "kit_ui_and_local_cli_revision_agree",
                     new_ref.get("revision"), revision)
        tracks, devices = project.get("tracks", []), project.get("devices", [])
        kit_devices = [device for device in devices if isinstance(device, dict) and device.get("kind") == "drums"]
        valid = len(tracks) == 2 and len(kit_devices) == 1 and len(devices) == 1 and \
            sum(track.get("kind") == "master" for track in tracks if isinstance(track, dict)) == 1 and \
            sum(track.get("kind") == "instrument" for track in tracks if isinstance(track, dict)) == 1 and \
            not project.get("clips") and not project.get("automation") and not project.get("modulations") and \
            all(not pattern.get("notes") for pattern in project.get("patterns", []) if isinstance(pattern, dict))
        self.require(valid, "trusted_drop_kit_installed_through_public_ui",
                     "Master + one built-in Drop-kit instrument, no clips/notes/automation",
                     {"project_id": project.get("id"), "revision": revision,
                      "sample_rate": project.get("sample_rate"),
                      "tracks": [{"id": track.get("id"), "kind": track.get("kind")}
                                 for track in tracks if isinstance(track, dict)],
                      "devices": [{"id": device.get("id"), "kind": device.get("kind")}
                                  for device in devices if isinstance(device, dict)],
                      "clip_count": len(project.get("clips", [])),
                      "automation_count": len(project.get("automation", []))},
                     artifacts=[self.evidence["artifacts"]["fresh_master_plus_trusted_drop_kit"],
                                dialog_screenshot])
        self.main_initial_revision = revision
        self.main_initial = project
        self.main_initial_project_id = str(project.get("id", ""))
        self.record("trusted_kit_installed_without_external_paths", {
            "action": "project.kit → source.submit (builtin.drop)",
            "project_id": project.get("id"), "revision": revision,
            "kit_device_id": kit_devices[0].get("id"),
        })
        self.capture("trusted-drop-kit-installed")
        return project

    def install_qhd_text_scale(self) -> None:
        self.click("display.settings")
        self.set_text("display.scale", "125", entry=True)
        scale = self.read("display.scale", "value", "display")
        self.require(str(scale.get("value", "")) == "125", "display_scale_control",
                     "125% set through the real display UI", scale)
        self.dbg("key", objectName="display.scale", key="Escape")
        closed = self.wait_for("display settings Popup closes after Escape", lambda: (
            state if (state := self.read("display.settings", "checked")).get("checked") is False else None),
            timeout=8)
        self.require(closed.get("checked") is False, "display_settings_escape_closes_popup", False,
                     closed.get("checked"))
        bounds = self.ui_bounds("display.settings")
        self.require(self.screen.split("x")[:2] == ["2560", "1440"] or
                     (int(self.screen.split("x")[0]) >= 2560 and int(self.screen.split("x")[1]) >= 1440),
                     "qhd_virtual_display", "at least 2560x1440", self.screen)
        self.capture("qhd-125-text-scale")
        self.record("qhd_display_scale_readback", {"control_value": scale, "toolbar_bounds": bounds})

    def studio_branch_names(self) -> list[str]:
        self.open_compare()
        rail = self.ui_bounds("sidebar.collaboration")
        if not rail or rail.get("visible") is not True:
            raise WorkflowFailure("public Studio collaboration rail is unavailable")
        if self.read("sidebar.collaboration", "checked").get("checked") is not True:
            self.click("sidebar.collaboration")
        self.click("branch.refresh")
        tree = self.tree(label="studio-branch-list", max_depth=24)
        positions: dict[str, float] = {}
        pattern = re.compile(r"branch\.(?:switch|compare):(.+)$")
        for node in _tree_nodes(tree):
            match = pattern.fullmatch(str(node.get("objectName", "")))
            if not match:
                continue
            bounds = node.get("bounds", {})
            branch = match.group(1)
            y = float(bounds.get("y", 0.0))
            positions[branch] = min(positions.get(branch, y), y)
        self.branch_order = [name for name, _ in sorted(positions.items(), key=lambda item: item[1])]
        current = self.active_ref().get("branch", "")
        self.require(bool(current) and current in self.branch_order, "studio_branch_list_contains_current",
                     current, self.branch_order)
        return self.branch_order

    def run_drop(self) -> tuple[str, dict[str, dict[str, Any]]]:
        main_before = self.local_snapshot(branch="main")
        main_revision = str(main_before.get("revision_id", ""))
        self.require(main_revision == self.main_initial_revision, "main_before_drop_is_fresh_revision",
                     self.main_initial_revision, main_revision)
        command = [str(PYTHON), str(ROOT / "examples/drop.py"), "--socket", str(self.gateway_socket),
                   "--prefix", self.prefix, "--with-ab"]
        env = self.local_cli_environment()
        env["PYTHONPATH"] = str(ROOT / "python")
        result = subprocess.run(command, cwd=ROOT, env=env, text=True, encoding="utf-8",
                                capture_output=True, timeout=180, check=False)
        if result.returncode != 0:
            raise WorkflowFailure(f"bundled Drop SDK workflow exited {result.returncode}")
        inventory = self.cli_branches()
        expected = {self.base_branch, self.branch_a, self.branch_b}
        expected_with_main = expected | {"main"}
        ui_names = self.studio_branch_names()
        missing = sorted(expected_with_main - set(inventory))
        unexpected_local = sorted(set(inventory) - expected_with_main)
        missing_ui = sorted(expected_with_main - set(ui_names))
        unexpected_ui = sorted(set(ui_names) - expected_with_main)
        private_report = {name: any(name in line and "私有" in line for line in result.stdout.splitlines())
                          for name in sorted(expected)}
        self.require(not missing and not unexpected_local and not missing_ui and not unexpected_ui
                     and all(private_report.values()),
                     "bundled_drop_created_only_expected_private_branches",
                     {"branches": sorted(expected_with_main), "private_candidates": sorted(expected)},
                     {"missing_local": missing, "unexpected_local": unexpected_local,
                      "missing_studio_ui": missing_ui, "unexpected_studio_ui": unexpected_ui,
                      "private_confirmations_from_drop_workflow": private_report,
                      "main_head": self.cli_head("main", inventory)},
                     details={"drop_stdout_sha256": hashlib.sha256(
                         result.stdout.encode("utf-8")).hexdigest()})
        self.require(self.cli_head("main", inventory) == main_revision, "drop_does_not_modify_main",
                     main_revision, self.cli_head("main", inventory))
        self.drop_base_revision = self.cli_head(self.base_branch, inventory)
        base = self.cli_project(self.base_branch, self.drop_base_revision, label="drop_base_snapshot")
        a_head, b_head = self.cli_head(self.branch_a, inventory), self.cli_head(self.branch_b, inventory)
        a = self.cli_project(self.branch_a, a_head, label="drop_A_snapshot")
        b = self.cli_project(self.branch_b, b_head, label="drop_B_snapshot")
        self.drop_base_project = base
        self.source_projects = {self.branch_a: a, self.branch_b: b}
        main_after = self.cli_project("main", main_revision, label="main_unchanged_after_drop")
        self.require(_clean_semantics(self.main_initial) == _clean_semantics(main_after),
                     "main_snapshot_unchanged_by_private_drop_workflow",
                     "same immutable main snapshot content", {"initial_revision": main_revision,
                     "after_revision": main_revision, "project_id": main_after.get("id")})
        self.require(_device(base, self.filter_id) is not None and _device(base, self.saturation_id) is None,
                     "drop_shared_base_and_A_lineage", "base has chord Filter, A not in base",
                     {"base_filter_present": _device(base, self.filter_id) is not None,
                      "base_A_insert_present": _device(base, self.saturation_id) is not None})
        self.require(_device(a, self.saturation_id) is not None,
                     "drop_candidate_A_has_saturation_insert", self.saturation_id,
                     _device(a, self.saturation_id))
        automation = next((item for item in b.get("automation", []) if isinstance(item, dict)
                           and item.get("id") == self.automation_id), None)
        base_cutoff = _parameter(base, self.filter_id, "cutoff")
        expected_target = {"device_id": self.envelope_id, "key": "release_ms"}
        self.require(automation is not None and automation.get("target") == expected_target,
                     "drop_candidate_B_is_release_automation_not_cutoff", expected_target, automation)
        self.require(base_cutoff is not None and _same_number(_parameter(b, self.filter_id, "cutoff"), base_cutoff),
                     "drop_B_preserves_base_filter_cutoff", base_cutoff,
                     _parameter(b, self.filter_id, "cutoff"))
        self.evidence["branches"] = {"main": {"name": "main", "revision": main_revision},
                                      "base": {"name": self.base_branch, "revision": self.drop_base_revision},
                                      "A": {"name": self.branch_a, "revision": a_head},
                                      "B": {"name": self.branch_b, "revision": b_head}}
        self.flush()
        self.record("drop_workflow_completed_without_output_or_main_mutation", {
            "private_candidate_branches": [self.base_branch, self.branch_a, self.branch_b],
            "main_revision_unchanged": main_revision, "common_drop_base_revision": self.drop_base_revision,
            "branch_inventory": sorted(inventory), "inventory_source": "read-only local divisi-cli snapshots",
            "selector_source": "real Collaboration UI selections; immutable values read from local CLI snapshots",
        })
        return self.drop_base_revision, inventory

    def select_base_in_studio(self) -> None:
        workspace = self.ui_bounds("workspace.studio")
        if workspace and workspace.get("visible") is True and workspace.get("enabled") is True:
            self.click("workspace.studio")
        else:
            self.click("dock.compare")
        rail = self.read("sidebar.collaboration", "checked").get("checked")
        if rail is not True:
            self.click("sidebar.collaboration")
        self.click("branch.refresh")
        switch = "branch.switch:" + self.base_branch
        self.wait_for("base branch switch control appears in Studio", lambda: (
            state if (state := self.ui_bounds(switch)) and state.get("visible") is True
            and state.get("enabled") is True else None), timeout=30)
        self.click(switch)
        active = self.wait_for("Studio selected the trusted Drop base branch", lambda: (
            value if (value := self.active_ref()).get("branch") == self.base_branch
            and value.get("revision") else None), timeout=35)
        engine = self.wait_for("Live main graph adopts the selected immutable base revision", lambda: (
            state if (state := self.engine_ref()).get("branch") == self.base_branch
            and state.get("revision") == self.drop_base_revision
            and state.get("compiling") is False and state.get("has_error") is False else None), timeout=45)
        self.require(engine.get("branch") == self.base_branch
                     and engine.get("revision") == self.drop_base_revision
                     and engine.get("has_error") is False,
                     "studio_base_graph_is_actual_live_main_graph",
                     {"branch": self.base_branch, "revision": self.drop_base_revision}, engine)
        self.require(self.transport().get("playing") is False, "studio_branch_switch_keeps_transport_paused",
                     False, self.transport().get("playing"))
        self.record("studio_selected_drop_base_using_branch_switch_ui", active)
        self.capture("studio-selected-base")

    def open_compare(self) -> None:
        workspace = self.ui_bounds("workspace.studio")
        if workspace and workspace.get("visible") is True and workspace.get("enabled") is True:
            self.click("workspace.studio")
        else:
            self.click("dock.compare")
        self.wait_for("ComparePanel publicly mounted", lambda: (
            state if (state := self.ui_bounds("compare.panel")) and state.get("visible") is True else None))
        panel = self.read("compare.panel", "blind", "ready", "active", "rate")
        self.require(panel.get("blind") is False, "comparison_initially_disclosed", False, panel.get("blind"))

    def choose_compare_branch(self, source_index: int, branch: str, revision: str) -> None:
        picker = f"compare.source.{source_index}"
        current = self.active_ref()
        if source_index == 0:
            self.require(current.get("branch") == branch and current.get("revision") == revision,
                         "original_is_the_actual_current_studio_head",
                         {"branch": branch, "revision": revision}, current)
            option_order = [branch]
        else:
            if not self.branch_order:
                self.studio_branch_names()
            active_branch = current.get("branch", "")
            option_order = [active_branch, *[name for name in self.branch_order if name != active_branch]]
            self.require(branch in option_order, "candidate_branch_present_in_observed_studio_option_order",
                         branch, option_order)
        option_index: int | None = option_order.index(branch)
        item = self.ui_bounds(picker)
        if item and item.get("visible") is True and item.get("enabled") is True:
            self.click(picker)
            option_name = f"{picker}.option.{option_index}"
            self.wait_for(f"observed option {option_name} is rendered", lambda: (
                option if (option := self.ui_bounds(option_name)) and option.get("visible") is True
                and option.get("enabled") is True else None), timeout=10)
            self.click(option_name)
        elif source_index != 0:
            raise WorkflowFailure(f"candidate picker {picker} is not publicly editable")
        else:
            option_index = None
        selected = self.read(picker, "selectedIndex", "unavailable")
        self.require(selected.get("selectedIndex") == (option_index if option_index is not None else 0)
                     and selected.get("unavailable") is False,
                     "compare_picker_typed_selection_matches_studio_branch_row_order",
                     {"selectedIndex": option_index if option_index is not None else 0,
                      "unavailable": False}, selected)
        screenshot = self.capture(f"compare-picker-source-{source_index}")
        self.record("compare_picker_selected_exact_revision_by_real_ui", {
            "source_index": source_index, "branch": branch, "revision": revision,
            "observed_studio_branch_row_order": self.branch_order,
            "option_index": option_index, "typed_picker_readback": selected,
            "screenshot": str(screenshot.resolve()),
        })

    def configure_compare_sources(self, inventory: dict[str, dict[str, Any]]) -> None:
        self.open_compare()
        base_head = self.cli_head(self.base_branch, inventory)
        a_head = self.cli_head(self.branch_a, inventory)
        b_head = self.cli_head(self.branch_b, inventory)
        active = self.active_ref()
        self.require(active == {"branch": self.base_branch, "revision": base_head},
                     "comparison_original_is_actual_studio_head",
                     {"branch": self.base_branch, "revision": base_head}, active)
        self.choose_compare_branch(0, self.base_branch, base_head)
        self.choose_compare_branch(1, self.branch_a, a_head)
        member_count = self.read("compare.panel", "memberCount").get("memberCount")
        if member_count == 2:
            self.click("compare.toggleThird")
            member_count = self.wait_for("ComparePanel expands to three members", lambda: (
                value if (value := self.read("compare.panel", "memberCount")).get("memberCount") == 3
                else None), timeout=12)
            member_count = member_count.get("memberCount")
        self.require(member_count == 3, "three_member_compare_layout_not_toggled_off",
                     3, member_count)
        self.wait_for("third compare source control", lambda: (
            item if (item := self.ui_bounds("compare.source.2")) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=12)
        self.choose_compare_branch(2, self.branch_b, b_head)
        self.set_text("compare.startFrame", str(self.start_frame))
        self.set_text("compare.endFrame", str(self.end_frame))
        frame_values = self.read("compare.startFrame", "text")
        end_values = self.read("compare.endFrame", "text")
        panel = self.read("compare.panel", "rate", "problem", "blind", "memberCount")
        self.require(frame_values.get("text") == str(self.start_frame)
                     and end_values.get("text") == str(self.end_frame)
                     and panel.get("rate") == self.sample_rate
                     and panel.get("memberCount") == 3,
                     "compare_common_window_and_three_refs_set_via_public_ui",
                     {"startFrame": self.start_frame, "endFrame": self.end_frame,
                      "sampleRate": self.sample_rate, "memberCount": 3},
                     {"start_text": frame_values.get("text"), "end_text": end_values.get("text"),
                      "rate": panel.get("rate"), "memberCount": panel.get("memberCount"),
                      "problem": panel.get("problem")})
        self.require(not panel.get("problem"), "comparison_inputs_valid", "no UI validation problem",
                     panel.get("problem"))
        self.before_monitor = {"transport": self.transport(), "active": self.active_ref(),
                               "engine": self.engine_ref()}
        self.require(self.before_monitor["transport"].get("playing") is False,
                     "main_transport_paused_before_comparison", False,
                     self.before_monitor["transport"].get("playing"))
        self.require(self.before_monitor["engine"].get("branch") == self.before_monitor["active"].get("branch")
                     and self.before_monitor["engine"].get("revision") == self.before_monitor["active"].get("revision")
                     and self.before_monitor["engine"].get("compiling") is False
                     and self.before_monitor["engine"].get("has_error") is False,
                     "main_engine_matches_paused_studio_revision_before_comparison",
                     self.before_monitor["active"], self.before_monitor["engine"])
        self.record("compare_refs_and_half_open_window_selected_in_ui", {
            "refs": [{"branch": self.base_branch, "revision": base_head},
                     {"branch": self.branch_a, "revision": a_head},
                     {"branch": self.branch_b, "revision": b_head}],
            "window": [self.start_frame, self.end_frame], "sample_rate": self.sample_rate,
            "main": self.before_monitor,
        })

    def prepared_compare_state(self, *, blind: bool, timeout: float) -> dict[str, Any]:
        def ready() -> dict[str, Any] | None:
            state = self.read("compare.panel", "blind", "ready", "busy", "memberCount", "frames", "rate")
            if state.get("blind") is blind and state.get("ready") is True and state.get("busy") is False \
                    and state.get("memberCount") == 3 and state.get("rate") == self.sample_rate \
                    and _same_number(state.get("frames"), self.end_frame - self.start_frame):
                return state
            return None
        return self.wait_for("comparison result is ready with the selected window", ready, timeout=timeout)

    def wait_blind_compare_prepared(self, timeout: float = 120) -> tuple[dict[str, Any], float]:
        started = time.monotonic()
        last: dict[str, Any] = {}
        error_terms = ("失败", "错误", "异常", "超时", "拒绝", "不可用")

        def readiness_or_error() -> dict[str, Any] | None:
            state = self.read("compare.panel", "blind", "ready", "busy", "memberCount",
                              "frames", "rate", "problem", "monitorNotice", "matching")
            status = self.read("status.message", "text").get("text", "")
            observed = {"panel": state, "desktop_status": status,
                        "elapsed_seconds": round(time.monotonic() - started, 3)}
            last.clear()
            last.update(observed)
            if state.get("blind") is not True:
                return {"failure": "blind state changed during prepare", "observed": observed}
            problem = state.get("problem")
            if isinstance(problem, str) and problem:
                return {"failure": "ComparePanel reports a selection/window problem", "observed": observed}
            error_texts = [value for value in (status, state.get("monitorNotice")) if isinstance(value, str)]
            if any(term in text for text in error_texts for term in error_terms):
                return {"failure": "Studio/Review reports a visible error while preparing",
                        "observed": observed}
            if state.get("ready") is True and state.get("busy") is False:
                valid = state.get("memberCount") == 3 and state.get("rate") == self.sample_rate \
                    and _same_number(state.get("frames"), self.end_frame - self.start_frame)
                if valid:
                    return {"state": state, "desktop_status": status,
                            "elapsed_seconds": round(time.monotonic() - started, 3)}
                return {"failure": "ready result did not preserve requested three-member window",
                        "observed": observed}
            return None

        try:
            result = self.wait_for("blind comparison result ready or a visible host error",
                                   readiness_or_error, timeout=timeout)
        except TimeoutError as error:
            self.require(False, "blind_compare_host_readiness_or_error",
                         {"blind": True, "ready": True, "busy": False, "memberCount": 3,
                          "frames": self.end_frame - self.start_frame, "rate": self.sample_rate},
                         {"last_typed_state": last, "elapsed_seconds": round(time.monotonic() - started, 3),
                          "wait_error": str(error)})
            raise
        if "failure" in result:
            self.require(False, "blind_compare_host_readiness_or_error",
                         {"blind": True, "ready": True, "busy": False, "memberCount": 3,
                          "frames": self.end_frame - self.start_frame, "rate": self.sample_rate},
                         result)
        return result["state"], float(result["elapsed_seconds"])

    def visible_compare_slots(self, count: int = 3) -> list[dict[str, Any]]:
        boxes = []
        for index in range(count):
            name = f"compare.slot.{index}"
            item = self.wait_for(f"visible compare slot {index}", lambda name=name: (
                bounds if (bounds := self.ui_bounds(name)) and bounds.get("visible") is True
                and bounds.get("enabled") is True else None), timeout=15)
            boxes.append(item)
        return boxes

    def prepare_nonblind_comparison(self, inventory: dict[str, dict[str, Any]], *,
                                    timeout: float = 120) -> None:
        self.configure_compare_sources(inventory)
        started = time.monotonic()
        self.click("compare.prepare")
        state = self.prepared_compare_state(blind=False, timeout=timeout)
        elapsed = round(time.monotonic() - started, 3)
        slot_boxes = self.visible_compare_slots(3)
        screenshot = self.capture("compare-nonblind-ready")
        self.skipped("nonblind_compare_screenshot_manual_review",
                     "screenshot retained for Main visual review; slot refs are chosen by typed public picker state")
        after = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
        self.require(after["active"] == self.before_monitor["active"]
                     and after["engine"] == self.before_monitor["engine"]
                     and after["transport"].get("playing") is False
                     and _same_number(after["transport"].get("playheadQuarterNotes"),
                                      self.before_monitor["transport"].get("playheadQuarterNotes")),
                     "offline_nonblind_prepare_does_not_move_main_playback_or_revision",
                     self.before_monitor, after)
        self.record("nonblind_three_way_compare_ready", {
            "elapsed_seconds": elapsed, "result": state,
            "slot_bounds": [item.get("bounds") for item in slot_boxes],
            "main_after": after, "screenshot": str(screenshot.resolve()),
        })

    def prepare_blind_comparison(self, inventory: dict[str, dict[str, Any]]) -> None:
        self.configure_compare_sources(inventory)
        rail = self.ui_bounds("sidebar.collaboration")
        if rail and rail.get("visible") is True \
                and self.read("sidebar.collaboration", "checked").get("checked") is True:
            self.click("sidebar.collaboration")
        sidebar_state = self.read("sidebar.collaboration", "checked").get("checked")
        self.require(sidebar_state is False, "candidate_branch_sidebar_hidden_before_blind",
                     False, sidebar_state)
        started = time.monotonic()
        self.click("compare.prepareBlind")
        state, elapsed = self.wait_blind_compare_prepared(timeout=120)
        if state.get("matching") is not True:
            match_control = self.ui_bounds("compare.match")
            if match_control and match_control.get("visible") is True and match_control.get("enabled") is True:
                self.click("compare.match")
                matched = self.wait_for("blind comparison matching enabled through UI", lambda: (
                    value if (value := self.read("compare.panel", "matching")).get("matching") is True else None),
                    timeout=20)
                state["matching"] = matched.get("matching")
            else:
                self.require(False, "blind_three_member_comparison_is_loudness_matched", True,
                             {"matching": state.get("matching"), "control": match_control})
        self.require(state.get("matching") is True, "blind_three_member_comparison_is_loudness_matched",
                     True, state.get("matching"))
        self.record("blind_three_member_compare_preroll_completed", {
            "elapsed_seconds": round(time.monotonic() - started, 3),
            "readiness_poll_seconds": elapsed, "maximum_wait_seconds": 120,
            "state": state,
        })
        self.visible_compare_slots(3)
        screenshot = self.capture("compare-blind-ready")
        self.screenshot_redaction_check(screenshot, "blind_ready")

    def forbidden_metadata(self) -> list[str]:
        branches = [self.base_branch, self.branch_a, self.branch_b]
        revisions = [self.drop_base_revision]
        inventory = self.cli_branches()
        for branch in branches:
            head = inventory.get(branch, {}).get("head_revision")
            if isinstance(head, str) and head:
                revisions.append(head)
        if self.base_manual_revision:
            revisions.append(self.base_manual_revision)
        return sorted(set(branches + [item[:12] for item in revisions if len(item) >= 12]))

    def check_blind_projection(self, label: str) -> None:
        state = self.read("compare.panel", "blind", "ready", "busy", "memberCount",
                          "active", "requested", "sounding", "paused", "matching")
        self.require(state.get("blind") is True and state.get("memberCount") == 3
                     and state.get("ready") is True and state.get("busy") is False
                     and state.get("matching") is True,
                     label + "_blind_typed_ui_state",
                     {"blind": True, "ready": True, "busy": False, "memberCount": 3, "matching": True}, state)
        screenshot = self.capture(label.replace("_", "-"))
        self.screenshot_redaction_check(screenshot, label)


    def screenshot_redaction_check(self, screenshot: Path, label: str) -> None:
        state = self.read("compare.panel", "blind", "ready", "busy", "memberCount",
                          "active", "requested", "sounding", "paused", "matching")
        titles = [self.read(f"compare.title.{index}", "text").get("text") for index in range(3)]
        monitor_status = self.read("monitor.status", "text").get("text")
        monitor_text = self.read("compare.monitor", "text").get("text")
        footer_status = self.read("status.message", "text").get("text")
        metrics = {
            f"{field}.{index}": self.read(f"compare.{field}.{index}", "text").get("text")
            for field in ("lufs", "gain", "headroom") for index in range(3)
        }
        strings = [str(value) for value in [*titles, monitor_status, monitor_text, footer_status, *metrics.values()]
                   if value is not None]
        normalized = _normalized_text("\n".join(strings))
        sensitive = self.forbidden_metadata()
        metadata_matches = [item for item in sensitive if _normalized_text(item)
                            and _normalized_text(item) in normalized]
        metric_digits = {name: value for name, value in metrics.items()
                         if isinstance(value, str) and re.search(r"\d", value)}
        measurement_words = [word for word in ("LUFS", "dBTP", "实际增益", "峰值余量", "真峰值")
                             if word.casefold() in "\n".join(strings).casefold()]
        self.require(state.get("blind") is True and state.get("memberCount") == 3
                     and state.get("ready") is True and state.get("busy") is False
                     and state.get("matching") is True
                     and titles == ["A", "B", "C"] and not metadata_matches
                     and not metric_digits and not measurement_words,
                     label + "_blind_public_projection_redaction",
                     {"blind": True, "ready": True, "busy": False, "memberCount": 3,
                      "matching": True, "neutral_titles": ["A", "B", "C"],
                      "no_branch_or_revision_tokens": True, "hidden_candidate_metrics": True},
                     {"state": state, "titles": titles, "monitor_status": monitor_status,
                      "monitor_text": monitor_text, "footer_status": footer_status,
                      "metric_text": metrics, "metadata_matches": metadata_matches,
                      "metric_digits": metric_digits, "measurement_words": measurement_words},
                     artifacts=[str(screenshot.resolve())])
        self.manual_review(
            screenshot,
            "Visually confirm the blind screen shows only neutral A/B/C labels, with no candidate identity, revision, or numeric comparison metrics.",
        )

    def exercise_blind_live_monitor(self) -> None:
        before = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
        self.require(before["transport"].get("playing") is False,
                     "main_paused_before_live_audition", False, before["transport"].get("playing"))
        self.require(before["active"] == self.before_monitor["active"]
                     and before["engine"] == self.before_monitor["engine"]
                     and before["engine"].get("compiling") is False
                     and before["engine"].get("has_error") is False,
                     "main_engine_ref_is_stable_before_audition", self.before_monitor, before)
        self.require(self.read("compare.panel", "matching").get("matching") is True,
                     "blind_live_group_starts_with_matching_enabled", True,
                     self.read("compare.panel", "matching").get("matching"))
        self.click("compare.play")
        self.wait_for("actual Live comparison audition starts", lambda: (
            state if (state := self.read("compare.panel", "active", "requested", "sounding", "blind"))
            and state.get("active") is True and state.get("blind") is True else None), timeout=90)
        selected: list[dict[str, Any]] = []
        neutral_names = ["A", "B", "C"]
        for index, neutral in enumerate(neutral_names):
            self.click(f"compare.slot.{index}")
            state = self.wait_for(f"Live audible neutral slot {neutral}", lambda: (
                observed if (observed := self.read("compare.panel", "active", "requested", "sounding", "blind"))
                and observed.get("blind") is True and observed.get("active") is True
                and observed.get("requested") == index and observed.get("sounding") == index else None),
                timeout=90)
            title = self.read(f"compare.title.{index}", "text").get("text")
            monitor_text = self.read("compare.monitor", "text").get("text", "")
            monitor_status = self.read("monitor.status", "text").get("text", "")
            self.require(title == neutral and isinstance(monitor_text, str)
                         and "正在监听" in monitor_text and neutral in monitor_text
                         and monitor_status == "盲听监听",
                         f"blind_public_monitor_reports_only_neutral_slot_{neutral}",
                         {"title": neutral, "monitor_neutral": neutral, "monitor_status": "盲听监听"},
                         {"title": title, "monitor_text": monitor_text, "monitor_status": monitor_status})
            selected.append({"neutral_slot": neutral, "requested": state.get("requested"),
                             "actual_audible_neutral_slot": state.get("sounding"),
                             "public_monitor_text": monitor_text, "monitor_status": monitor_status})
            self.check_blind_projection(f"blind_during_live_slot_{index}")
            current = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
            self.require(current["active"] == before["active"] and current["engine"] == before["engine"]
                         and current["transport"].get("playing") is False and
                         _same_number(current["transport"].get("playheadQuarterNotes"),
                                      before["transport"].get("playheadQuarterNotes")),
                         f"main_state_unchanged_during_live_slot_{index}", before, current)
        live_blind_screenshot = self.capture("compare-blind-live-switched")
        self.check_blind_projection("blind_while_live")
        self.click("compare.pause")
        paused = self.wait_for("blind comparison monitor paused", lambda: (
            state if (state := self.read("compare.panel", "active", "paused", "sounding", "blind"))
            and state.get("active") is True and state.get("paused") is True
            and state.get("sounding") == -1 and state.get("blind") is True else None), timeout=45)
        self.check_blind_projection("blind_while_paused")
        self.click("compare.resume")
        resumed = self.wait_for("blind comparison monitor resumes", lambda: (
            state if (state := self.read("compare.panel", "active", "paused", "sounding", "blind"))
            and state.get("active") is True and state.get("paused") is False
            and state.get("blind") is True else None), timeout=45)
        self.click("compare.stop")
        stopped = self.wait_for("comparison audition stop fades to inactive", lambda: (
            state if (state := self.read("compare.panel", "active", "blind"))
            and state.get("active") is False and state.get("blind") is True else None), timeout=60)
        self.require(stopped.get("blind") is True, "stop_does_not_reveal_blind_comparison", True,
                     stopped.get("blind"))
        screenshot = self.capture("compare-blind-after-stop")
        self.check_blind_projection("blind_after_stop")
        after = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
        self.require(after["active"] == before["active"] and after["engine"] == before["engine"]
                     and after["transport"].get("playing") is False
                     and _same_number(after["transport"].get("playheadQuarterNotes"),
                                      before["transport"].get("playheadQuarterNotes")),
                     "main_state_unchanged_after_live_audition", before, after)
        self.record("live_monitor_slots_switched_by_public_real_ui_clicks_while_main_paused",
                    {"neutral_slot_clicks": selected, "paused_status": paused, "resumed_status": resumed,
                     "stopped_status": stopped, "main_before": before, "main_after": after,
                     "blind_live_screenshot": str(live_blind_screenshot.resolve()),
                     "blind_after_stop_screenshot": str(screenshot.resolve())})

    def reveal_and_inspect_live(self) -> None:
        self.click("compare.reveal")
        revealed = self.wait_for("explicit reveal action", lambda: (
            state if (state := self.read("compare.panel", "blind", "ready", "busy", "memberCount"))
            and state.get("blind") is False and state.get("ready") is True
            and state.get("busy") is False and state.get("memberCount") == 3 else None), timeout=20)
        self.visible_compare_slots(3)
        expected_refs = [
            {"branch": self.base_branch, "revision": self.drop_base_revision},
            {"branch": self.branch_a, "revision": str(self.evidence["branches"]["A"]["revision"])},
            {"branch": self.branch_b, "revision": str(self.evidence["branches"]["B"]["revision"])},
        ]
        neutral_names = ["A", "B", "C"]
        titles = [self.read(f"compare.title.{index}", "text").get("text") for index in range(3)]
        self.require(all(isinstance(title, str) and title.startswith(neutral + " → ")
                         for title, neutral in zip(titles, neutral_names)),
                     "revealed_cards_show_neutral_to_actual_member_titles",
                     [f"{neutral} → <member>" for neutral in neutral_names], titles)
        screenshot = self.capture("compare-revealed-identities-and-controller")
        match_state = self.read("compare.panel", "matching").get("matching")
        self.require(match_state is True, "revealed_live_group_remains_loudness_matched", True, match_state)
        seen: list[dict[str, str]] = []
        slot_results: list[dict[str, Any]] = []
        for index, neutral in enumerate(neutral_names):
            self.click(f"compare.slot.{index}")
            if index == 0:
                self.click("compare.play")
            active = self.wait_for(f"revealed real Live audition selects slot {index}", lambda index=index: (
                state if (state := self.read("compare.panel", "active", "blind", "requested", "sounding",
                                             "matching"))
                and state.get("active") is True and state.get("blind") is False
                and state.get("requested") == index and state.get("sounding") == index
                and state.get("matching") is True else None), timeout=90)
            def audible_reference() -> dict[str, Any] | None:
                value = self.read("monitor.status", "text").get("text")
                if not isinstance(value, str):
                    return None
                normalized = _normalized_text(value)
                matches = [ref for ref in expected_refs
                           if _normalized_text(ref["branch"]) in normalized
                           and _normalized_text(ref["revision"][:10]) in normalized]
                return {"text": value, "matches": matches} if len(matches) == 1 else None

            monitor_status = self.wait_for(f"revealed Live status maps neutral slot {neutral} to exact committed ref",
                                           audible_reference, timeout=35)
            ref = monitor_status["matches"][0]
            self.require(ref in expected_refs, f"revealed_slot_{neutral}_is_one_of_exact_private_refs",
                         expected_refs, ref)
            monitor_text = self.read("compare.monitor", "text").get("text")
            self.require(isinstance(monitor_text, str) and "正在监听" in monitor_text
                         and re.search(r"实际增益\s*[+-]?\d+(?:\.\d+)?\s*dB", monitor_text)
                         and re.search(r"采样峰值余量\s*[+-]?\d+(?:\.\d+)?\s*dB", monitor_text),
                         f"revealed_slot_{neutral}_Live_monitor_has_numeric_gain_and_headroom",
                         "Live monitor includes numeric applied gain and sample peak margin", monitor_text)
            metric_text = {
                field: self.read(f"compare.{field}.{index}", "text").get("text")
                for field in ("lufs", "gain", "headroom")
            }
            numeric_metrics = {
                field: float(match.group(0)) if isinstance(text, str)
                and (match := re.search(r"[-+]?\d+(?:\.\d+)?", text)) else None
                for field, text in metric_text.items()
            }
            self.require(all(value is not None for value in numeric_metrics.values()),
                         f"revealed_slot_{neutral}_card_exposes_numeric_pcm_metrics",
                         "numeric LUFS, matching gain, and peak headroom", numeric_metrics)
            seen.append(ref)
            slot_screenshot = self.capture(f"compare-revealed-slot-{index}-live")
            slot_result = {"neutral_slot": neutral, "title": titles[index], "live_state": active,
                           "monitor_status": monitor_status["text"], "identity": ref,
                           "monitor_text": monitor_text, "card_metric_text": metric_text,
                           "numeric_card_metrics": numeric_metrics,
                           "screenshot": str(slot_screenshot.resolve())}
            slot_results.append(slot_result)
            self.record("revealed_live_slot_identity_and_gain_read_from_public_ui", slot_result)
            current = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
            self.require(current["active"] == self.before_monitor["active"]
                         and current["engine"] == self.before_monitor["engine"]
                         and current["transport"].get("playing") is False
                         and _same_number(current["transport"].get("playheadQuarterNotes"),
                                          self.before_monitor["transport"].get("playheadQuarterNotes")),
                         f"revealed_slot_{neutral}_does_not_change_main_revision_or_transport",
                         self.before_monitor, current)
        observed_identity_set = {(item["branch"], item["revision"]) for item in seen}
        expected_identity_set = {(item["branch"], item["revision"]) for item in expected_refs}
        self.require(observed_identity_set == expected_identity_set and len(seen) == 3,
                     "revealed_live_slots_map_bijectively_to_original_A_B",
                     sorted(expected_identity_set), sorted(observed_identity_set))
        self.record("revealed_controller_identity_and_three_live_switches", {
            "reveal_state": revealed, "matching": match_state, "slot_titles": titles,
            "actual_slot_mappings": slot_results, "initial_reveal_screenshot": str(screenshot.resolve()),
        })
        self.click("compare.stop")
        self.wait_for("revealed comparison monitor stopped", lambda: (
            state if (state := self.read("compare.panel", "active", "blind")).get("active") is False
            and state.get("blind") is False else None), timeout=60)
        current = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
        self.require(current["active"] == self.before_monitor["active"]
                     and current["engine"] == self.before_monitor["engine"]
                     and current["transport"].get("playing") is False
                     and _same_number(current["transport"].get("playheadQuarterNotes"),
                                      self.before_monitor["transport"].get("playheadQuarterNotes")),
                     "revealed_live_preview_does_not_change_main_playback_or_revision",
                     self.before_monitor, current)

    def optional_analysis_waveform_phase(self) -> None:
        workspace = self.ui_bounds("workspace.analyze")
        dock = self.ui_bounds("dock.analysis")
        target = "workspace.analyze" if workspace and workspace.get("visible") is True \
            and workspace.get("enabled") is True else "dock.analysis"
        if not ((workspace and workspace.get("visible") is True and workspace.get("enabled") is True)
                or (dock and dock.get("visible") is True and dock.get("enabled") is True)):
            self.skipped("secondary_analysis_waveform_phase",
                         "public workspace.analyze / dock.analysis seam is not mounted")
            return
        try:
            self.click(target)
            panel = self.wait_for("AnalysisPanel publicly mounted", lambda: (
                item if (item := self.ui_bounds("analysis.panel")) and item.get("visible") is True else None),
                timeout=15)
            start_bounds = self.ui_bounds("analysis.start")
            if not (start_bounds and start_bounds.get("visible") is True):
                self.click("analysis.settings")
            units = self.read("analysis.units", "label").get("label")
            if units != "帧":
                self.click("analysis.units")
            self.require(self.read("analysis.units", "label").get("label") == "帧",
                         "analysis_range_uses_absolute_project_frames", "帧",
                         self.read("analysis.units", "label").get("label"))
            self.set_text("analysis.start", str(self.start_frame), entry=True)
            self.set_text("analysis.end", str(self.end_frame), entry=True)
            start_value = self.read("analysis.start", "value").get("value")
            end_value = self.read("analysis.end", "value").get("value")
            self.require(str(start_value) == str(self.start_frame)
                         and str(end_value) == str(self.end_frame),
                         "analysis_manual_range_matches_compare_window",
                         [self.start_frame, self.end_frame], [start_value, end_value])
            self.click("analysis.run")
            state = self.wait_for("offline AnalysisPanel job completes", lambda: (
                value if (value := self.read("analysis.panel", "complete", "busy", "changed",
                                             "stale", "caption", "viewKey"))
                and value.get("complete") is True and value.get("busy") is False else None), timeout=180)
            self.require(state.get("stale") is False and state.get("changed") is False,
                         "analysis_is_current_and_uses_selected_window",
                         {"stale": False, "changed": False}, state)
            observations: dict[str, Any] = {}
            for view, fallback_index in (("waveform", 0), ("phase", 2)):
                button = f"analysis.view.{view}"
                bounds = self.ui_bounds(button)
                if bounds and bounds.get("visible") is True and bounds.get("enabled") is True:
                    self.click(button)
                else:
                    picker = "analysis.viewPicker"
                    self.click(picker)
                    self.click(f"{picker}.option.{fallback_index}")
                self.wait_for(f"analysis {view} selected", lambda view=view: (
                    value if (value := self.read("analysis.panel", "viewKey")).get("viewKey") == view else None))
                viewer = self.wait_for(f"real {view} artifact rendered", lambda: (
                    value if (value := self.read("analysis.viewer", "loaded", "graph", "timed",
                                                 "rulerLeft", "rulerWidth"))
                    and value.get("loaded") is True else None), timeout=60)
                if view == "waveform":
                    self.require(viewer.get("graph") is True and viewer.get("timed") is True
                                 and _number(viewer.get("rulerWidth")) is not None
                                 and _number(viewer.get("rulerWidth")) > 0,
                                 "waveform_has_real_timed_frame_axis",
                                 {"graph": True, "timed": True, "rulerWidth": ">0"}, viewer)
                    box = self.ui_bounds("analysis.viewer")
                    if not box:
                        raise WorkflowFailure("analysis.viewer has no measurable QQuickItem bounds")
                    self.dbg("mouseMove", objectName="analysis.viewer",
                             x=float(box.get("width", 0)) * 0.5, y=float(box.get("height", 0)) * 0.45)
                    cursor = self.read("analysis.viewer", "frame", "cursorText")
                    frame = _number(cursor.get("frame"))
                    self.require(frame is not None and self.start_frame <= frame < self.end_frame,
                                 "waveform_cursor_maps_inside_same_selected_frame_window",
                                 [self.start_frame, self.end_frame], cursor)
                    viewer["cursor"] = cursor
                screenshot = self.capture("analysis-" + view)
                observations[view] = {"viewer": viewer, "screenshot": str(screenshot.resolve())}
            self.record("secondary_analysis_waveform_phase", {
                "panel_bounds": panel.get("bounds"), "window": [self.start_frame, self.end_frame],
                "units": "frames", "status": state.get("caption"), "views": observations,
            })
        except (WorkflowFailure, TimeoutError, RuntimeError, ValueError) as error:
            self.skipped("secondary_analysis_waveform_phase", str(error))

    def make_manual_filter_change(self) -> None:
        self.open_compare()
        # User action in Compose/Arrange: select the generated chord bus, then
        # type the frequency into the visible Entry (never call Studio methods).
        self.click("workspace.arrange")
        track_name = "track:" + self.bus_id
        bounds = self.wait_for("Drop chord bus row visible in arrangement", lambda: (
            item if (item := self.ui_bounds(track_name)) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=30)
        self.click(track_name, x=max(2.0, float(bounds.get("width", 0.0)) * 0.08),
                   y=float(bounds.get("height", 0.0)) * 0.5)
        dial_value = "dialValue:" + self.filter_id + "/cutoff"
        self.wait_for("selected chord bus Filter cutoff Entry visible", lambda: (
            item if (item := self.ui_bounds(dial_value)) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=40)
        self.set_text(dial_value, "9600", entry=True)
        actual_value = self.wait_for("Filter cutoff Entry reads 9600 Hz", lambda: (
            value if (value := self.read(dial_value, "value", "display"))
            and _same_number(value.get("value"), 9600) else None), timeout=25)
        manual_ref = self.wait_for("UI-applied cutoff committed to selected base branch", lambda: (
            ref if (ref := self.active_ref()).get("branch") == self.base_branch
            and ref.get("revision") and ref.get("revision") != self.drop_base_revision else None), timeout=40)
        inventory = self.cli_branches()
        self.base_manual_revision = self.cli_head(self.base_branch, inventory)
        self.require(manual_ref.get("revision") == self.base_manual_revision,
                     "manual_ui_commit_head_matches_real_cli", self.base_manual_revision, manual_ref)
        manual_engine = self.wait_for("Live main graph adopts the UI cutoff commit", lambda: (
            state if (state := self.engine_ref()).get("branch") == self.base_branch
            and state.get("revision") == self.base_manual_revision
            and state.get("compiling") is False and state.get("has_error") is False else None), timeout=45)
        self.require(manual_engine.get("revision") == self.base_manual_revision
                     and manual_engine.get("has_error") is False,
                     "manual_9600_revision_is_actual_live_main_graph",
                     self.base_manual_revision, manual_engine)
        project = self.cli_project(self.base_branch, self.base_manual_revision, label="base_after_manual_9600_hz")
        observed_cutoff = _parameter(project, self.filter_id, "cutoff")
        self.require(_same_number(observed_cutoff, 9600), "manual_filter_9600_hz_committed_by_ui",
                     9600, {"Entry": actual_value, "CLI_snapshot_parameter": observed_cutoff,
                            "branch": self.base_branch, "revision": self.base_manual_revision})
        self.current_manual_project = project
        self.current_manual_revision = self.base_manual_revision
        self.capture("manual-cutoff-9600")

    def _apply_label_counts(self) -> tuple[int, int] | None:
        label = self.read("collaboration.apply", "label").get("label")
        if not isinstance(label, str):
            return None
        match = re.search(r"(\d+)\s*/\s*(\d+)", label)
        return (int(match.group(1)), int(match.group(2))) if match else None

    def _scroll_change_list_down(self, branch: str) -> bool:
        tree = self.tree(label=f"collaboration-{branch}-selection-scroll", max_depth=32)
        panel = self.ui_bounds("sidebar.collaboration")
        if not panel:
            return False
        panel_y = float(panel.get("bounds", {}).get("y", 0.0))
        panel_height = float(panel.get("bounds", {}).get("height", 0.0))
        candidates = []
        for node in _tree_nodes(tree):
            if "ScrollBar" not in str(node.get("type", "")) or node.get("visible") is not True:
                continue
            bounds = node.get("bounds", {})
            width, height = float(bounds.get("width", 0.0)), float(bounds.get("height", 0.0))
            y = float(bounds.get("y", 0.0))
            if width <= 24 and height >= 80 and y >= panel_y + panel_height * 0.45:
                candidates.append(bounds)
        if not candidates:
            return False
        bar = max(candidates, key=lambda item: float(item.get("y", 0.0)))
        self.click_at(float(bar["x"]) + float(bar["width"]) / 2,
                      float(bar["y"]) + float(bar["height"]) * 0.82,
                      f"measured-collaboration-{branch}-change-list-scrollbar")
        return True

    def select_collaboration_changes(self, branch: str) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
        initial = self.wait_for(f"{branch} collaboration diff is loaded", lambda: (
            counts if (counts := self._apply_label_counts()) and counts[1] > 0 else None), timeout=60)
        total = initial[1]
        take: list[dict[str, Any]] = []
        kept: list[dict[str, Any]] = []
        seen: set[str] = set()
        source = self.source_projects[branch]
        scrolls = 0
        while len(seen) < total and scrolls <= total:
            tree = self.tree(label=f"collaboration-{branch}-selector-rows-{scrolls}", max_depth=32)
            row_names: dict[str, tuple[str, dict[str, Any]]] = {}
            keep_names: dict[str, str] = {}
            for node in _tree_nodes(tree):
                name = node.get("objectName", "")
                if not isinstance(name, str):
                    continue
                prefix = "change:" if name.startswith("change:") else "keep:" if name.startswith("keep:") else ""
                if not prefix or node.get("visible") is not True:
                    continue
                try:
                    selector = json.loads(name[len(prefix):])
                except json.JSONDecodeError as error:
                    raise WorkflowFailure(f"visible Collaboration selector is malformed: {name}") from error
                if not isinstance(selector, dict):
                    raise WorkflowFailure(f"visible Collaboration selector is not an object: {name}")
                key = selector_key(selector)
                if prefix == "change:":
                    row_names[key] = (name, selector)
                else:
                    keep_names[key] = name
            newly_seen = 0
            for key, (ui_name, selector) in row_names.items():
                if key in seen:
                    continue
                base_present, base_value = _selector_value(self.drop_base_project, selector)
                source_present, source_value = _selector_value(source, selector)
                changed = base_present != source_present or (base_present and base_value != source_value)
                self.require(changed, branch + "_ui_selector_matches_immutable_source_change",
                             "selected UI row changes between common base and source snapshot", {
                                 "selector": selector, "base_present": base_present, "base_value": base_value,
                                 "source_present": source_present, "source_value": source_value,
                             })
                keep_name = keep_names.get(key)
                keep_bounds = self.ui_bounds(keep_name) if keep_name else None
                if keep_bounds and keep_bounds.get("visible") is True:
                    if self.read(keep_name, "checked").get("checked") is not True:
                        self.click(keep_name)
                    checked = self.read(keep_name, "checked").get("checked")
                    self.require(checked is True, "conflicting_candidate_change_kept_current_in_public_ui",
                                 True, checked)
                    kept.append(selector)
                else:
                    if self.read(ui_name, "checked").get("checked") is not True:
                        self.click(ui_name)
                    checked = self.read(ui_name, "checked").get("checked")
                    self.require(checked is True, "candidate_change_selected_in_public_ui", True, checked)
                    take.append(selector)
                seen.add(key)
                newly_seen += 1
            if len(seen) >= total:
                break
            if not self._scroll_change_list_down(branch):
                self.require(False, branch + "_all_change_rows_visible_for_explicit_selection",
                             f"{total} unique source changes visible and selected/kept",
                             {"visible_unique": len(seen), "expected_total": total,
                              "newly_visible_this_pass": newly_seen})
            scrolls += 1
        self.require(len(seen) == total and len(take) + len(kept) == total,
                     branch + "_all_candidate_changes_accounted_for",
                     {"take_or_keep_count": total}, {
                         "total_change_rows": total, "seen_rows": len(seen),
                         "take_count": len(take), "keep_count": len(kept), "scrolls": scrolls,
                     })
        counts = self._apply_label_counts()
        self.require(counts == (len(take), total), branch + "_collaboration_apply_counter_matches_ui_selection",
                     {"selected": len(take), "total": total}, counts)
        return take, kept

    def stage_combined_collaboration_preview(self) -> None:
        self.require(self.active_ref() == {"branch": self.base_branch, "revision": self.base_manual_revision},
                     "merge_target_is_manual_9600_ui_head",
                     {"branch": self.base_branch, "revision": self.base_manual_revision}, self.active_ref())
        self.require(_same_number(_parameter(self.current_manual_project, self.filter_id, "cutoff"), 9600),
                     "manual_target_snapshot_preserves_9600_before_merge", 9600,
                     _parameter(self.current_manual_project, self.filter_id, "cutoff"))
        if self.read("sidebar.collaboration", "checked").get("checked") is not True:
            self.click("sidebar.collaboration")
        self.click("branch.refresh")
        for branch in (self.branch_a, self.branch_b):
            compare_button = "branch.compare:" + branch
            self.wait_for(f"candidate {branch} is available in the Studio branch list", lambda: (
                item if (item := self.ui_bounds(compare_button)) and item.get("visible") is True
                and item.get("enabled") is True else None), timeout=35)
            self.click(compare_button)
            selectors, kept = self.select_collaboration_changes(branch)
            self.require(bool(selectors), branch + "_contributes_explicit_candidate_changes",
                         "at least one UI-selected candidate change", selectors)
            self.require(not any(selector.get("id") == self.filter_id and selector.get("key") == "cutoff"
                                 for selector in selectors) if branch == self.branch_b else True,
                         "B_selection_never_takes_filter_cutoff", "no cutoff selector",
                         selectors if branch == self.branch_b else "not applicable")
            self.selected_source_selectors[branch] = selectors
            self.selected_source_values[branch] = [
                {"selector": selector,
                 "base": _selector_value(self.drop_base_project, selector),
                 "candidate": _selector_value(self.source_projects[branch], selector)}
                for selector in selectors
            ]
            self.wait_for("explicit candidate selection can be stashed", lambda: (
                item if (item := self.ui_bounds("collaboration.stash")) and item.get("visible") is True
                and item.get("enabled") is True else None), timeout=20)
            screenshot = self.capture("collaboration-selected-" + ("A" if branch == self.branch_a else "B"))
            self.click("collaboration.stash")
            other = self.branch_b if branch == self.branch_a else self.branch_a
            self.wait_for(f"stash of {branch} returns to branch list", lambda: (
                item if (item := self.ui_bounds("branch.compare:" + other)) and item.get("visible") is True
                else None), timeout=35)
            self.record("collaboration_stashed_exact_ui_selected_source_changes", {
                "branch": branch, "take_selector_count": len(selectors), "take_selectors": selectors,
                "take_values_from_immutable_snapshots": self.selected_source_values[branch],
                "keep_current_selectors": kept, "screenshot": str(screenshot.resolve()),
            })
        selectors_a = {selector_key(item) for item in self.selected_source_selectors[self.branch_a]}
        selectors_b = {selector_key(item) for item in self.selected_source_selectors[self.branch_b]}
        self.require(not selectors_a.intersection(selectors_b), "A_and_B_explicit_ui_selections_are_disjoint",
                     "no overlapping selector", sorted(selectors_a.intersection(selectors_b)))
        self.require(any(item.get("id") == self.saturation_id and item.get("field") == "$entity"
                         for item in self.selected_source_selectors[self.branch_a]),
                     "A_UI_selection_includes_its_saturation_insert", self.saturation_id,
                     self.selected_source_selectors[self.branch_a])
        self.require(any(item.get("id") == self.automation_id and item.get("field") == "$entity"
                         for item in self.selected_source_selectors[self.branch_b]),
                     "B_UI_selection_includes_release_automation", self.automation_id,
                     self.selected_source_selectors[self.branch_b])
        self.click("collaboration.preview")
        preview_button = self.wait_for("staged proposal exposes public Compare preview action", lambda: (
            item if (item := self.ui_bounds("compare.mergePreview")) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=90)
        before_head = self.cli_head(self.base_branch)
        self.require(before_head == self.base_manual_revision, "staged_proposal_does_not_write_target_head",
                     self.base_manual_revision, before_head)
        self.record("combined_merge_stage_created_and_target_head_remains_unchanged", {
            "target_branch": self.base_branch, "target_head": before_head,
            "A_selected_selector_count": len(self.selected_source_selectors[self.branch_a]),
            "B_selected_selector_count": len(self.selected_source_selectors[self.branch_b]),
            "preview_button_bounds": preview_button.get("bounds"),
            "staged_preview_verification": "visible uncommitted action, two-member Compare and Live monitor; target head unchanged",
        })

    def inspect_combined_preview(self) -> None:
        self.open_compare()
        action = self.wait_for("public staged Compare action remains available", lambda: (
            item if (item := self.ui_bounds("compare.mergePreview")) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=25)
        action_label = self.read("compare.mergePreview", "label").get("label")
        self.require(isinstance(action_label, str) and "暂存" in action_label and "未提交" in action_label,
                     "staged_preview_action_is_visibly_uncommitted", "visible staged/uncommitted wording",
                     action_label)
        self.click("compare.mergePreview")
        state = self.wait_for("Original-versus-staged Compare UI result is ready", lambda: (
            value if (value := self.read("compare.panel", "ready", "busy", "memberCount", "blind",
                                         "frames", "rate", "active"))
            and value.get("ready") is True and value.get("busy") is False
            and value.get("memberCount") == 2 and value.get("blind") is False
            and value.get("rate") == self.sample_rate and value.get("active") is False
            and _same_number(value.get("frames"), self.end_frame - self.start_frame) else None),
            timeout=120)
        slot_boxes = self.visible_compare_slots(2)
        group_screenshot = self.capture("combined-preview-vs-original")
        title_items = [self.ui_bounds(f"compare.title.{index}") for index in range(2)]
        titles: list[str] | None = None
        if all(item and item.get("visible") is True for item in title_items):
            try:
                titles = [str(self.read(f"compare.title.{index}", "text").get("text", "")) for index in range(2)]
            except (RuntimeError, OSError, ValueError):
                titles = None
        if titles is not None:
            self.require(titles[0] == "原版" and titles[1] in {"A", "B"},
                         "staged_compare_group_has_current_original_and_neutral_candidate_labels",
                         {"Original": "原版", "candidate": "A or B"}, titles)
        else:
            self.note_gap("staged_compare_group_visible_label_verification", {
                "required": "verify Original and staged candidate labels on the actual two-member screenshot",
            }, {
                "unavailable": "comparison title text items are not mounted; screenshot retained for manual visual review",
                "screenshot": str(group_screenshot.resolve()),
                "group_state": state,
            }, artifacts=[str(group_screenshot.resolve())])
        original = self.active_ref()
        original_engine = self.engine_ref()
        original_transport = self.transport()
        self.require(original == {"branch": self.base_branch, "revision": self.base_manual_revision}
                     and original_engine.get("revision") == self.base_manual_revision
                     and original_transport.get("playing") is False,
                     "staged_comparison_starts_from_paused_manual_head",
                     {"branch": self.base_branch, "revision": self.base_manual_revision, "playing": False},
                     {"active_ref": original, "engine": original_engine, "transport": original_transport})
        self.click("compare.slot.1")
        selected = self.read("compare.slot.1", "checked").get("checked")
        self.require(selected is True, "staged_preview_slot_selected_by_real_ui_click", True, selected)
        self.click("compare.play")

        def audible(index: int) -> dict[str, Any] | None:
            value = self.read("compare.panel", "active", "requested", "sounding", "blind", "paused")
            if value.get("active") is True and value.get("blind") is False \
                    and value.get("requested") == index and value.get("sounding") == index \
                    and value.get("paused") is False:
                return value
            return None

        def wait_audible(index: int, label: str) -> dict[str, Any]:
            try:
                return self.wait_for(label, lambda: audible(index), timeout=40)
            except TimeoutError as error:
                try:
                    panel = self.read("compare.panel", "active", "requested", "sounding", "blind",
                                      "paused", "outputReady", "busy", "ready")
                    monitor = self.read("compare.monitor", "text").get("text")
                    status = self.read("status.message", "text").get("text")
                except (RuntimeError, OSError, ValueError) as read_error:
                    panel, monitor, status = {"read_error": str(read_error)}, None, None
                try:
                    screenshot = self.capture("compare-live-audition-start-failure")
                    artifact = str(screenshot.resolve())
                except (RuntimeError, OSError, ValueError) as capture_error:
                    artifact = None
                    monitor = {"text": monitor, "capture_error": str(capture_error)}
                observed = {"panel": panel, "monitor_text": monitor, "status_text": status,
                            "main": {"active_ref": self.active_ref(), "engine": self.engine_ref(),
                                     "transport": self.transport()}}
                self.note_gap("staged_live_audition_start", {"slot": index, "requested": index, "sounding": index},
                              {"observed": observed, "wait": str(error)},
                              artifacts=[artifact] if artifact else None)
                raise WorkflowFailure(f"{label}; observed={json.dumps(observed, ensure_ascii=False)}") from error

        first_audible = wait_audible(1, "real Live audition did not start on staged slot 1")
        self.click("compare.slot.0")
        original_audible = wait_audible(0, "real Live monitor did not switch to current Original slot 0")
        self.click("compare.slot.1")
        staged_audible = wait_audible(1, "real Live monitor did not switch back to staged slot 1")
        monitor_text = self.read("compare.monitor", "text").get("text")
        self.require(isinstance(monitor_text, str) and "正在监听" in monitor_text
                     and re.search(r"实际增益\s*[+-]?\d+(?:\.\d+)?\s*dB", monitor_text)
                     and re.search(r"采样峰值余量\s*[+-]?\d+(?:\.\d+)?\s*dB", monitor_text),
                     "staged_live_monitor_reports_actual_pcm_gain_and_peak_headroom",
                     "Live title, numeric applied gain and numeric sample peak margin", monitor_text)
        gain_match = re.search(r"实际增益\s*([+-]?\d+(?:\.\d+)?)\s*dB", monitor_text)
        headroom_match = re.search(r"采样峰值余量\s*([+-]?\d+(?:\.\d+)?)\s*dB", monitor_text)
        gain_db = float(gain_match.group(1)) if gain_match else None
        headroom_db = float(headroom_match.group(1)) if headroom_match else None
        self.require(headroom_db is not None and abs(headroom_db) > 1e-6,
                     "staged_live_monitor_has_nonzero_sample_pcm_peak_statistics",
                     "finite nonzero sample peak margin dB", headroom_db)
        live_screenshot = self.capture("combined-preview-staged-live")
        current = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
        self.require(current["active"] == original
                     and current["engine"].get("revision") == self.base_manual_revision
                     and current["transport"].get("playing") is False,
                     "staged_live_audition_does_not_change_main_revision_or_transport",
                     {"active_ref": original, "playing": False}, current)
        self.click("compare.stop")
        stopped = self.wait_for("staged Live audition is fully stopped", lambda: (
            value if (value := self.read("compare.panel", "active", "blind")).get("active") is False
            and value.get("blind") is False else None), timeout=40)
        final = {"active": self.active_ref(), "transport": self.transport(), "engine": self.engine_ref()}
        self.require(final["active"] == original and final["engine"].get("revision") == self.base_manual_revision
                     and final["transport"].get("playing") is False,
                     "stopping_staged_monitor_preserves_paused_main_state",
                     {"active_ref": original, "playing": False}, final)
        current_head = self.cli_head(self.base_branch)
        self.require(current_head == self.base_manual_revision,
                     "public_staged_monitor_preview_does_not_commit_target_branch",
                     self.base_manual_revision, current_head)
        self.record("staged_preview_compared_and_live_auditioned_against_original_without_write", {
            "group_state": state, "slot_titles": titles, "visible_slots": [item.get("bounds") for item in slot_boxes],
            "requested_and_audible": {"staged_first_play": first_audible,
                                      "original_switch": original_audible, "staged_switch_back": staged_audible},
            "live_monitor_text": monitor_text, "applied_gain_db": gain_db,
            "sample_peak_margin_db": headroom_db, "stopped_state": stopped,
            "main_state_after_stop": final, "cli_target_head": current_head,
            "screenshot": str(live_screenshot.resolve()),
        })

    @staticmethod
    def _tempo_points(project: dict[str, Any]) -> list[tuple[float, float]]:
        tempo_map = project.get("tempo_map")
        if not isinstance(tempo_map, list):
            return []
        points: list[tuple[float, float]] = []
        for marker in tempo_map:
            if not isinstance(marker, dict):
                continue
            at = marker.get("at", {})
            if not isinstance(at, dict):
                continue
            numerator = _number(at.get("numerator"))
            denominator = _number(at.get("denominator"))
            bpm = _number(marker.get("bpm"))
            if numerator is None or denominator is None or denominator == 0 or bpm is None or bpm <= 0:
                return []
            points.append((numerator / denominator, bpm))
        points.sort()
        if points and points[0][0] > 0:
            points.insert(0, (0.0, points[0][1]))
        return points

    def _main_frame_at_qn(self, quarter_notes: float, tempo_points: list[tuple[float, float]]) -> int | None:
        if quarter_notes < 0 or not tempo_points:
            return None
        cursor = 0.0
        bpm = tempo_points[0][1]
        frames = 0.0
        for point, next_bpm in tempo_points[1:]:
            if quarter_notes <= point:
                frames += max(0.0, quarter_notes - cursor) * 60.0 * self.sample_rate / bpm
                return round(frames)
            frames += max(0.0, point - cursor) * 60.0 * self.sample_rate / bpm
            cursor, bpm = point, next_bpm
        frames += max(0.0, quarter_notes - cursor) * 60.0 * self.sample_rate / bpm
        return round(frames)

    def _main_output_sample(self) -> dict[str, Any]:
        response = self.dbg("stats")
        controller = response.get("controller", {})
        engine = response.get("engine", {})
        controller = controller if isinstance(controller, dict) else {}
        engine = engine if isinstance(engine, dict) else {}
        project = controller.get("project", {})
        transport = controller.get("transport", {})
        meters = controller.get("meters", {})
        project = project if isinstance(project, dict) else {}
        transport = transport if isinstance(transport, dict) else {}
        meters = meters if isinstance(meters, dict) else {}
        return {
            "project": {
                "branch": project.get("branchName"),
                "revision": project.get("revisionId"),
                "loading": project.get("loading"),
            },
            "engine": {
                "branch": engine.get("active_branch"),
                "revision": engine.get("active_revision"),
                "compiling": engine.get("graph_compiling"),
                "has_error": bool(engine.get("graph_error")),
            },
            "transport": {
                "playing": transport.get("playing"),
                "playheadQuarterNotes": _number(transport.get("playheadQuarterNotes")),
            },
            "master_pcm_peak": {
                "left": _number(meters.get("masterPeakLeft")),
                "right": _number(meters.get("masterPeakRight")),
            },
        }

    def _main_output_ui(self) -> dict[str, Any]:
        return {
            "monitor_status": self.read("monitor.status", "text", "revision", "member"),
            "candidate_monitor_active": self.read("compare.panel", "active").get("active"),
        }

    @staticmethod
    def _main_identity_matches(status: dict[str, Any], branch: str, revision: str) -> bool:
        member = f"{branch}  {revision[:10]}"
        return isinstance(status.get("text"), str) and status["text"].startswith("主输出") \
            and status.get("revision") == revision and status.get("member") == member

    def verify_committed_main_output(self, committed_head: str, committed_project: dict[str, Any],
                                     precommit_transport: dict[str, Any]) -> None:
        tempo_points = self._tempo_points(committed_project)
        self.require(bool(tempo_points), "committed_project_has_tempo_map_for_frame_readback",
                     "valid tempo-map markers", committed_project.get("tempo_map"))
        self.require(int(committed_project.get("sample_rate", 0)) == self.sample_rate,
                     "committed_project_sample_rate_for_frame_readback", self.sample_rate,
                     committed_project.get("sample_rate"))
        baseline_qn = _number(precommit_transport.get("playheadQuarterNotes"))
        self.require(baseline_qn is not None and precommit_transport.get("playing") is False,
                     "precommit_main_timeline_is_paused", "paused main timeline with numeric QN",
                     precommit_transport)
        baseline_frame = self._main_frame_at_qn(float(baseline_qn), tempo_points)
        self.require(baseline_frame is not None, "precommit_main_frame_position_is_readable",
                     "frame derived from project tempo map", baseline_qn)
        before = self._main_output_sample()
        before_ui = self._main_output_ui()
        monitor_status_is_main = isinstance(before_ui["monitor_status"].get("text"), str) \
            and before_ui["monitor_status"]["text"].startswith("主输出")
        self.require(
            before["project"].get("branch") == self.base_branch
            and before["project"].get("revision") == committed_head
            and before["project"].get("loading") is False
            and before["engine"].get("branch") == self.base_branch
            and before["engine"].get("revision") == committed_head
            and before["engine"].get("compiling") is False
            and before["engine"].get("has_error") is False
            and before["transport"].get("playing") is False
            and _same_number(before["transport"].get("playheadQuarterNotes"), baseline_qn)
            and before_ui.get("candidate_monitor_active") is False
            and monitor_status_is_main,
            "committed_graph_is_adopted_without_seek_and_candidate_monitor_is_inactive",
            {"project_ref": {"branch": self.base_branch, "revision": committed_head},
             "physical_graph_ref": {"branch": self.base_branch, "revision": committed_head},
             "playing": False, "playhead_qn": baseline_qn,
             "candidate_monitor_active": False, "monitor_status": "main output (identity checked while playing)"},
            {"main": before, "ui": before_ui, "monitor_status_is_main": monitor_status_is_main},
        )
        last_observed: dict[str, Any] = {}

        def main_output_ready() -> dict[str, Any] | None:
            try:
                main = self._main_output_sample()
                ui = self._main_output_ui()
                qn = main["transport"].get("playheadQuarterNotes")
                frame = self._main_frame_at_qn(float(qn), tempo_points) if qn is not None else None
                peaks = main["master_pcm_peak"]
                positive_pcm = any(value is not None and value > 0
                                   for value in (peaks.get("left"), peaks.get("right")))
                correct_identity = self._main_identity_matches(
                    ui["monitor_status"], self.base_branch, committed_head)
                observed = {
                    "main": main, "ui": ui, "main_frame": frame,
                    "frames_advanced": frame - baseline_frame if frame is not None else None,
                    "positive_master_pcm": positive_pcm,
                    "monitor_identity_matches": correct_identity,
                }
                last_observed.clear()
                last_observed.update(observed)
                correct_graph = main["project"].get("branch") == self.base_branch \
                    and main["project"].get("revision") == committed_head \
                    and main["project"].get("loading") is False \
                    and main["engine"].get("branch") == self.base_branch \
                    and main["engine"].get("revision") == committed_head \
                    and main["engine"].get("compiling") is False \
                    and main["engine"].get("has_error") is False
                return observed if main["transport"].get("playing") is True \
                    and frame is not None and frame > baseline_frame \
                    and positive_pcm and ui.get("candidate_monitor_active") is False \
                    and correct_identity and correct_graph else None
            except (OSError, RuntimeError, ValueError, KeyError, TypeError) as error:
                last_observed.clear()
                last_observed.update({"sample_error": type(error).__name__})
                return None

        self.click("transport.play")
        try:
            playing = self.wait_for(
                "committed main graph produces advancing frames and positive master PCM",
                main_output_ready, timeout=15)
        except TimeoutError:
            screenshot: str | None = None
            try:
                screenshot = str(self.capture("committed-main-output-timeout").resolve())
            except (OSError, RuntimeError, ValueError, WorkflowFailure):
                pass
            try:
                if self.transport().get("playing") is True:
                    self.click("transport.play")
                    self.wait_for("main transport pauses after output-check timeout", lambda: (
                        state if (state := self.transport()).get("playing") is False else None), timeout=10)
            except (OSError, RuntimeError, TimeoutError, ValueError, WorkflowFailure):
                pass
            self.require(False, "committed_main_output_has_frames_pcm_and_main_identity",
                         {"playing": True, "frames_advanced": "> 0", "positive_master_pcm": True,
                          "physical_graph": {"branch": self.base_branch, "revision": committed_head},
                          "candidate_monitor_active": False},
                         {"last_observed": last_observed, "screenshot": screenshot})
            raise
        self.click("transport.play")
        paused = self.wait_for("main output transport pauses after PCM check", lambda: (
            state if (state := self.transport()).get("playing") is False else None), timeout=10)
        after = self._main_output_sample()
        after_ui = self._main_output_ui()
        after_frame = self._main_frame_at_qn(
            float(after["transport"]["playheadQuarterNotes"]), tempo_points)
        self.require(
            after["project"].get("branch") == self.base_branch
            and after["project"].get("revision") == committed_head
            and after["project"].get("loading") is False
            and after["engine"].get("branch") == self.base_branch
            and after["engine"].get("revision") == committed_head
            and after["engine"].get("compiling") is False
            and after["engine"].get("has_error") is False
            and paused.get("playing") is False
            and after_frame is not None and after_frame > baseline_frame
            and after_ui.get("candidate_monitor_active") is False
            and isinstance(after_ui["monitor_status"].get("text"), str)
            and after_ui["monitor_status"]["text"].startswith("主输出"),
            "committed_main_output_paused_with_graph_identity_and_advanced_frames",
            {"playing": False, "physical_graph": {"branch": self.base_branch, "revision": committed_head},
             "candidate_monitor_active": False, "frames_advanced": "> 0"},
            {"main": after, "ui": after_ui, "main_frame": after_frame,
             "frames_advanced": after_frame - baseline_frame if after_frame is not None else None},
        )
        self.record("committed_main_output_pcm_and_transport_playback_verified", {
            "precommit_paused_playhead_qn": baseline_qn,
            "precommit_paused_frame": baseline_frame,
            "playing_sample": playing,
            "paused_after_output_check": paused,
            "post_pause_main": after,
            "post_pause_ui": after_ui,
            "main_frame_after_pause": after_frame,
            "frames_advanced": after_frame - baseline_frame if after_frame is not None else None,
            "tempo_map_points": tempo_points,
            "frame_source": "controller.playheadQuarterNotes integrated over immutable project tempo_map",
        })
    def commit_then_undo_once(self) -> None:
        before_head = self.cli_head(self.base_branch)
        before_project = self.cli_project(self.base_branch, before_head, label="base_before_combined_commit")
        self.require(before_head == self.base_manual_revision and
                     _same_number(_parameter(before_project, self.filter_id, "cutoff"), 9600),
                     "precommit_target_is_manual_9600_head", self.base_manual_revision,
                     {"head": before_head, "cutoff": _parameter(before_project, self.filter_id, "cutoff")})
        precommit_ref = self.active_ref()
        precommit_transport = self.transport()
        self.require(precommit_ref == {"branch": self.base_branch, "revision": before_head}
                     and precommit_transport.get("playing") is False
                     and _same_number(precommit_transport.get("playheadQuarterNotes"),
                                      self.before_monitor["transport"].get("playheadQuarterNotes")),
                     "precommit_active_ref_and_paused_timeline_match_compare_baseline",
                     {"branch": self.base_branch, "revision": before_head,
                      "playheadQuarterNotes": self.before_monitor["transport"].get("playheadQuarterNotes"),
                      "playing": False},
                     {"active_ref": precommit_ref, "transport": precommit_transport})
        expected_project = copy.deepcopy(before_project)
        for branch in (self.branch_a, self.branch_b):
            source = self.source_projects[branch]
            for selector in self.selected_source_selectors[branch]:
                _apply_selector(expected_project, selector, source)
        if self.read("sidebar.collaboration", "checked").get("checked") is not True:
            self.click("sidebar.collaboration")
        self.wait_for("one explicit combined commit action enabled", lambda: (
            item if (item := self.ui_bounds("collaboration.commit")) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=30)
        self.capture("combined-stage-before-commit")
        self.click("collaboration.commit")
        committed_ref = self.wait_for("combined merge commit publishes a new target head", lambda: (
            ref if (ref := self.active_ref()).get("branch") == self.base_branch
            and ref.get("revision") and ref.get("revision") != before_head
            and self.project_state().get("loading") is False else None), timeout=90)
        inventory_committed = self.cli_branches()
        committed_head = self.cli_head(self.base_branch, inventory_committed)
        source_heads = {
            self.branch_a: inventory_committed[self.branch_a]["head_revision"],
            self.branch_b: inventory_committed[self.branch_b]["head_revision"],
        }
        expected_source_heads = {
            self.branch_a: self.evidence["branches"]["A"]["revision"],
            self.branch_b: self.evidence["branches"]["B"]["revision"],
        }
        main_head = self.cli_head("main", inventory_committed)
        self.require(source_heads == expected_source_heads and main_head == self.main_initial_revision,
                     "combined_commit_only_changes_private_target_branch",
                     {"sources": expected_source_heads, "main_revision": self.main_initial_revision},
                     {"sources": source_heads, "main_revision": main_head})
        self.require(committed_head == committed_ref["revision"],
                     "committed_local_cli_revision_matches_studio_ref",
                     committed_ref["revision"], committed_head)
        committed_engine = self.wait_for_graph_adoption(
            "committed combined", {"branch": self.base_branch, "revision": committed_head})
        self.require(committed_engine.get("revision") == committed_head
                     and self.transport().get("playing") is False,
                     "combined_commit_revision_is_live_main_graph_and_transport_paused",
                     {"revision": committed_head, "playing": False},
                     {"engine": committed_engine, "transport": self.transport()})
        committed_project = self.cli_project(self.base_branch, committed_head, label="base_after_combined_commit")
        self.require(_same_number(_parameter(committed_project, self.filter_id, "cutoff"), 9600),
                     "one_combined_commit_preserves_manual_9600_hz", 9600,
                     _parameter(committed_project, self.filter_id, "cutoff"))
        self.verify_committed_main_output(committed_head, committed_project, precommit_transport)
        self.require(_clean_semantics(committed_project) == _clean_semantics(expected_project),
                     "committed_snapshot_equals_exact_immutable_A_B_selector_overlay",
                     "full committed semantic state equals precommit snapshot plus exactly chosen selectors",
                     {"committed_revision": committed_head, "expected_project_id": expected_project.get("id"),
                      "committed_project_id": committed_project.get("id")})
        selected_values = []
        for branch in (self.branch_a, self.branch_b):
            for selector in self.selected_source_selectors[branch]:
                expected_value = _selector_value(self.source_projects[branch], selector)
                actual_value = _selector_value(committed_project, selector)
                selected_values.append({"branch": branch, "selector": selector,
                                        "immutable_source_value": expected_value,
                                        "committed_value": actual_value})
                self.require(expected_value == actual_value,
                             branch + "_committed_value_matches_exactly_selected_immutable_selector",
                             expected_value, actual_value)
        self.require(_device(committed_project, self.saturation_id) is not None
                     and any(item.get("id") == self.automation_id
                             and item.get("target") == {"device_id": self.envelope_id, "key": "release_ms"}
                             for item in committed_project.get("automation", [])
                             if isinstance(item, dict)),
                     "committed_snapshot_contains_exact_A_insert_and_B_release_automation",
                     {"A": self.saturation_id, "B": self.automation_id},
                     {"A_present": _device(committed_project, self.saturation_id) is not None,
                      "B_release_present": any(item.get("id") == self.automation_id
                          and item.get("target") == {"device_id": self.envelope_id, "key": "release_ms"}
                          for item in committed_project.get("automation", [])
                          if isinstance(item, dict))})
        commit_clicks = sum(step.get("step") == "real_ui_click:collaboration.commit"
                            for step in self.evidence["steps"])
        self.require(commit_clicks == 1, "exactly_one_public_combined_commit_click", 1, commit_clicks)
        self.record("one_combined_commit_verified_by_private_local_cli_snapshot", {
            "old_target_head": before_head, "new_target_head": committed_head,
            "commit_ui_clicks": commit_clicks, "selected_selector_count": len(selected_values),
            "selected_immutable_and_committed_values": selected_values,
            "source_heads_unchanged": source_heads, "main_head_unchanged": main_head,
        })
        self.capture("combined-commit-visible")
        self.wait_for("one undo control enabled after combined commit", lambda: (
            item if (item := self.ui_bounds("edit.undo")) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=25)
        self.click("edit.undo")
        undone_ref = self.wait_for("one Undo publishes a new target head", lambda: (
            ref if (ref := self.active_ref()).get("branch") == self.base_branch
            and ref.get("revision") and ref.get("revision") not in {before_head, committed_head}
            and self.project_state().get("loading") is False else None), timeout=75)
        inventory_undo = self.cli_branches()
        undo_head = self.cli_head(self.base_branch, inventory_undo)
        self.require(undo_head == undone_ref["revision"], "undo_ui_head_matches_private_local_cli",
                     undone_ref["revision"], undo_head)
        undo_engine = self.wait_for_graph_adoption(
            "the one-step Undo", {"branch": self.base_branch, "revision": undo_head})
        self.require(undo_engine.get("revision") == undo_head
                     and self.transport().get("playing") is False,
                     "undo_revision_is_live_main_graph_and_transport_paused",
                     {"revision": undo_head, "playing": False},
                     {"engine": undo_engine, "transport": self.transport()})
        undo_project = self.cli_project(self.base_branch, undo_head, label="base_after_one_undo")
        self.require(_clean_semantics(undo_project) == _clean_semantics(before_project),
                     "one_undo_reverts_A_and_B_and_restores_exact_premerge_content",
                     "undo content equals precommit 9600-Hz snapshot",
                     {"undo_revision": undo_head, "precommit_revision": before_head,
                      "undo_cutoff": _parameter(undo_project, self.filter_id, "cutoff"),
                      "undo_A_insert_present": _device(undo_project, self.saturation_id) is not None,
                      "undo_B_automation_present": any(item.get("id") == self.automation_id
                          for item in undo_project.get("automation", []) if isinstance(item, dict))})
        self.require(_same_number(_parameter(undo_project, self.filter_id, "cutoff"), 9600)
                     and _device(undo_project, self.saturation_id) is None
                     and not any(item.get("id") == self.automation_id
                                 for item in undo_project.get("automation", []) if isinstance(item, dict)),
                     "undo_preserves_9600_and_removes_both_selected_contributions",
                     {"cutoff": 9600, "A_insert": "absent", "B_automation": "absent"},
                     {"cutoff": _parameter(undo_project, self.filter_id, "cutoff"),
                      "A_insert_present": _device(undo_project, self.saturation_id) is not None,
                      "B_automation_present": any(item.get("id") == self.automation_id
                          for item in undo_project.get("automation", []) if isinstance(item, dict))})
        after_main = self.cli_project("main", self.main_initial_revision, label="main_unchanged_after_undo")
        self.require(_clean_semantics(after_main) == _clean_semantics(self.main_initial),
                     "main_branch_stays_unchanged_after_combined_commit_and_undo",
                     "same fresh Master+kit snapshot", {"main_revision": self.main_initial_revision,
                                                         "project_id": after_main.get("id")})
        undo_clicks = sum(step.get("step") == "real_ui_click:edit.undo" for step in self.evidence["steps"])
        self.require(undo_clicks == 1, "exactly_one_public_undo_click", 1, undo_clicks)
        self.record("single_ui_undo_reverted_combined_A_B_but_preserved_manual_9600", {
            "commit_head": committed_head, "undo_head": undo_head,
            "undo_ui_clicks": undo_clicks, "cutoff_hz": _parameter(undo_project, self.filter_id, "cutoff"),
            "A_removed": _device(undo_project, self.saturation_id) is None,
            "B_removed": not any(item.get("id") == self.automation_id
                                 for item in undo_project.get("automation", []) if isinstance(item, dict)),
            "main_revision_unchanged": self.main_initial_revision,
        })
    def finish_exit(self) -> None:
        if self.click_if_available("monitor.exit"):
            control = "monitor.exit"
        elif self.click_if_available("compare.stop"):
            control = "compare.stop"
        else:
            control = "none"
        self.wait_for("review monitor inactive at explicit exit", lambda: (
            state if (state := self.read("compare.panel", "active"))
            and state.get("active") is False else None), timeout=35)
        blind = self.read("compare.panel", "blind").get("blind")
        self.require(blind is False, "exit_does_not_reenter_blind_or_hide_result", False, blind)
        self.capture("workflow-exited-monitor")
        self.click("workspace.arrange")
        arrangement = self.read("workspace.arrange", "checked").get("checked")
        self.require(arrangement is True, "workflow_exits_compare_to_normal_arrangement",
                     True, arrangement)
        self.capture("workflow-finished-arrangement")
        self.record("review_monitor_explicitly_exited", {"monitor_control": control,
                     "active_ref": self.active_ref(), "transport": self.transport(),
                     "workspace": "arrange"})

    def discard_staged_preview(self) -> None:
        if self.read("sidebar.collaboration", "checked").get("checked") is not True:
            self.click("sidebar.collaboration")
        self.wait_for("public discard action enabled for smoke preview", lambda: (
            item if (item := self.ui_bounds("collaboration.discard")) and item.get("visible") is True
            and item.get("enabled") is True else None), timeout=20)
        self.click("collaboration.discard")
        self.wait_for("staged preview discarded without project write", lambda: (
            True if all((item is None or item.get("visible") is not True)
                        for item in (self.ui_bounds("compare.mergePreview"),
                                     self.ui_bounds("collaboration.commit"))) else None), timeout=45)
        head = self.cli_head(self.base_branch)
        self.require(head == self.base_manual_revision, "discarded_preview_keeps_target_branch_unchanged",
                     self.base_manual_revision, head)
        self.record("staged_merge_preview_discarded_by_public_ui", {
            "branch_head": head, "project_revision": self.active_ref().get("revision"),
        })

    def finalize(self, mode: str) -> int:
        failed_steps = [step["step"] for step in self.evidence["steps"]
                        if step.get("status") == "NOT_PASSED"]
        optional_skips = [step["step"] for step in self.evidence["steps"]
                          if step.get("status") == "SKIPPED"]
        manual_reviews = self.evidence.get("manual_review_required", [])
        status, exit_code = classify_workflow_result(
            mode=mode, failed_steps=failed_steps, optional_skips=optional_skips,
            manual_review_required=manual_reviews if isinstance(manual_reviews, list) else [],
        )
        self.evidence["execution_mode"] = mode
        self.evidence["status"] = status
        self.evidence["failed_steps"] = failed_steps
        self.evidence["optional_skips"] = optional_skips
        self.evidence["optional_feature_gaps"] = optional_skips
        self.evidence["manual_review_required_count"] = len(manual_reviews)
        self.evidence["exit_code"] = exit_code
        self.evidence["finished_utc"] = datetime.now(timezone.utc).isoformat()
        self.flush()
        return exit_code

    def run_smoke(self) -> int:
        self.smoke_mode = True
        self.private_directories()
        self.start_desktop()
        self.record("private_desktop_smoke_started", {"binary": str(self.binary), "screen": self.screen})
        initial_transport = self.ensure_paused_and_measure()
        self.record("smoke_initial_playhead_measured_while_paused", initial_transport)
        fresh = self.open_menu_and_create_new()
        kit_project = self.install_trusted_drop_kit()
        self.install_qhd_text_scale()
        self.require(int(fresh.get("sample_rate", 0)) == self.sample_rate
                     and int(kit_project.get("sample_rate", 0)) == self.sample_rate,
                     "smoke_drop_workflow_precondition_sample_rate", self.sample_rate,
                     {"new_project_rate": fresh.get("sample_rate"),
                      "trusted_kit_project_rate": kit_project.get("sample_rate")})
        base_revision, inventory = self.run_drop()
        self.select_base_in_studio()
        self.require(self.active_ref() == {"branch": self.base_branch, "revision": base_revision},
                     "smoke_studio_selected_drop_base",
                     {"branch": self.base_branch, "revision": base_revision}, self.active_ref())
        self.ensure_paused_and_measure()
        self.prepare_nonblind_comparison(inventory, timeout=120)
        self.make_manual_filter_change()
        self.stage_combined_collaboration_preview()
        self.inspect_combined_preview()
        self.discard_staged_preview()
        self.skipped("blind_original_a_b_live_switch_and_reveal",
                     "not attempted in smoke mode; full blind/reveal path is reserved for explicit --run")
        self.skipped("single_commit_and_undo", "smoke mode stops after the read-only merged preview")
        self.finish_exit()
        final_active = self.active_ref()
        final_transport = self.transport()
        final_engine = self.engine_ref()
        self.require(final_active.get("branch") == self.base_branch
                     and final_engine.get("branch") == self.base_branch
                     and final_engine.get("revision") == final_active.get("revision")
                     and final_transport.get("playing") is False,
                     "smoke_final_active_ref_and_transport",
                     {"branch": self.base_branch, "playing": False},
                     {"active_ref": final_active, "engine": final_engine, "transport": final_transport})
        return self.finalize("smoke")

    def run(self) -> int:
        self.private_directories()
        self.start_desktop()
        initial_transport = self.ensure_paused_and_measure()
        self.record("initial_transport_playhead_measured_while_paused", initial_transport)
        fresh = self.open_menu_and_create_new()
        kit_project = self.install_trusted_drop_kit()
        self.install_qhd_text_scale()
        self.require(int(fresh.get("sample_rate", 0)) == self.sample_rate
                     and int(kit_project.get("sample_rate", 0)) == self.sample_rate,
                     "Drop_workflow_precondition_sample_rate", self.sample_rate,
                     {"new_project_rate": fresh.get("sample_rate"),
                      "trusted_kit_project_rate": kit_project.get("sample_rate")})
        base_revision, inventory = self.run_drop()
        self.select_base_in_studio()
        selected = self.active_ref()
        self.require(selected.get("branch") == self.base_branch
                     and selected.get("revision") == base_revision,
                     "studio_current_branch_is_private_drop_base",
                     {"branch": self.base_branch, "revision": base_revision}, selected)
        self.ensure_paused_and_measure()
        self.prepare_blind_comparison(inventory)
        self.exercise_blind_live_monitor()
        self.reveal_and_inspect_live()
        self.optional_analysis_waveform_phase()
        self.make_manual_filter_change()
        self.stage_combined_collaboration_preview()
        self.inspect_combined_preview()
        self.commit_then_undo_once()
        self.finish_exit()
        final_active = self.active_ref()
        final_transport = self.transport()
        final_engine = self.engine_ref()
        self.require(final_active.get("branch") == self.base_branch
                     and final_engine.get("branch") == self.base_branch
                     and final_engine.get("revision") == final_active.get("revision")
                     and final_engine.get("compiling") is False and final_engine.get("has_error") is False
                     and final_transport.get("playing") is False,
                     "final_active_ref_and_main_transport_are_stable",
                     {"branch": self.base_branch, "engine_revision": final_active.get("revision"),
                      "playing": False},
                     {"active_ref": final_active, "engine": final_engine, "transport": final_transport})
        return self.finalize("run")

    def close(self) -> None:
        if self.bridge is not None:
            try:
                self.bridge.close()
            except OSError:
                pass
            self.bridge = None
        if self.proc is not None and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
                self.proc.wait(timeout=12)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
        if self.log_file is not None and not self.log_file.closed:
            self.log_file.flush()
            self.log_file.close()
        if self.out.exists():
            for path in self.out.rglob("*"):
                if path.is_file():
                    try:
                        path.chmod(0o600)
                    except OSError:
                        pass


def validate_run_configuration(screen: str) -> tuple[Path, Path, str]:
    binary_value = os.environ.get("DIVISI_WORKFLOW_BINARY", "")
    expected_scratch = ROOT / "build/CompareProof"
    if SCRATCH.is_symlink() or SCRATCH.resolve() != expected_scratch:
        raise WorkflowFailure("refusing a redirected CompareProof scratch path")
    if SCRATCH.exists() and not SCRATCH.is_dir():
        raise WorkflowFailure("CompareProof scratch path is not a directory")
    if not binary_value:
        raise WorkflowFailure("set DIVISI_WORKFLOW_BINARY to the integrated desktop binary; no default build is used")
    binary = Path(binary_value).expanduser()
    if not binary.is_absolute():
        raise WorkflowFailure("DIVISI_WORKFLOW_BINARY must be an absolute path")
    binary = binary.resolve(strict=True)
    if not binary.is_file() or not os.access(binary, os.X_OK):
        raise WorkflowFailure(f"DIVISI_WORKFLOW_BINARY is not an executable file: {binary}")
    cli_value = os.environ.get("DIVISI_WORKFLOW_CLI_BINARY", "")
    cli_binary = Path(cli_value).expanduser() if cli_value else binary.with_name("divisi-cli")
    if not cli_binary.is_absolute():
        raise WorkflowFailure("DIVISI_WORKFLOW_CLI_BINARY must be an absolute path")
    cli_binary = cli_binary.resolve(strict=True)
    if not cli_binary.is_file() or not os.access(cli_binary, os.X_OK):
        raise WorkflowFailure(f"standalone divisi-cli is not an executable file: {cli_binary}")
    forbidden = [(ROOT / "build/m1-desk").resolve(), (ROOT / "build/M1").resolve()]
    for root in forbidden:
        if any(path == root or root in path.parents for path in (binary, cli_binary)):
            raise WorkflowFailure(f"refusing a protected Main build/delivery executable: {root}")
    match = re.fullmatch(r"(\d+)x(\d+)x(16|24|32)", screen)
    if not match or int(match.group(1)) < 2560 or int(match.group(2)) < 1440:
        raise WorkflowFailure("DIVISI_WORKFLOW_XVFB_SCREEN must be at least 2560x1440x24 for QHD validation")
    if not PYTHON.is_file() or not os.access(PYTHON, os.X_OK):
        raise WorkflowFailure(f"uv-managed interpreter missing: {PYTHON}; use the repository .venv")
    return binary, cli_binary, screen


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--run", action="store_true",
                      help="run full QHD automation; exit 0 means automated checks passed only, review screenshots listed in evidence")
    mode.add_argument("--smoke", action="store_true",
                      help="run optional nonblind staged-preview smoke; remains PARTIAL and exits 2")
    mode.add_argument("--self-test", action="store_true",
                      help="run offline parser and result-classification checks (default)")
    parser.add_argument("--screen", default=os.environ.get("DIVISI_WORKFLOW_XVFB_SCREEN", "2560x1440x24"),
                        help="isolated Xvfb WIDTHxHEIGHTx16|24|32; must be at least QHD")
    args = parser.parse_args(argv)
    if not args.run and not args.smoke:
        return _parser_self_test()
    workflow: CompareWorkflow | None = None
    evidence_path: str | None = None
    try:
        binary, cli_binary, screen = validate_run_configuration(args.screen)
        SCRATCH.mkdir(mode=0o700, parents=True, exist_ok=True)
        SCRATCH.chmod(0o700)
        workflow = CompareWorkflow(binary, cli_binary, screen)
        result = workflow.run_smoke() if args.smoke else workflow.run()
        evidence_path = str(workflow.evidence_path.resolve())
        return result
    except BaseException as error:
        if workflow is not None:
            workflow.evidence["status"] = "NOT_PASSED"
            workflow.evidence["exit_code"] = 1
            workflow.evidence["execution_mode"] = "smoke" if args.smoke else "run"
            workflow.evidence["evidence_gaps"].append({
                "item": "workflow_or_public_ui_seam", "status": "NOT_PASSED",
                "reason": str(error),
            })
            workflow.evidence["failure"] = {"type": type(error).__name__, "message": str(error)}
            workflow.evidence["failed_steps"] = [
                step["step"] for step in workflow.evidence["steps"]
                if step.get("status") == "NOT_PASSED"
            ]
            workflow.evidence["optional_feature_gaps"] = [
                step["step"] for step in workflow.evidence["steps"]
                if step.get("status") == "SKIPPED"
            ]
            workflow.evidence["manual_review_required_count"] = len(
                workflow.evidence.get("manual_review_required", [])
            )
            try:
                workflow.flush()
            except OSError:
                pass
            evidence_path = str(workflow.evidence_path.resolve())
        print(json.dumps({"status": "NOT_PASSED", "exit_code": 1,
                          "error_type": type(error).__name__, "error": str(error),
                          "manual_review_required": workflow.evidence.get("manual_review_required", [])
                          if workflow else [],
                          "evidence": evidence_path}, ensure_ascii=False,
                         separators=(",", ":")), file=sys.stderr)
        return 1
    finally:
        if workflow is not None:
            workflow.close()
            if evidence_path:
                evidence = workflow.evidence
                print(json.dumps({
                    "status": evidence.get("status"),
                    "exit_code": evidence.get("exit_code", 1),
                    "manual_review_required": evidence.get("manual_review_required", []),
                    "optional_feature_gap_count": len(evidence.get("optional_feature_gaps", [])),
                    "evidence": evidence_path,
                }, ensure_ascii=False, separators=(",", ":")))


if __name__ == "__main__":
    raise SystemExit(main())
