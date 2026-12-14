#!/usr/bin/env python3
"""Private black-box GUI + SDK proof for editing and consuming tempo/meter maps."""
from __future__ import annotations

import argparse
import math
import os
import re
import sys
import traceback
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW_DIR = ROOT / "tests" / "workflow"
if str(WORKFLOW_DIR) not in sys.path:
    sys.path.insert(0, str(WORKFLOW_DIR))

from touch_write import (  # noqa: E402
    TouchWriteHarness,
    base_value,
    lane_for,
    lane_points,
)
from acceptance import qn, require  # noqa: E402


TEMPO_INITIAL = [(0.0, 120.0)]
METER_INITIAL = [(0.0, 4, 4)]
TEMPO_FULL = [(0.0, 120.0), (4.0, 90.0), (7.0, 150.0)]
METER_FULL = [(0.0, 4, 4), (4.0, 3, 4), (7.0, 7, 8)]


def tempo_points(project: dict[str, Any]) -> list[tuple[float, float]]:
    points = project.get("tempo_map", [])
    require(isinstance(points, list), f"project tempo_map is not an array: {points!r}")
    return sorted((qn(point.get("at")), float(point.get("bpm", float("nan"))))
                  for point in points)


def meter_points(project: dict[str, Any]) -> list[tuple[float, int, int]]:
    points = project.get("time_signature_map", [])
    require(isinstance(points, list), f"project time_signature_map is not an array: {points!r}")
    return sorted((qn(point.get("at")), int(point.get("numerator", 0)),
                   int(point.get("denominator", 0))) for point in points)


def assert_points(actual: list[tuple[Any, ...]], expected: list[tuple[Any, ...]], label: str) -> None:
    require(len(actual) == len(expected),
            f"{label}: expected exactly {len(expected)} points (no erased/duplicate markers), got {actual!r}")
    for index, (got, want) in enumerate(zip(actual, expected, strict=True)):
        require(math.isclose(float(got[0]), float(want[0]), rel_tol=0.0, abs_tol=1e-8),
                f"{label}[{index}] QN mismatch: expected {want[0]!r}, got {got[0]!r}")
        require(got[1:] == want[1:],
                f"{label}[{index}] value mismatch: expected {want[1:]!r}, got {got[1:]!r}")


def maps_match(project: dict[str, Any], tempos: list[tuple[Any, ...]],
               meters: list[tuple[Any, ...]]) -> bool:
    try:
        assert_points(tempo_points(project), tempos, "tempo_map")
        assert_points(meter_points(project), meters, "time_signature_map")
        return True
    except AssertionError:
        return False


def frame_at_qn(project: dict[str, Any], target_qn: float) -> int:
    """Independent absolute endpoint conversion from the SDK snapshot's active tempo map."""
    rate = int(project.get("sample_rate", 0))
    require(rate > 0 and math.isfinite(target_qn) and target_qn >= 0,
            f"cannot map QN to project frames: rate={rate}, qn={target_qn}")
    cursor = 0.0
    elapsed = 0.0
    bpm = 120.0
    for at, next_bpm in tempo_points(project):
        if at <= cursor:
            bpm = next_bpm
            continue
        if target_qn < at:
            break
        elapsed += (at - cursor) * 60.0 / bpm
        cursor = at
        bpm = next_bpm
    elapsed += (target_qn - cursor) * 60.0 / bpm
    return math.floor(elapsed * rate + 0.5)


def parse_number(value: Any, label: str) -> float:
    try:
        parsed = float(value)
    except (TypeError, ValueError):
        raise AssertionError(f"{label} is not numeric: {value!r}") from None
    require(math.isfinite(parsed), f"{label} is not finite: {value!r}")
    return parsed


