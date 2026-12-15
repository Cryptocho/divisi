#!/usr/bin/env python3
"""Isolated GUI workflow for touch-writing automation through a real knob gesture."""
from __future__ import annotations

import math
import sys
import traceback
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW_DIR = ROOT / "tests" / "workflow"
if str(WORKFLOW_DIR) not in sys.path:
    sys.path.insert(0, str(WORKFLOW_DIR))

from acceptance import Harness, qn, require  # noqa: E402


TARGET = "demo.chord_bus.filter/cutoff"
TRACK = "demo.chord_bus"
DEVICE = "demo.chord_bus.filter"
LANE_END_QN = 16.0

CUTOFF_MIN_HZ = 10.0
CUTOFF_MAX_HZ = 20_000.0


def lane_for(project: dict[str, Any], lane_id: str) -> dict[str, Any]:
    lane = next((item for item in project.get("automation", []) if item.get("id") == lane_id), None)
    require(lane is not None, f"automation lane disappeared: {lane_id}")
    return lane


def track_for(project: dict[str, Any], track_id: str) -> dict[str, Any] | None:
    return next((item for item in project.get("tracks", []) if item.get("id") == track_id), None)


def base_value(project: dict[str, Any]) -> float:
    device = next((item for item in project.get("devices", []) if item.get("id") == DEVICE), None)
    require(device is not None, f"project has no selected device: {DEVICE}")
    return float(device.get("parameters", {}).get("cutoff", float("nan")))


def lane_points(lane: dict[str, Any]) -> list[tuple[float, float]]:
    return sorted((qn(point.get("at")), float(point.get("value"))) for point in lane.get("points", []))


class TouchWriteHarness(Harness):
    def __init__(self) -> None:
        super().__init__()
        self.evidence["harness"] = "tests/workflow/touch_write.py"
        self.evidence["suite"] = "QHD GUI automation touch-write workflow"
        self.flush()

    def snapshot(self) -> tuple[dict[str, Any], dict[str, Any]]:
        require(self.client is not None, "workflow SDK is not connected")
        summary = self.sdk_summary(self.client, branch="main")
        project = self.sdk_project(self.client, branch="main", revision=str(summary.get("revision", "")))
        return summary, project

    def history_count(self) -> int:
        require(self.client is not None, "workflow SDK is not connected")
        revisions = self.client.history(branch="main", limit=1000).get("revisions", [])
        require(isinstance(revisions, list), f"history omitted revisions: {revisions!r}")
        return len(revisions)

    def knob_scalars(self, dial_name: str) -> dict[str, Any]:
        values = self.dbg("read", objectName=dial_name, properties=[
            "value", "automationReadValue", "hasAutomationReadValue", "baseValue",
            "modulationMinimum", "modulationMaximum", "rangeDetails",
            "dragging", "pending", "automationWrite",
        ]).get("values", {})
        require(all(key in values for key in
                    ("value", "automationReadValue", "hasAutomationReadValue", "baseValue",
                     "modulationMinimum", "modulationMaximum", "rangeDetails",
                     "dragging", "pending", "automationWrite")),
                f"knob readback omitted required scalar properties: {values!r}")
        return values

    @staticmethod
    def require_readback(values: dict[str, Any], expected_base: float, label: str) -> float:
        require(values.get("dragging") is False and values.get("pending") is False,
                f"{label}: knob gesture/preview is still active: {values!r}")
        require(values.get("automationWrite") is True,
                f"{label}: armed target no longer exposes its automation read: {values!r}")
        dial_value = float(values["value"])
        automation_value = float(values["automationReadValue"])
        require(math.isfinite(dial_value) and math.isfinite(automation_value) and
                values.get("hasAutomationReadValue") is True and
                CUTOFF_MIN_HZ <= automation_value <= CUTOFF_MAX_HZ,
                f"{label}: automation read is not finite/in the supported cutoff span: {values!r}")
        require(abs(dial_value - automation_value) <= 1.0,
                f"{label}: released dial differs from the live automation read by over 1 Hz: {values!r}")
        require(abs(float(values["baseValue"]) - expected_base) < 1e-6,
                f"{label}: knob base value changed: {values!r}")
        return automation_value

    def focus_target(self) -> str:
        self.dbg("click", objectName="workspace.rack")
        track_name = "track:" + TRACK
        track = self.wait_for("demo chord-bus track visible", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName=track_name)).get("visible") is True else None))
        require(track.get("enabled") is True, f"demo chord-bus track is disabled: {track!r}")
        self.dbg("click", objectName=track_name, x=float(track["width"]) * 0.08,
                 y=float(track["height"]) * 0.5)
        self.wait_for("demo chord-bus selected", lambda: (
            values if (values := self.dbg("read", objectName=track_name,
                                          properties=["current"]).get("values", {})).get("current") is True
            else None))
        chain_name = "chain.device:" + DEVICE
        chain = self.wait_for("demo filter in device chain", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName=chain_name)).get("visible") is True else None))
        require(chain.get("enabled") is True, f"demo filter chain item is disabled: {chain!r}")
        self.dbg("click", objectName=chain_name)
        dial_name = "dial:" + TARGET
        dial = self.wait_for("selected Cutoff knob visible", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName=dial_name)).get("visible") is True else None))
        require(dial.get("enabled") is True, f"selected Cutoff knob is disabled: {dial!r}")
        return dial_name

    def reset_transport(self) -> None:
        transport = self.transport()
        if transport.get("playing"):
            self.dbg("click", objectName="transport.stop")
            transport = self.wait_for("transport stopped", lambda: (
                state if (state := self.transport()).get("playing") is False else None))
        if transport.get("loopEnabled"):
            self.dbg("click", objectName="transport.loop")
            transport = self.wait_for("loop disabled for continuous write", lambda: (
                state if (state := self.transport()).get("loopEnabled") is False else None))
        if abs(float(transport.get("playheadQuarterNotes", 0.0))) > 1e-6:
            position = "transport.position"
            self.dbg("doubleClick", objectName=position)
            self.dbg("key", objectName=position + ".input", text="1")
            self.dbg("key", objectName=position + ".input", key="Enter")
            self.wait_for("transport position reset to bar one", lambda: (
                state if abs(float((state := self.transport()).get("playheadQuarterNotes", 1.0))) < 1e-6
                else None))

    def automation_view(self) -> dict[str, Any]:
        values = self.dbg(
            "read", objectName="automationPanel",
            properties=["timeOrigin", "visibleStartQuarterNotes", "pixelsPerQuarter"],
        ).get("values", {})
        require(all(key in values for key in
                    ("timeOrigin", "visibleStartQuarterNotes", "pixelsPerQuarter")),
                f"automation editor omitted viewport coordinates: {values!r}")
        return values

    def show_automation_range(self, start_qn: float, end_qn: float) -> dict[str, Any]:
        for _ in range(48):
            view = self.automation_view()
            panel = self.dbg("bounds", objectName="automationPanel")
            time_origin = float(view["timeOrigin"])
            visible_start = float(view["visibleStartQuarterNotes"])
            pixels_per_quarter = float(view["pixelsPerQuarter"])
            require(pixels_per_quarter > 0 and float(panel.get("width", 0.0)) > time_origin,
                    f"automation timeline mapping is invalid: {view!r}, {panel!r}")
            visible_end = visible_start + (float(panel["width"]) - time_origin) / pixels_per_quarter
            margin = 8.0 / pixels_per_quarter
            if (start_qn >= visible_start - 1e-6 and
                    end_qn + margin <= visible_end):
                return view
            if visible_end - visible_start < end_qn - start_qn + 2 * margin:
                self.dbg("click", objectName="automation.zoomOut")
            elif start_qn < visible_start - 1e-6:
                self.dbg("click", objectName="automation.panLeft")
            else:
                self.dbg("click", objectName="automation.panRight")
        raise AssertionError(
            f"could not expose automation range [{start_qn}, {end_qn}] QN; "
            f"last mapping {self.automation_view()!r}")

    def create_full_lane(self) -> tuple[str, dict[str, Any], float]:
        # The device shortcut opens the editor for this exact selected knob; create is a real GUI transaction.
        self.dbg("click", objectName="device.automation")
        self.wait_for("automation editor visible", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="automationPanel")).get("visible") is True
            else None))
        controls = self.wait_for("selected knob offered as the new lane target", lambda: (
            values if (values := self.dbg(
                "read", objectName="automationPanel", properties=["newTargetAddress"]
            ).get("values", {})).get("newTargetAddress") == TARGET else None))
        _ = controls
        create = self.dbg("bounds", objectName="automation.create")
        require(create.get("visible") is True and create.get("enabled") is True,
                f"automation create control is unavailable: {create!r}")
        self.dbg("click", objectName="automation.create")
        def created_lane() -> dict[str, Any] | None:
            candidate = self.snapshot()[1]
            return candidate if any(
                item.get("target", {}).get("device_id") == DEVICE and
                item.get("target", {}).get("key") == "cutoff"
                for item in candidate.get("automation", [])
            ) else None
        project = self.wait_for("GUI-created automation lane", created_lane)
        lane = next(item for item in project.get("automation", [])
                    if item.get("target", {}).get("device_id") == DEVICE and
                    item.get("target", {}).get("key") == "cutoff")
        lane_id = str(lane["id"])
        require(lane.get("interpolation") == "linear", f"write target is not a linear lane: {lane!r}")
        points = lane_points(lane)
        require(len(points) == 2 and abs(points[0][0]) < 1e-8 and
                abs(points[-1][0] - 4.0) < 1e-8,
                f"new lane did not start at QN 0 with its expected first-bar endpoint: {points!r}")
        # Preserve the editor's pre-roll; only require QN 0 through the target endpoint visible.
        view = self.show_automation_range(0.0, LANE_END_QN)

        # Extend its existing endpoint through real AutomationPoint drag so the whole recording stays in-range.
        endpoint_name = "automationPoint:" + format(points[-1][0], "g")
        point = self.wait_for("new lane endpoint handle visible", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName=endpoint_name)).get("visible") is True else None))
        props = self.dbg("read", objectName=endpoint_name, properties=[
            "pointAt", "pixelsPerQuarter", "laneHeight", "minValue", "maxValue", "logarithmic",
        ])["values"]
        ppq = float(props["pixelsPerQuarter"])
        require(ppq > 0 and float(props["pointAt"]) == points[-1][0],
                f"automation endpoint transform is invalid: {props!r}")
        panel = self.dbg("bounds", objectName="automationPanel")
        target_x = float(point["width"]) / 2 + (LANE_END_QN - points[-1][0]) * ppq
        target_graph_x = float(view["timeOrigin"]) + (
            LANE_END_QN - float(view["visibleStartQuarterNotes"])) * ppq
        require(target_graph_x + float(point["width"]) / 2 < float(panel["width"]),
                f"QHD editor cannot display QN {LANE_END_QN} at its current zoom: {panel!r}, {view!r}")
        center = {"objectName": endpoint_name, "x": float(point["width"]) / 2,
                  "y": float(point["height"]) / 2}
        end = {"objectName": endpoint_name, "x": target_x,
               "y": float(point["height"]) / 2}
        self.real_drag(center, end, steps=12)
        def endpoint_extended() -> dict[str, Any] | None:
            candidate = self.snapshot()[1]
            endpoint = max((qn(p.get("at")) for p in lane_for(candidate, lane_id).get("points", [])),
                           default=-1)
            return candidate if abs(endpoint - LANE_END_QN) < 1e-8 else None
        project = self.wait_for("lane endpoint extended to QN 16", endpoint_extended)
        lane = lane_for(project, lane_id)
        extended_points = lane_points(lane)
        height = float(props["laneHeight"])
        minimum, maximum = float(props["minValue"]), float(props["maxValue"])
        require(height > 0 and maximum > minimum,
                f"automation lane value geometry is invalid: {props!r}")
        if props.get("logarithmic") and minimum > 0:
            ratio = maximum / minimum
            value = points[-1][1]
            pixel_tolerance = max(value * (ratio ** (1 / height) - 1),
                                  value * (1 - ratio ** (-1 / height)))
        else:
            pixel_tolerance = (maximum - minimum) / height
        require(len(extended_points) == 2 and extended_points[0] == points[0] and
                abs(extended_points[-1][0] - LANE_END_QN) < 1e-8 and
                abs(extended_points[-1][1] - points[-1][1]) <= pixel_tolerance + 1e-6,
                f"endpoint drag changed more than pointer precision or altered the lane start: {extended_points!r}")
        before_vertical_summary, before_vertical_project = self.snapshot()
        base_before_vertical = base_value(before_vertical_project)
        before_vertical_points = lane_points(lane_for(before_vertical_project, lane_id))
        before_vertical_history = self.history_count()
        endpoint_name = "automationPoint:" + format(LANE_END_QN, "g")
        endpoint = self.wait_for("extended endpoint handle visible for value edit", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName=endpoint_name)).get("visible") is True
            else None))
        center = {"objectName": endpoint_name, "x": float(endpoint["width"]) / 2,
                  "y": float(endpoint["height"]) / 2}
        vertical_end = {**center, "y": center["y"] - 10.0}
        self.real_drag(center, vertical_end, steps=8)
        def vertical_point_changed() -> dict[str, Any] | None:
            candidate = self.snapshot()[1]
            current_points = lane_points(lane_for(candidate, lane_id))
            return candidate if (len(current_points) == 2 and
                abs(current_points[-1][0] - LANE_END_QN) < 1e-8 and
                abs(current_points[-1][1] - before_vertical_points[-1][1]) > 1e-6) else None
        vertical_project = self.wait_for("vertical point drag commits a value-only curve edit",
                                         vertical_point_changed)
        vertical_points = lane_points(lane_for(vertical_project, lane_id))
        after_vertical_summary, _ = self.snapshot()
        after_vertical_history = self.history_count()
        require(vertical_points[0] == before_vertical_points[0] and
                abs(vertical_points[-1][0] - before_vertical_points[-1][0]) < 1e-8 and
                abs(vertical_points[-1][1] - before_vertical_points[-1][1]) > 1e-6,
                f"vertical drag moved time or failed to edit the selected point value: {vertical_points!r}")
        require(base_value(vertical_project) == base_before_vertical,
                f"automation point drag changed the device base parameter: {base_value(vertical_project)}")
        require(after_vertical_summary.get("revision") != before_vertical_summary.get("revision") and
                after_vertical_history == before_vertical_history + 1,
                f"one vertical point drag must publish one CAS-protected history entry: "
                f"{before_vertical_history} -> {after_vertical_history}")
        self.record("automation_point_vertical_drag_cas", {
            "lane_id": lane_id, "before_points": before_vertical_points,
            "after_points": vertical_points, "base_value": base_value(vertical_project),
            "revision_before": before_vertical_summary.get("revision"),
            "revision_after": after_vertical_summary.get("revision"),
            "history_count_before_after": [before_vertical_history, after_vertical_history],
        })
        lane = lane_for(vertical_project, lane_id)
        return lane_id, lane, base_value(vertical_project)

    def workflow(self) -> None:
        require(self.client is not None, "workflow SDK is not connected")
        screen_w, screen_h, _ = map(int, self.xvfb_screen.split("x"))
        summary, before = self.snapshot()
        require(base_value(before) == 12000.0, f"demo Cutoff base value changed: {base_value(before)}")
        self.reset_transport()
        dial_name = self.focus_target()
        initial_read = self.dbg("read", objectName="device.automationWrite",
                                properties=["checked", "enabled", "hint"]).get("values", {})
        require(initial_read.get("checked") is False and "读取模式" in str(initial_read.get("hint", "")),
                f"automation Write did not default to Read/disarmed: {initial_read!r}")
        knob_range = self.knob_scalars(dial_name)
        range_values = [float(knob_range["modulationMinimum"]),
                        float(knob_range["modulationMaximum"])]
        require(all(math.isfinite(value) for value in range_values) and
                range_values[0] <= range_values[1] and
                "基础" in str(knob_range.get("rangeDetails", "")) and
                "调制范围" in str(knob_range.get("rangeDetails", "")),
                f"Cutoff knob did not expose the base and valid modulation range: {knob_range!r}")

        lane_id, lane, original_base = self.create_full_lane()
        summary_before, project_before = self.snapshot()
        original_points = lane_points(lane_for(project_before, lane_id))
        history_before = self.history_count()
        require(abs(original_points[0][0]) < 1e-8 and abs(original_points[-1][0] - LANE_END_QN) < 1e-8,
                f"test lane does not cover QN 0 through {LANE_END_QN}: {original_points!r}")
        require(base_value(project_before) == original_base == 12000.0,
                "creating or extending the test lane changed the base parameter")

        self.dbg("click", objectName="workspace.rack")
        self.wait_for("selected Cutoff knob restored", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName=dial_name)).get("visible") is True else None))
        read_control = self.dbg("read", objectName="device.automationWrite",
                                properties=["checked", "enabled", "hint"]).get("values", {})
        require(read_control.get("checked") is False,
                f"Write armed without an explicit GUI action: {read_control!r}")

        self.dbg("click", objectName="transport.play")
        playing = self.wait_for("real Play starts transport", lambda: (
            state if (state := self.transport()).get("playing") is True else None))
        arm_control = self.wait_for("lane allows Write while playing", lambda: (
            values if (values := self.dbg(
                "read", objectName="device.automationWrite",
                properties=["checked", "enabled", "hint"]).get("values", {})).get("enabled") is True else None))
        require(arm_control.get("checked") is False, f"Write was not initially disarmed: {arm_control!r}")
        self.dbg("click", objectName="device.automationWrite")
        armed = self.wait_for("explicit Write arm acknowledged", lambda: (
            values if (values := self.dbg(
                "read", objectName="device.automationWrite",
                properties=["checked", "enabled", "hint"]).get("values", {})).get("checked") is True else None))

        # Escape cancels a genuinely previewed knob gesture; neither lane nor revision/history may publish.
        dial = self.dbg("bounds", objectName=dial_name)
        cx, cy = float(dial["width"]) / 2, float(dial["height"]) / 2
        cancel_start_qn = float(self.transport().get("playheadQuarterNotes", 0.0))
        require(original_points[0][0] <= cancel_start_qn < original_points[-1][0],
                f"Escape gesture began outside the lane: QN {cancel_start_qn}, lane {original_points!r}")
        cancel_start_read = self.knob_scalars(dial_name)
        self.require_readback(cancel_start_read, original_base, "before Escape gesture")
        cancel_start_value = float(cancel_start_read["value"])
        self.dbg("mousePress", objectName=dial_name, x=cx, y=cy)
        self.wait_for("write gesture begins in playback", lambda: (
            state if (state := self.transport()).get("playing") is True else None))
        self.dbg("mouseMove", objectName=dial_name, x=cx, y=cy + 12.0)

        def cancel_previewed() -> dict[str, Any] | None:
            state = self.knob_scalars(dial_name)
            if (state.get("dragging") is True and state.get("automationWrite") is True and
                    abs(float(state["value"]) - cancel_start_value) > 1.0):
                return state
            return None

        cancel_preview = self.wait_for("knob shows the actual write preview", cancel_previewed)
        cancel_preview_value = float(cancel_preview["value"])
        self.dbg("key", objectName=dial_name, key="Escape")
        self.dbg("mouseRelease", objectName=dial_name, x=cx, y=cy + 12.0)

        def released_read() -> dict[str, Any] | None:
            state = self.knob_scalars(dial_name)
            return state if state.get("dragging") is False and state.get("pending") is False else None

        cancel_readback = self.wait_for("Escape releases the preview to automation read", released_read)
        cancel_read_value = self.require_readback(cancel_readback, original_base, "after Escape")
        cancel_end_qn = float(self.transport().get("playheadQuarterNotes", cancel_start_qn))
        require(original_points[0][0] <= cancel_end_qn < original_points[-1][0],
                f"Escape readback occurred outside the lane: QN {cancel_end_qn}, lane {original_points!r}")
        cancel_summary, cancel_project = self.snapshot()
        cancel_history = self.history_count()
        require(cancel_summary.get("revision") == summary_before.get("revision"),
                "Escape published a project revision")
        require(cancel_history == history_before,
                f"Escape added history: {history_before} -> {cancel_history}")
        require(lane_points(lane_for(cancel_project, lane_id)) == original_points,
                "Escape published an automation segment")
        require(base_value(cancel_project) == original_base,
                "Escape changed the device base value")

        # One independent held mouse drag, with playback advancing between real knob moves.
        write_start = float(self.transport().get("playheadQuarterNotes", 0.0))
        require(self.transport().get("playing") is True, "transport stopped before completed write")
        require(original_points[0][0] <= write_start < original_points[-1][0],
                f"write started outside the lane: QN {write_start}, lane {original_points!r}")
        write_start_read = self.knob_scalars(dial_name)
        self.require_readback(write_start_read, original_base, "before completed gesture")
        last_value = float(write_start_read["value"])
        self.dbg("mousePress", objectName=dial_name, x=cx, y=cy)
        previews: list[float] = []
        move_qns: list[float] = []
        last_qn = write_start
        for delta in (8.0, 16.0, 24.0):
            self.dbg("mouseMove", objectName=dial_name, x=cx, y=cy + delta)

            def preview_changed() -> float | None:
                state = self.knob_scalars(dial_name)
                if state.get("dragging") is not True or state.get("automationWrite") is not True:
                    return None
                current = float(state["value"])
                return current if abs(current - last_value) > 1.0 else None

            value = self.wait_for("continuous drag changes the Cutoff preview", preview_changed)
            previews.append(value)
            moved = self.transport()
            move_qns.append(float(moved.get("playheadQuarterNotes", 0.0)))
            target_qn = move_qns[-1] + 0.45
            self.wait_for("playhead advances between recorded knob samples", lambda: (
                state if (state := self.transport()).get("playing") is True and
                float(state.get("playheadQuarterNotes", 0.0)) >= target_qn else None), timeout=6)
            last_qn = float(self.transport().get("playheadQuarterNotes", last_qn))
            last_value = value
        self.dbg("mouseRelease", objectName=dial_name, x=cx, y=cy + 24.0)
        write_end = float(self.transport().get("playheadQuarterNotes", last_qn))

        written_project = self.wait_for("completed knob gesture commits automation", lambda: (
            project if lane_points(lane_for((project := self.snapshot()[1]), lane_id)) != original_points
            else None))
        written_summary, written_project = self.snapshot()
        write_end = max(write_end, float(self.transport().get("playheadQuarterNotes", write_end)))
        require(write_end < original_points[-1][0],
                f"write ran beyond the lane endpoint: end QN {write_end}, lane end {original_points[-1][0]}")
        written_lane = lane_for(written_project, lane_id)
        written_points = lane_points(written_lane)
        require(base_value(written_project) == original_base,
                f"touch-write changed the original base value: {base_value(written_project)}")
        sample_points = [(at, value) for at, value in written_points
                         if write_start - 0.3 <= at <= write_end + 0.3]
        require(len(sample_points) >= 3 and len({round(at, 6) for at, _ in sample_points}) >= 3 and
                len({round(value, 3) for _, value in sample_points}) >= 2,
                f"write did not persist time-varying samples in the played interval: {sample_points!r}")
        history_after = self.history_count()
        require(written_summary.get("revision") != summary_before.get("revision"),
                "completed drag did not publish a new project revision")
        require(history_after == history_before + 1,
                f"one completed drag must add one history entry: {history_before} -> {history_after}")

        self.dbg("click", objectName="transport.stop")
        stopped = self.wait_for("transport stopped after recording", lambda: (
            state if (state := self.transport()).get("playing") is False else None))
        disarmed = self.wait_for("stopping returns the target to Read", lambda: (
            values if (values := self.dbg(
                "read", objectName="device.automationWrite", properties=["checked"]
            ).get("values", {})).get("checked") is False else None))
        shot = self.capture("automation-write-committed")
        qhd = screen_w >= 2560 and screen_h >= 1440
        self.record("touch_write_cancel_record_undo", {
            "target": TARGET, "lane_id": lane_id, "lane_span_qn": [original_points[0][0], original_points[-1][0]],
            "knob_range_details": knob_range.get("rangeDetails"),
            "knob_modulation_range": range_values,
            "initial_read_disarmed": True, "read_hint": initial_read.get("hint"),
            "read_after_lane_before_play": read_control, "play_started": bool(playing.get("playing")),
            "explicit_arm_checked": bool(armed.get("checked")),
            "escape_preview_value": cancel_preview_value,
            "escape_pre_gesture_read_value": cancel_start_value,
            "escape_after_dial_value": float(cancel_readback["value"]),
            "escape_after_automation_value": cancel_read_value,
            "escape_readback_delta_hz": abs(float(cancel_readback["value"]) - cancel_read_value),
            "escape_readback_inside_supported_span": True,
            "escape_playhead_qn": [cancel_start_qn, cancel_end_qn],
            "escape_revision_unchanged": True,
            "escape_history_count": cancel_history, "write_playhead_qn": [write_start, write_end],
            "write_preview_values": previews, "move_playhead_qn": move_qns,
            "written_sample_points": [{"at_qn": at, "value": value} for at, value in sample_points],
            "base_value_before_and_after": [original_base, base_value(written_project)],
            "history_count_before_and_after_write": [history_before, history_after],
            "transport_stopped": not bool(stopped.get("playing")),
            "write_disarmed_on_stop": disarmed.get("checked") is False,
            "screen": self.xvfb_screen, "qhd": qhd,
            "screenshot": {"file": shot.get("file"), "bytes": shot.get("bytes")},
        })

        undo = self.wait_for("Undo button enabled for the completed write", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="edit.undo")).get("enabled") is True else None))
        require(undo.get("visible") is True, f"Undo button is not visible: {undo!r}")
        self.dbg("click", objectName="edit.undo")
        undone_project = self.wait_for("Undo restores the pre-write lane and base", lambda: (
            project if lane_points(lane_for((project := self.snapshot()[1]), lane_id)) == original_points and
            base_value(project) == original_base else None))
        undo_summary, _ = self.snapshot()
        self.record("touch_write_undo_restores_original", {
            "undo_clicked_in_gui": True, "base_value_restored": base_value(undone_project),
            "lane_points_restored": len(lane_points(lane_for(undone_project, lane_id))),
            "revision_after_undo": undo_summary.get("revision"),
            "completed_write_revision": written_summary.get("revision"),
        })

        self.dbg("click", objectName="workspace.mix")
        fader_name = "mixer.faderSlider:" + TRACK
        fader_bounds = self.wait_for("Mixer chord-bus fader becomes visible", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName=fader_name)).get("visible") is True
            and bounds.get("enabled") is True else None))
        mixer_before_summary, mixer_before_project = self.snapshot()
        mixer_track = track_for(mixer_before_project, TRACK)
        require(mixer_track is not None, f"mixer target track disappeared: {TRACK}")
        fader_before = float(mixer_track.get("fader_db", 0.0))
        slider_height = float(fader_bounds["height"])
        start_y = round((12.0 - fader_before) / 72.0 * (slider_height - 12.0)) + 6.0
        direction = 1.0 if fader_before <= -45.0 else -1.0
        end_y = max(6.0, min(slider_height - 6.0, start_y + direction * 10.0))
        require(abs(end_y - start_y) > 1.0,
                f"Mixer fader has insufficient travel for a real drag: {fader_bounds!r}")
        fader_expected = round(10.0 * max(-60.0, min(12.0,
            fader_before + (start_y - end_y) * 72.0 / max(slider_height, 120.0)))) / 10.0
        mixer_history_before = self.history_count()
        fader_start = {"objectName": fader_name, "x": 26.0, "y": start_y}
        fader_end = {"objectName": fader_name, "x": 26.0, "y": end_y}
        pressed = self.dbg("mousePress", **fader_start)
        moved_before_key = self.dbg("mouseMove", objectName=fader_name, x=26.0, y=start_y + 2.0)
        dragging_state = self.dbg("read", objectName=fader_name, properties=["dragging"]).get("values", {})
        require(dragging_state.get("dragging") is True,
                f"Mixer fader did not retain ownership during a held drag: {dragging_state!r}")
        arrow = self.dbg("key", objectName=fader_name, key="Up")
        moved_after_key = self.dbg("mouseMove", **fader_end)
        released = self.dbg("mouseRelease", **fader_end)
        fader_drag = {
            "pressed": pressed, "moved_before_key": moved_before_key,
            "arrow_during_drag": arrow, "moved_after_key": moved_after_key,
            "released": released,
        }
        def mixer_fader_committed() -> dict[str, Any] | None:
            project = self.snapshot()[1]
            track = track_for(project, TRACK)
            return project if track and abs(float(track.get("fader_db", fader_before)) -
                                            fader_expected) <= 0.11 else None
        mixer_after_project = self.wait_for("Mixer fader CAS gesture commits", mixer_fader_committed)
        fader_after = float(track_for(mixer_after_project, TRACK)["fader_db"])
        mixer_after_summary = self.snapshot()[0]
        mixer_history_after = self.history_count()
        require(mixer_after_summary.get("revision") != mixer_before_summary.get("revision") and
                mixer_history_after == mixer_history_before + 1,
                f"one Mixer fader drag must publish one lease-protected history entry: "
                f"{mixer_history_before} -> {mixer_history_after}")
        self.record("mixer_fader_drag_cas", {
            "track_id": TRACK, "fader_db_before": fader_before,
            "fader_db_after": fader_after,
            "revision_before": mixer_before_summary.get("revision"),
            "revision_after": mixer_after_summary.get("revision"),
            "history_count_before_after": [mixer_history_before, mixer_history_after],
            "drag": fader_drag,
        })
        self.wait_for("Mixer fader Undo becomes available", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="edit.undo")).get("enabled") is True else None))
        self.dbg("click", objectName="edit.undo")
        def mixer_fader_undone() -> dict[str, Any] | None:
            project = self.snapshot()[1]
            track = track_for(project, TRACK)
            return project if track and abs(float(track.get("fader_db", float("nan"))) -
                                            fader_before) <= 1e-8 else None
        mixer_undone_project = self.wait_for("Mixer fader Undo restores base gain", mixer_fader_undone)
        require(abs(float(track_for(mixer_undone_project, TRACK)["fader_db"]) - fader_before) <= 1e-8,
                f"Undo failed to restore the original Mixer fader: {mixer_undone_project!r}")


def main() -> int:
    harness = TouchWriteHarness()
    outcome = 0
    try:
        harness.start_desktop()
        harness.workflow()
        harness.evidence["status"] = "passed"
    except Exception as error:
        harness.evidence["status"] = "failed"
        harness.evidence["failure"] = {"message": str(error), "traceback": traceback.format_exc()}
        outcome = 1
        if harness.proc is not None and harness.proc.poll() is None and harness.bridge is not None:
            try:
                harness.capture("touch-write-failure")
            except Exception as capture_error:
                harness.evidence.setdefault("evidence_gaps", []).append(
                    {"item": "failure screenshot", "reason": str(capture_error)})
    finally:
        harness.close()
    if harness.evidence.get("cleanup_errors"):
        outcome = 1
    print(f"Workflow status: {harness.evidence['status']}")
    print(f"Evidence: {harness.evidence_path}")
    print(f"Desktop log: {harness.log_path}")
    return outcome


if __name__ == "__main__":
    raise SystemExit(main())