class P3ClockHarness(TouchWriteHarness):
    """Existing isolated Harness plus the stable helper flow from touch_write.py."""

    def __init__(self) -> None:
        super().__init__()
        self.evidence["harness"] = "tests/workflow/p3_clock.py"
        self.evidence["suite"] = "P3 timing-map GUI + SDK + playback workflow"
        self.evidence["contract_sources"] = {
            "map_editor_object_names": [
                "transport.timeSignature", "transport.tempoMapEditor", "tempoMap.type",
                "tempoMap.positionMode", "tempoMap.position", "tempoMap.value",
                "tempoMap.denominator", "tempoMap.add", "tempoMap.update",
                "tempoMap.remove", "tempoMap.close", "tempoMap.node.<kind>.<zero-based-index>",
                "transport.position", "transport.activeBpm", "edit.undo", "edit.redo",
                "loop.startBar", "loop.endBar", "automationPanel", "automation.writeToggle",
            ],
            "time_ops_command_schemas_not_invoked_by_this_gui_test": [
                "tempo.point.add {op,at,bpm}", "tempo.point.update {op,at,bpm}",
                "tempo.point.remove {op,at}",
                "time_signature.point.add {op,at,numerator,denominator}",
                "time_signature.point.update {op,at,numerator,denominator}",
                "time_signature.point.remove {op,at}",
            ],
            "edit_path": "real QML controls via DebugBridge QtTest; SDK inspect/history are read-only",
        }
        self.flush()

    def head_snapshot(self) -> tuple[str, dict[str, Any]]:
        require(self.client is not None, "workflow SDK is unavailable")
        summary = self.sdk_summary(self.client, branch="main")
        revision = str(summary.get("revision", ""))
        require(bool(revision), f"SDK summary omitted the main revision: {summary!r}")
        project = self.sdk_project(self.client, branch="main", revision=revision)
        return revision, project

    def wait_private_clock_ready(self) -> dict[str, Any]:
        """Wait for the live demo graph and stopped transport before a loop click."""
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
            if not isinstance(frame_value, (int, float)):
                previous_frame = None
                stable_samples = 0
                return None
            frame = int(frame_value)
            observed = {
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
                "timeline_frame": frame,
            }
            ready_state = (
                bool(revision) and project.get("loading") is False and
                engine.get("audio_available") is True and engine.get("pipewire_connected") is True and
                str(engine.get("active_revision", "")) == revision and
                engine.get("graph_compiling") is False and not engine.get("graph_error") and
                transport.get("playing") is False and engine_transport.get("state") == "stopped" and
                int(counters.get("rendered_callbacks", 0)) > 0
            )
            if not ready_state:
                previous_frame = None
                stable_samples = 0
                return None
            stable_samples = stable_samples + 1 if frame == previous_frame else 1
            previous_frame = frame
            observed["stable_frame_samples"] = stable_samples
            return observed if stable_samples >= 3 else None

        result = self.wait_for("private PipeWire graph and stopped demo transport are stable", ready,
                               timeout=45)
        self.record("private_clock_ready_before_loop_input", result)
        return result

    def reset_transport(self) -> dict[str, Any]:
        """Normalize transport with real controls and retain one-shot loop diagnostics."""
        before = self.transport()
        if before.get("playing"):
            self.dbg("click", objectName="transport.stop")
            before = self.wait_for("transport stops before reset", lambda: (
                state if (state := self.transport()).get("playing") is False else None))
        loop_before = self.dbg("read", objectName="transport.loop",
                               properties=["checked", "enabled"]).get("values", {})
        require(loop_before.get("checked") is bool(before.get("loopEnabled")) and
                loop_before.get("enabled") is True,
                f"transport loop control disagrees with the live state before reset: "
                f"{before!r}, {loop_before!r}")
        after = before
        loop_after = loop_before
        if before.get("loopEnabled"):
            self.dbg("click", objectName="transport.loop")
            try:
                after = self.wait_for("real Loop button disables the initial demo loop", lambda: (
                    state if (state := self.transport()).get("loopEnabled") is False else None))
            except TimeoutError as error:
                after = self.transport()
                loop_after = self.dbg("read", objectName="transport.loop",
                                      properties=["checked", "enabled"]).get("values", {})
                engine = self.dbg("stats").get("engine", {})
                self.record("loop_disable_failed_after_ready", {
                    "reason": str(error), "before_transport": before, "after_transport": after,
                    "button_before": loop_before, "button_after": loop_after, "engine": engine,
                })
                raise
            loop_after = self.dbg("read", objectName="transport.loop",
                                  properties=["checked", "enabled"]).get("values", {})
        if abs(float(after.get("playheadQuarterNotes", 0.0))) > 1e-6:
            self.enter_entry("transport.position", "1")
            after = self.wait_for("real bar-one seek resets the playhead", lambda: (
                state if abs(float((state := self.transport()).get("playheadQuarterNotes", 1.0))) <= 1e-6
                else None))
        self.record("transport_normalized_for_p3", {
            "before": before, "after": after, "loop_button_before": loop_before,
            "loop_button_after": loop_after,
        })
        return after

    def await_maps(self, label: str, tempos: list[tuple[Any, ...]],
                   meters: list[tuple[Any, ...]], *, after_revision: str | None = None,
                   timeout: float = 20) -> tuple[str, dict[str, Any]]:
        result: tuple[str, dict[str, Any]] | None = None

        def matches() -> bool:
            nonlocal result
            revision, project = self.head_snapshot()
            if after_revision is not None and revision == after_revision:
                return False
            if not maps_match(project, tempos, meters):
                return False
            result = (revision, project)
            return True

        self.wait_for(f"SDK confirms {label}", matches, timeout=timeout)
        require(result is not None, f"SDK did not capture {label}")
        return result

    def assert_editor_visible(self) -> None:
        # Popup is a QQuickPopup, not a QQuickItem; verify its actual visible child control.
        close = self.dbg("bounds", objectName="tempoMap.close")
        require(close.get("visible") is True and close.get("enabled") is True,
                f"tempo map editor close control is not visible/reachable: {close!r}")
        for name in ("tempoMap.type", "tempoMap.positionMode", "tempoMap.position",
                     "tempoMap.value", "tempoMap.add", "tempoMap.update", "tempoMap.remove",
                     "tempoMap.nodes"):
            item = self.dbg("bounds", objectName=name)
            require(item.get("visible") is True,
                    f"tempo-map editor control is not visible: {name}: {item!r}")

    def select_combo_index(self, name: str, index: int) -> dict[str, Any]:
        current = self.dbg("read", objectName=name, properties=["currentIndex"]).get("values", {})
        require("currentIndex" in current, f"ComboBox {name} omitted currentIndex: {current!r}")
        if int(current["currentIndex"]) != index:
            bounds = self.dbg("bounds", objectName=name)
            require(bounds.get("visible") is True and bounds.get("enabled") is True,
                    f"ComboBox is not available: {name}: {bounds!r}")
            self.dbg("click", objectName=name)
            self.dbg("key", objectName=name, key="Home")
            for _ in range(index):
                self.dbg("key", objectName=name, key="Down")
            self.dbg("key", objectName=name, key="Enter")
        values: dict[str, Any] = {}

        def selected() -> dict[str, Any] | None:
            nonlocal values
            values = self.dbg("read", objectName=name, properties=["currentIndex"]).get("values", {})
            return values if int(values.get("currentIndex", -1)) == index else None

        self.wait_for(f"real selection of {name} index {index}", selected, timeout=5)
        return values

    def enter_entry(self, name: str, value: str) -> None:
        bounds = self.dbg("bounds", objectName=name)
        require(bounds.get("visible") is True and bounds.get("enabled") is True,
                f"Entry is not enabled/visible: {name}: {bounds!r}")
        self.dbg("doubleClick", objectName=name)
        input_name = name + ".input"
        self.dbg("key", objectName=input_name, text=value)
        self.dbg("key", objectName=input_name, key="Enter")

    def read_entry(self, name: str) -> dict[str, Any]:
        return self.dbg("read", objectName=name, properties=["value", "display"]).get("values", {})

    def set_text_scale_125(self) -> dict[str, Any]:
        scale = self.dbg("read", objectName="surface", properties=["textScale"]).get("values", {})
        require("textScale" in scale, f"surface omitted textScale: {scale!r}")
        baseline = float(scale["textScale"])
        require(math.isclose(baseline, 1.0, abs_tol=1e-9),
                f"private display profile should start at 100%, got {baseline}")
        settings = self.dbg("read", objectName="display.settings", properties=["checked"]).get("values", {})
        if settings.get("checked") is not True:
            self.dbg("click", objectName="display.settings")
        increments: list[float] = []
        for index in range(5):
            before = float(self.dbg("read", objectName="surface", properties=["textScale"])
                           .get("values", {}).get("textScale", 0.0))
            self.dbg("click", objectName="display.plus")
            after = self.wait_for(
                f"display text scale increment {index + 1}/5",
                lambda: (value if (value := float(self.dbg(
                    "read", objectName="surface", properties=["textScale"]
                ).get("values", {}).get("textScale", 0.0))) > before + 0.049 else None),
                timeout=5,
            )
            increments.append(float(after))
        final = float(increments[-1])
        require(math.isclose(final, 1.25, abs_tol=1e-9), f"UI text scale did not reach 125%: {increments!r}")
        shot = self.capture("p3-clock-display-125")
        # Click a real workspace control outside the display popup (which closes on outside press).
        self.dbg("click", objectName="workspace.arrange")
        closed = self.dbg("read", objectName="display.settings", properties=["checked"]).get("values", {})
        require(closed.get("checked") is False, f"display settings remained open after outside click: {closed!r}")
        self.record("125_percent_text_real_ui", {
            "baseline": baseline, "increments": increments, "final": final,
            "screenshot": shot, "dismissed_with_real_workspace_click": True,
        })
        return {"baseline": baseline, "final": final, "screenshot": shot}

    def add_tempo(self, at: int, bpm: int, before_revision: str,
                  expected: list[tuple[Any, ...]]) -> tuple[str, dict[str, Any]]:
        self.enter_entry("tempoMap.position", str(at))
        self.enter_entry("tempoMap.value", str(bpm))
        before = self.history_count()
        self.dbg("click", objectName="tempoMap.add")
        revision, project = self.await_maps(
            f"tempo add ({at},{bpm})", expected, METER_INITIAL,
            after_revision=before_revision,
        )
        self.wait_for("tempo-map Session confirmation re-enabled Add", lambda: (
            state if (state := self.dbg("bounds", objectName="tempoMap.add")).get("enabled") is True else None))
        require(self.history_count() >= before + 1,
                f"tempo-map Add did not create visible project history: {before} -> {self.history_count()}")
        return revision, project

    def add_meter(self, at: int, numerator: int, denominator: int,
                  before_revision: str, expected_tempo: list[tuple[Any, ...]],
                  expected_meter: list[tuple[Any, ...]]) -> tuple[str, dict[str, Any]]:
        self.enter_entry("tempoMap.position", str(at))
        self.enter_entry("tempoMap.value", str(numerator))
        denominator_index = {1: 0, 2: 1, 4: 2, 8: 3, 16: 4, 32: 5, 64: 6, 128: 7, 256: 8}[denominator]
        self.select_combo_index("tempoMap.denominator", denominator_index)
        before = self.history_count()
        self.dbg("click", objectName="tempoMap.add")
        revision, project = self.await_maps(
            f"meter add ({at},{numerator}/{denominator})", expected_tempo, expected_meter,
            after_revision=before_revision,
        )
        self.wait_for("meter-map Session confirmation re-enabled Add", lambda: (
            state if (state := self.dbg("bounds", objectName="tempoMap.add")).get("enabled") is True else None))
        require(self.history_count() >= before + 1,
                f"meter-map Add did not create visible project history: {before} -> {self.history_count()}")
        return revision, project

    def pan_automation_to_zero(self) -> dict[str, Any]:
        """Reuse the existing GUI pan when positive; accept a negative view if QN0 is visible."""
        view = self.automation_view()
        start = float(view.get("visibleStartQuarterNotes", 0.0))
        if start < -1e-6:
            panel = self.dbg("bounds", objectName="automationPanel")
            scale = float(view.get("pixelsPerQuarter", 0.0))
            span = ((float(panel.get("width", 0.0)) - float(view.get("timeOrigin", 0.0))) /
                    scale) if scale > 0.0 else -1.0
            end = start + span
            require(end >= -1e-6,
                    f"automation QN0 is outside the real visible span: start={start}, end={end}, "
                    f"view={view!r}, panel={panel!r}")
            self.record("automation_view_already_includes_qn0", {
                "view": view, "panel_width": panel.get("width"), "visible_end_qn": end,
                "action": "preserved visible viewport; no pan was needed",
            })
            return view
        return super().pan_automation_to_zero()

    def select_map_node(self, kind: str, index: int, expected_qn: float,
                        expected_value: float, *, denominator_index: int | None = None) -> dict[str, Any]:
        name = f"tempoMap.node.{kind}.{index}"
        bounds = self.dbg("bounds", objectName=name)
        require(bounds.get("visible") is True and bounds.get("enabled") is True,
                f"visible {kind} point-list delegate is unavailable: {name}: {bounds!r}")
        self.dbg("click", objectName=name)
        row = self.wait_for(f"select real {kind} node {index}", lambda: (
            values if (values := self.dbg("read", objectName=name, properties=["atQN", "chosen"])
                       .get("values", {})).get("chosen") is True else None))
        require(math.isclose(float(row.get("atQN", -1)), expected_qn, abs_tol=1e-8),
                f"selected {kind} list node has the wrong QN: {row!r}")
        position = self.read_entry("tempoMap.position")
        value = self.read_entry("tempoMap.value")
        require(math.isclose(parse_number(position.get("value"), "selected position"), expected_qn, abs_tol=1e-8),
                f"selecting {kind} node did not populate its QN editor: {position!r}")
        require(math.isclose(parse_number(value.get("value"), "selected value"), expected_value, abs_tol=1e-8),
                f"selecting {kind} node did not populate its value editor: {value!r}")
        if denominator_index is not None:
            denominator = self.dbg("read", objectName="tempoMap.denominator", properties=["currentIndex"])
            require(int(denominator.get("values", {}).get("currentIndex", -1)) == denominator_index,
                    f"selecting meter node did not populate denominator: {denominator!r}")
        return {"objectName": name, "node": row, "position": position, "value": value}
    def create_short_lane(self) -> tuple[str, dict[str, Any], float]:
        """Create a real GUI lane with its default [QN0, QN4) span for compact arm proof."""
        require(self.client is not None, "workflow SDK did not connect")
        before_summary, before = self.snapshot()
        matches = [item for item in before.get("automation", [])
                   if item.get("target", {}).get("device_id") == "demo.chord_bus.filter" and
                   item.get("target", {}).get("key") == "cutoff"]
        require(not matches, f"private M1 fixture unexpectedly already has the test lane: {matches!r}")
        self.dbg("click", objectName="device.automation")
        self.wait_for("compact automation editor visible", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="automationPanel")).get("visible") is True else None))
        target = self.dbg("read", objectName="automationPanel", properties=["newTargetAddress"])
        require(target.get("values", {}).get("newTargetAddress") == "demo.chord_bus.filter/cutoff",
                f"compact editor did not select the intended test target: {target!r}")
        self.dbg("click", objectName="automation.create")
        result: tuple[str, dict[str, Any], float] | None = None

        def created() -> bool:
            nonlocal result
            summary, project = self.snapshot()
            candidate = next((item for item in project.get("automation", [])
                              if item.get("target", {}).get("device_id") == "demo.chord_bus.filter" and
                              item.get("target", {}).get("key") == "cutoff"), None)
            if candidate is None or summary.get("revision") == before_summary.get("revision"):
                return False
            result = (str(candidate["id"]), candidate, base_value(project))
            return True

        self.wait_for("SDK confirms compact UI-created automation lane", created)
        require(result is not None, "compact UI-created automation lane was not captured")
        points = lane_points(result[1])
        require(len(points) == 2 and points[0][0] == 0.0 and points[-1][0] == 4.0,
                f"compact GUI lane should cover its default first bar [0,4): {points!r}")
        return result


    def set_playhead_bar(self, bar: str, expected_qn: float,
                         expected_bpm: float, expected_signature: str) -> dict[str, Any]:
        self.enter_entry("transport.position", bar)
        state: dict[str, Any] = {}

        def reached() -> dict[str, Any] | None:
            nonlocal state
            state = self.transport()
            if not math.isclose(float(state.get("playheadQuarterNotes", -99)), expected_qn,
                                rel_tol=0.0, abs_tol=1e-7):
                return None
            return state

        self.wait_for(f"bar seek {bar} maps to QN {expected_qn:g}", reached)
        position = self.dbg("read", objectName="transport.position", properties=["value", "display"])
        display = str(position.get("values", {}).get("display", ""))
        require(display.startswith(f"{int(math.floor(float(bar))):03d}."),
                f"bar/beat/subdivision monitor did not display requested one-based bar: {position!r}")
        bpm_text = str(self.dbg("read", objectName="transport.activeBpm", properties=["text"])
                       .get("values", {}).get("text", ""))
        require(math.isclose(parse_number(bpm_text, "active playhead BPM"), expected_bpm, abs_tol=1e-6),
                f"active tempo at QN {expected_qn:g} was {bpm_text!r}, expected {expected_bpm:g}")
        signature = self.dbg("read", objectName="transport.timeSignature", properties=["label"])
        label = str(signature.get("values", {}).get("label", ""))
        require(label == expected_signature,
                f"active meter at QN {expected_qn:g} was {label!r}, expected {expected_signature!r}")
        global_bpm = self.dbg("read", objectName="transport.bpm", properties=["value"])
        require(math.isclose(parse_number(global_bpm.get("values", {}).get("value"), "global BPM"),
                             120.0, abs_tol=1e-6),
                f"global initial BPM readout changed while seeking: {global_bpm!r}")
        return {"bar_input": bar, "playhead": state, "position_readout": position,
                "active_bpm_text": bpm_text, "active_signature": label,
                "global_bpm_value": global_bpm.get("values", {}).get("value")}

    def test_map_editing_and_seek_loop(self) -> tuple[str, dict[str, Any]]:
        require(self.client is not None, "workflow SDK did not connect")
        self.wait_private_clock_ready()
        self.reset_transport()
        baseline_revision, baseline = self.head_snapshot()
        require(int(baseline.get("sample_rate", 0)) == 48_000,
                f"demo clock fixture should use 48 kHz, got {baseline.get('sample_rate')!r}")
        assert_points(tempo_points(baseline), TEMPO_INITIAL, "M1 initial tempo map")
        assert_points(meter_points(baseline), METER_INITIAL, "M1 initial meter map")
        display = self.set_text_scale_125()
        self.capture("p3-clock-m1-125-percent")
        initial_signature = self.dbg("read", objectName="transport.timeSignature", properties=["label"])
        require(initial_signature.get("values", {}).get("label") == "4/4",
                f"default M1 signature changed before edit: {initial_signature!r}")

        self.dbg("click", objectName="transport.timeSignature")
        self.wait_for("tempo and meter map editor opens", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="tempoMap.close")).get("visible") is True else None))
        self.assert_editor_visible()
        require(int(self.dbg("read", objectName="tempoMap.type", properties=["currentIndex"])
                    .get("values", {}).get("currentIndex", -1)) == 0,
                "map editor did not open in Tempo mode")
        require(int(self.dbg("read", objectName="tempoMap.positionMode", properties=["currentIndex"])
                    .get("values", {}).get("currentIndex", -1)) == 0,
                "map editor did not default to explicit QN positions")
        require(int(self.dbg("read", objectName="tempoMap.nodes", properties=["count"])
                    .get("values", {}).get("count", -1)) == 1,
                "tempo editor did not show the original global point")

        revision, project = self.add_tempo(4, 90, baseline_revision, [(0.0, 120.0), (4.0, 90.0)])
        require(math.isclose(frame_at_qn(project, 4.0), 96_000, abs_tol=0),
                "tempo-knot QN4 did not map to the fixture's 96000 absolute frame")
        tempo4_node = self.select_map_node("tempo", 1, 4.0, 90.0)
        self.dbg("click", objectName="tempoMap.node.tempo.0")
        first_tempo = self.dbg("read", objectName="tempoMap.node.tempo.0", properties=["atQN", "chosen"])
        remove_first = self.dbg("bounds", objectName="tempoMap.remove")
        require(first_tempo.get("values", {}).get("chosen") is True and
                float(first_tempo.get("values", {}).get("atQN", -1)) == 0.0 and
                remove_first.get("enabled") is False,
                f"global initial tempo marker was not visible/protected: {first_tempo!r}, {remove_first!r}")
        revision, project = self.add_tempo(7, 150, revision,
                                           [(0.0, 120.0), (4.0, 90.0), (7.0, 150.0)])
        tempo7_node = self.select_map_node("tempo", 2, 7.0, 150.0)
        require(int(self.dbg("read", objectName="tempoMap.nodes", properties=["count"])
                    .get("values", {}).get("count", -1)) == 3,
                "tempo point list lost or duplicated a marker")
        self.capture("p3-clock-tempo-map-qn4-qn7")

        self.select_combo_index("tempoMap.type", 1)
        self.wait_for("Meter mode fields visible", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="tempoMap.denominator")).get("visible") is True else None))
        require(int(self.dbg("read", objectName="tempoMap.nodes", properties=["count"])
                    .get("values", {}).get("count", -1)) == 1,
                "meter editor did not preserve/display its own global point")
        revision, project = self.add_meter(4, 3, 4, revision,
                                           TEMPO_FULL, [(0.0, 4, 4), (4.0, 3, 4)])
        self.select_map_node("meter", 1, 4.0, 3.0, denominator_index=2)
        revision, project = self.add_meter(7, 7, 8, revision, TEMPO_FULL, METER_FULL)
        meter7_node = self.select_map_node("meter", 2, 7.0, 7.0, denominator_index=3)
        require(int(self.dbg("read", objectName="tempoMap.nodes", properties=["count"])
                    .get("values", {}).get("count", -1)) == 3,
                "meter point list lost or duplicated a marker")
        assert_points(tempo_points(project), TEMPO_FULL, "SDK tempo map after GUI edits")
        assert_points(meter_points(project), METER_FULL, "SDK meter map after GUI edits")
        require(frame_at_qn(project, 3.0) == 72_000 and frame_at_qn(project, 4.0) == 96_000 and
                frame_at_qn(project, 7.0) == 192_000 and frame_at_qn(project, 8.0) == 211_200,
                "tempo/meter SDK snapshot does not map to the P3 golden absolute frames")
        self.capture("p3-clock-editor-both-maps")
        self.dbg("click", objectName="tempoMap.close")
        self.wait_for("tempo-map editor closes through its named UI control", lambda: (
            state if (state := self.dbg("read", objectName="transport.timeSignature",
                                        properties=["checked"]).get("values", {})).get("checked") is False
            else None))

        undo_enabled = self.dbg("bounds", objectName="edit.undo")
        require(undo_enabled.get("enabled") is True, f"Undo is not enabled after map edits: {undo_enabled!r}")
        self.dbg("click", objectName="edit.undo")
        undo_revision, undo_project = self.await_maps(
            "Undo removes only the most recently added meter point", TEMPO_FULL,
            [(0.0, 4, 4), (4.0, 3, 4)], after_revision=revision,
        )
        redo_enabled = self.dbg("bounds", objectName="edit.redo")
        require(redo_enabled.get("enabled") is True, f"Redo is not enabled after map Undo: {redo_enabled!r}")
        self.dbg("click", objectName="edit.redo")
        redo_revision, project = self.await_maps("Redo restores the full timing maps", TEMPO_FULL,
                                                 METER_FULL, after_revision=undo_revision)
        require(redo_revision != revision and maps_match(project, TEMPO_FULL, METER_FULL),
                "map Undo/Redo did not restore every original and edited point")
        self.wait_for("DebugBridge reflects the redo revision", lambda: (
            state if (state := self.stats().get("project", {})).get("revisionId") == redo_revision else None))
        self.record("gui_tempo_meter_edit_and_undo_redo", {
            "baseline_revision": baseline_revision, "edited_revision": revision,
            "undo_revision": undo_revision, "redo_revision": redo_revision,
            "baseline_maps": {"tempo": TEMPO_INITIAL, "meter": METER_INITIAL},
            "after_add_maps": {"tempo": tempo_points(project), "meter": meter_points(project)},
            "selected_tempo_nodes": [tempo4_node, tempo7_node],
            "selected_meter_node": meter7_node,
            "first_tempo_marker_protected": True,
            "undo_restored_only_last_meter_add": maps_match(
                undo_project, TEMPO_FULL, [(0.0, 4, 4), (4.0, 3, 4)]),
            "redo_restored_exact_maps": True,
            "text_scale": display["final"], "screenshot": "p3-clock-editor-both-maps.png",
        })

        seek4 = self.set_playhead_bar("2", 4.0, 90.0, "3/4")
        seek7 = self.set_playhead_bar("3", 7.0, 150.0, "7/8")
        history_before_transport = self.history_count()
        self.enter_entry("loop.startBar", "1.75")
        self.wait_for("loop start bar maps to QN3", lambda: (
            state if bool((state := self.transport()).get("loopEnabled")) and
            math.isclose(float(state.get("loopStartQuarterNotes", -99)), 3.0, abs_tol=1e-7) else None))
        self.enter_entry("loop.endBar", "3.2857142857142856")
        loop_state = self.wait_for("loop end bar maps to QN8", lambda: (
            state if bool((state := self.transport()).get("loopEnabled")) and
            math.isclose(float(state.get("loopStartQuarterNotes", -99)), 3.0, abs_tol=1e-7) and
            math.isclose(float(state.get("loopEndQuarterNotes", -99)), 8.0, abs_tol=1e-7) else None))
        loop_revision, loop_project = self.head_snapshot()
        require(maps_match(loop_project, TEMPO_FULL, METER_FULL),
                "transport loop editing changed or lost a tempo/meter marker")
        require(loop_revision == redo_revision,
                f"UI loop edits changed the project revision: {redo_revision!r} -> {loop_revision!r}")
        loop_frames = [frame_at_qn(loop_project, float(loop_state["loopStartQuarterNotes"])),
                       frame_at_qn(loop_project, float(loop_state["loopEndQuarterNotes"]))]
        require(loop_frames == [72_000, 211_200],
                f"bar loop [3,8) did not use the actual multi-tempo graph: {loop_frames!r}")
        require(loop_frames[1] - loop_frames[0] == 139_200,
                f"loop frame duration differs from the golden graph: {loop_frames!r}")
        require(self.history_count() == history_before_transport,
                "bar seek/loop controls unexpectedly created project history")
        self.capture("p3-clock-loop-qn3-qn8-frames-72000-211200")

        # Seek near the non-exclusive endpoint; real playback must wrap at QN8 to QN3.
        self.enter_entry("transport.position", "3.25")
        before_loop_play = self.wait_for("fractional bar 3.25 seeks to QN7.875", lambda: (
            state if math.isclose(float((state := self.transport()).get("playheadQuarterNotes", -99)),
                                  7.875, abs_tol=1e-7) else None))
        active_before_wrap = self.dbg("read", objectName="transport.activeBpm", properties=["text"])
        require(math.isclose(parse_number(active_before_wrap.get("values", {}).get("text"),
                                          "pre-wrap playhead tempo"), 150.0, abs_tol=1e-6),
                f"playhead near QN8 did not use the 150 BPM segment: {active_before_wrap!r}")
        self.dbg("click", objectName="transport.play")
        playing = self.wait_for("GUI Play starts loop playback", lambda: (
            state if self.transport().get("playing") is True and
            (state := self.transport()) else None))
        wrap_state = self.wait_for("actual loop wraps QN8 back into [QN3,QN8)", lambda: (
            state if 3.0 <= float((state := self.transport()).get("playheadQuarterNotes", -99)) < 7.875
            else None), timeout=5)
        require(3.0 <= float(wrap_state["playheadQuarterNotes"]) < 8.0,
                f"loop playback left the expected QN interval: {wrap_state!r}")
        self.capture("p3-clock-live-loop-wrap")
        self.dbg("click", objectName="transport.stop")
        self.wait_for("loop playback stops", lambda: self.transport().get("playing") is False)
        if self.transport().get("loopEnabled"):
            self.dbg("click", objectName="transport.loop")
            self.wait_for("loop is disabled after wrap proof", lambda: self.transport().get("loopEnabled") is False)
        self.record("music_time_bar_seek_active_tempo_and_frame_loop", {
            "bar2_seek": seek4, "bar3_seek": seek7,
            "loop_input_bars": [1.75, 3.2857142857142856],
            "loop_qn": [loop_state["loopStartQuarterNotes"], loop_state["loopEndQuarterNotes"]],
            "loop_frame_endpoints": loop_frames, "loop_frames_at_project_rate": loop_project["sample_rate"],
            "pre_wrap_playhead": before_loop_play, "play_started": bool(playing.get("playing")),
            "playhead_after_real_wrap": wrap_state,
            "frame_conversion": "independent absolute-endpoint conversion from the SDK project map",
            "transport_history_unchanged": True,
        })
        return redo_revision, project

    def test_multi_tempo_automation(self, *, touch_across_knot: bool) -> None:
        require(self.client is not None, "automation proof needs the private SDK client")
        self.reset_transport()
        revision, project = self.head_snapshot()
        assert_points(tempo_points(project), TEMPO_FULL, "multi-tempo map before automation")
        assert_points(meter_points(project), METER_FULL, "multi-meter map before automation")
        dial_name = self.focus_target()
        if touch_across_knot:
            lane_id, _lane, base = self.create_full_lane()
            expected_span_end = 16.0
        else:
            lane_id, _lane, base = self.create_short_lane()
            expected_span_end = 4.0
        def lane_project() -> dict[str, Any] | None:
            candidate = self.snapshot()[1]
            return candidate if any(item.get("id") == lane_id
                                    for item in candidate.get("automation", [])) else None

        project_after_lane = self.wait_for(
            "GUI-created automation lane spans the clock map", lane_project,
        )
        lane_points_initial = lane_points(lane_for(project_after_lane, lane_id))
        require(len(lane_points_initial) == 2 and
                math.isclose(lane_points_initial[0][0], 0.0, abs_tol=1e-8) and
                math.isclose(lane_points_initial[-1][0], expected_span_end, abs_tol=1e-8),
                f"automation lane does not span QN0..{expected_span_end:g}: {lane_points_initial!r}")
        require(math.isclose(base_value(project_after_lane), base, abs_tol=1e-8),
                "GUI lane creation changed the original parameter base")
        require(math.isclose(base, 12_000.0, abs_tol=1e-8),
                f"demo M1 cutoff base changed unexpectedly: {base!r}")
        # Start 1.5 QN before the knot to leave real UI-event latency for a pre-knot sample.
        self.enter_entry("transport.position", "1.625")
        start_state = self.wait_for("automation touch begins before tempo knot at QN2.5", lambda: (
            state if math.isclose(float((state := self.transport()).get("playheadQuarterNotes", -99)),
                                  2.5, abs_tol=1e-7) else None))
        self.dbg("click", objectName="transport.play")
        self.wait_for("transport plays before arming multi-tempo automation", lambda: (
            state if (state := self.transport()).get("playing") is True else None))

        guard_names = ["canArmAutomationWrite", "writeReadHeadAvailable", "writePlayheadInSpan",
                       "writeSpanStart", "writeSpanEnd", "writeTargetArmed"]
        guard_values: dict[str, Any] = {}

        def guards_ready() -> dict[str, Any] | None:
            nonlocal guard_values
            guard_values = self.dbg("read", objectName="automationPanel", properties=guard_names).get("values", {})
            return guard_values if guard_values.get("canArmAutomationWrite") is True and \
                guard_values.get("writeReadHeadAvailable") is True and \
                guard_values.get("writePlayheadInSpan") is True else None

        self.wait_for("multi-tempo automation is armable when playhead/readhead/span guards pass",
                      guards_ready, timeout=10)
        require(guard_values.get("writeTargetArmed") is False and
                math.isclose(float(guard_values.get("writeSpanStart", -1)), 0.0, abs_tol=1e-8) and
                math.isclose(float(guard_values.get("writeSpanEnd", -1)), expected_span_end, abs_tol=1e-8),
                f"automation write span/read mode is incorrect: {guard_values!r}")
        arm = self.dbg("read", objectName="automation.writeToggle", properties=["checked", "enabled", "hint"])
        require(arm.get("values", {}).get("checked") is False and arm.get("values", {}).get("enabled") is True,
                f"multi-tempo Write is not a visible, explicitly armable UI action: {arm!r}")
        self.dbg("click", objectName="automation.writeToggle")
        armed = self.wait_for("explicit Automation Write arm acknowledgement", lambda: (
            values if (values := self.dbg("read", objectName="automation.writeToggle",
                                          properties=["checked", "enabled"]).get("values", {}))
            .get("checked") is True else None))
        armed_panel = self.dbg("read", objectName="automationPanel", properties=guard_names).get("values", {})
        require(armed_panel.get("writeTargetArmed") is True,
                f"AutomationPanel did not confirm the selected write target: {armed_panel!r}")

        touch_evidence: dict[str, Any] = {"touch_across_tempo_knot": False,
                                          "multi_tempo_arm_only": True}
        if touch_across_knot:
            touch_evidence["multi_tempo_arm_only"] = False
            # Use the same named real knob and held mouse gesture as touch_write.py, with QN4
            # intentionally between samples. This is a GUI gesture, not a direct model write.
            self.dbg("click", objectName="workspace.rack")
            self.wait_for("real cutoff knob visible for a held write gesture", lambda: (
                bounds if (bounds := self.dbg("bounds", objectName=dial_name)).get("visible") is True else None))
            target_arm = self.dbg("read", objectName="device.automationWrite",
                                  properties=["checked", "enabled", "hint"]).get("values", {})
            require(target_arm.get("checked") is True,
                    f"device inspector lost the AutomationPanel write arm: {target_arm!r}")
            dial = self.dbg("bounds", objectName=dial_name)
            cx, cy = float(dial["width"]) / 2, float(dial["height"]) / 2
            initial_read = self.knob_scalars(dial_name)
            initial_automation = self.require_readback(initial_read, base, "before tempo-knot write")
            start_qn = float(self.transport().get("playheadQuarterNotes", -1))
            require(start_qn >= 2.4 and start_qn < 4.0,
                    f"touch write did not begin in the pre-knot tempo segment: {start_qn}")
            history_before = self.history_count()
            self.dbg("mousePress", objectName=dial_name, x=cx, y=cy)
            self.dbg("mouseMove", objectName=dial_name, x=cx, y=cy + 8.0)
            first_preview = self.wait_for("first live knob preview before the tempo knot", lambda: (
                values if (values := self.knob_scalars(dial_name)).get("dragging") is True and
                values.get("automationWrite") is True and
                abs(float(values.get("value", initial_read["value"])) - float(initial_read["value"])) > 1.0
                else None))
            first_value = float(first_preview["value"])
            # The first held sample above is in the pre-knot segment; the following move occurs after QN4.
            self.dbg("mouseMove", objectName=dial_name, x=cx, y=cy + 16.0)
            second_preview = self.wait_for("held knob updates before crossing QN4", lambda: (
                values if (values := self.knob_scalars(dial_name)).get("dragging") is True and
                abs(float(values.get("value", first_value)) - first_value) > 1.0 else None))
            second_value = float(second_preview["value"])
            post_knot = self.wait_for("live playback crosses QN4 into 90 BPM segment", lambda: (
                state if float((state := self.transport()).get("playheadQuarterNotes", -1)) >= 4.2
                and state.get("playing") is True else None), timeout=6)
            bpm_at_post_knot = self.dbg("read", objectName="transport.activeBpm", properties=["text"])
            require(math.isclose(parse_number(bpm_at_post_knot.get("values", {}).get("text"),
                                              "post-knot active BPM"), 90.0, abs_tol=1e-6),
                    f"live playhead crossing QN4 did not hand off to 90 BPM: {bpm_at_post_knot!r}")
            signature_at_post_knot = self.dbg("read", objectName="transport.timeSignature", properties=["label"])
            require(signature_at_post_knot.get("values", {}).get("label") == "3/4",
                    f"live playhead crossing QN4 did not hand off to 3/4: {signature_at_post_knot!r}")
            self.dbg("mouseMove", objectName=dial_name, x=cx, y=cy + 24.0)
            third_preview = self.wait_for("held knob updates in the post-knot segment", lambda: (
                values if (values := self.knob_scalars(dial_name)).get("dragging") is True and
                abs(float(values.get("value", second_value)) - second_value) > 1.0 else None))
            third_value = float(third_preview["value"])
            post_sample = self.wait_for("playhead advances within the post-knot segment", lambda: (
                state if float((state := self.transport()).get("playheadQuarterNotes", -1)) >= 4.55
                and state.get("playing") is True else None), timeout=6)
            self.dbg("mouseRelease", objectName=dial_name, x=cx, y=cy + 24.0)
            released = self.wait_for("release ends the real automation gesture", lambda: (
                values if (values := self.knob_scalars(dial_name)).get("dragging") is False and
                values.get("pending") is False else None))
            released_automation = self.require_readback(released, base, "after tempo-knot write")
            after_summary, after_project = self.snapshot()
            updated_lane = lane_for(after_project, lane_id)
            updated_points = lane_points(updated_lane)
            gesture_points = [(at, value) for at, value in updated_points
                              if max(0.0, start_qn - 0.2) <= at <= 5.0]
            require(any(at < 4.0 for at, _ in gesture_points) and
                    any(at >= 4.0 for at, _ in gesture_points) and len(gesture_points) >= 3,
                    f"real Touch samples did not persist on both sides of QN4: {gesture_points!r}")
            require(any(abs(value - 12000.0) > 1.0 for _, value in gesture_points),
                    f"real knob gesture did not change the automation value: {gesture_points!r}")
            require(math.isclose(base_value(after_project), base, abs_tol=1e-8),
                    "touch-writing changed the base parameter value")
            pre_frame = frame_at_qn(after_project, max(at for at, _ in gesture_points if at < 4.0))
            post_frame = frame_at_qn(after_project, min(at for at, _ in gesture_points if at >= 4.0))
            knot_frame = frame_at_qn(after_project, 4.0)
            require(pre_frame < knot_frame <= post_frame,
                    f"touch samples did not cross the actual QN4 frame boundary: {pre_frame}, {knot_frame}, {post_frame}")
            require(after_summary.get("revision") != revision,
                    "real touch gesture did not publish a Session revision")
            final_read = self.require_readback(released, base, "single-frame automation base handoff")
            touch_evidence = {
                "touch_across_tempo_knot": True, "starting_qn": start_qn,
                "pre_knot_start_readhead": start_state, "post_knot_readhead": post_knot,
                "post_knot_sample_readhead": post_sample,
                "active_bpm_after_knot": bpm_at_post_knot.get("values", {}).get("text"),
                "active_meter_after_knot": signature_at_post_knot.get("values", {}).get("label"),
                "automation_readhead_before_touch": initial_automation,
                "preview_values": [float(initial_read["value"]), first_value, second_value, third_value],
                "gesture_points_qn_and_value": gesture_points,
                "gesture_points_project_frames": [pre_frame, post_frame],
                "knot_frame": knot_frame,
                "release_automation_readhead": released_automation,
                "release_value_after_single_frame_handoff": final_read,
                "base_before_after": [base, base_value(after_project)],
                "history_before_after": [history_before, self.history_count()],
                "revision_after": after_summary.get("revision"),
            }
            self.dbg("click", objectName="transport.stop")
            self.wait_for("tempo-knot Touch playback stops", lambda: self.transport().get("playing") is False)
            disarmed = self.wait_for("stop returns automation to Read mode", lambda: (
                values if (values := self.dbg("read", objectName="device.automationWrite",
                                              properties=["checked"]).get("values", {}))
                .get("checked") is False else None))
            touch_evidence["disarmed_on_stop"] = disarmed.get("checked") is False
        else:
            self.dbg("click", objectName="transport.stop")
            self.wait_for("multi-tempo arm-only playback stops", lambda: self.transport().get("playing") is False)
            touch_evidence["reason"] = "compact screen: validated visible arm/readhead/span; QHD run owns held cross-knot gesture"

        final_revision, final_project = self.head_snapshot()
        assert_points(tempo_points(final_project), TEMPO_FULL, "tempo map after automation proof")
        assert_points(meter_points(final_project), METER_FULL, "meter map after automation proof")
        self.capture("p3-clock-multi-tempo-automation")
        self.record("multi_tempo_automation_arm_and_touch", {
            "initial_revision": revision, "lane_id": lane_id,
            "lane_span_qn": [lane_points_initial[0][0], lane_points_initial[-1][0]],
            "base_value": base, "automation_guards_while_playing": guard_values,
            "arm_control_before": arm.get("values"), "arm_control_after": armed,
            "automation_panel_after_arm": armed_panel, "touch": touch_evidence,
            "final_revision": final_revision,
            "tempo_map_preserved": tempo_points(final_project),
            "meter_map_preserved": meter_points(final_project),
            "screen": self.xvfb_screen,
        })


def inspect_log(harness: P3ClockHarness) -> dict[str, Any]:
    text = harness.log_path.read_text(encoding="utf-8", errors="replace") if harness.log_path.exists() else ""
    fatal_markers = ("QQmlApplicationEngine failed to load component", "Segmentation fault",
                     "QQuickWindow: Failed to create", "FATAL: ")
    fatal = [line for line in text.splitlines() if any(marker in line for marker in fatal_markers)]
    warnings = [line for line in text.splitlines() if "QML Warning" in line or "QML Error" in line]
    summary = {"path": str(harness.log_path), "bytes": len(text.encode("utf-8")),
               "fatal_markers": fatal[:20], "qml_warning_lines": warnings[:20],
               "qml_warning_count": len(warnings),
               "desktop_returncode": harness.proc.returncode if harness.proc is not None else None}
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--screen", default="2560x1440x24",
                        help="private Xvfb size (run once at 2560x1440x24 and once at 1280x800x24)")
    options = parser.parse_args()
    if not re.fullmatch(r"\d+x\d+x(?:16|24|32)", options.screen):
        parser.error("--screen must be WIDTHxHEIGHTx16|24|32")
    previous_screen = os.environ.get("DIVISI_WORKFLOW_XVFB_SCREEN")
    os.environ["DIVISI_WORKFLOW_XVFB_SCREEN"] = options.screen
    try:
        harness = P3ClockHarness()
    finally:
        if previous_screen is None:
            os.environ.pop("DIVISI_WORKFLOW_XVFB_SCREEN", None)
        else:
            os.environ["DIVISI_WORKFLOW_XVFB_SCREEN"] = previous_screen
    width, height, _depth = map(int, harness.xvfb_screen.split("x"))
    harness.evidence["screen_profile"] = {"xvfb": harness.xvfb_screen,
                                         "expected_window_px": [width, height],
                                         "ui_text_scale_percent": 125}
    outcome = 0
    try:
        harness.start_desktop()
        opening = harness.capture("p3-clock-opening")
        require(int(opening.get("width", 0)) == width and int(opening.get("height", 0)) == height,
                f"private screenshot dimensions differ from requested Xvfb profile: {opening!r}")
        harness.test_map_editing_and_seek_loop()
        harness.test_multi_tempo_automation(touch_across_knot=width >= 2000)
        harness.evidence["status"] = "passed"
    except Exception as error:
        harness.evidence["status"] = "failed"
        harness.evidence["failure"] = {"message": str(error), "traceback": traceback.format_exc()}
        if harness.proc is not None and harness.proc.poll() is None and harness.bridge is not None:
            try:
                harness.capture("p3-clock-failure")
            except Exception as capture_error:
                harness.evidence.setdefault("evidence_gaps", []).append(
                    {"item": "failure screenshot", "reason": str(capture_error)})
        outcome = 1
    finally:
        harness.close()
    log_summary = inspect_log(harness)
    harness.record("private_desktop_log_inspection", log_summary)
    if log_summary.get("fatal_markers"):
        harness.evidence["status"] = "failed_log_inspection"
        harness.evidence["log_inspection_failure"] = log_summary["fatal_markers"]
        harness.flush()
        outcome = 1
    if harness.evidence.get("cleanup_errors"):
        outcome = 1
    if harness.evidence.get("status") != "passed":
        outcome = 1
    print(f"P3 clock workflow status: {harness.evidence['status']}")
    print(f"Evidence: {harness.evidence_path}")
    print(f"Desktop log: {harness.log_path}")
    if outcome:
        print("P3 clock workflow failed; inspect evidence.json, screenshots, and private desktop log.", file=sys.stderr)
    return outcome


if __name__ == "__main__":
    raise SystemExit(main())
