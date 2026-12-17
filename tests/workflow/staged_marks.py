#!/usr/bin/env python3
"""Real QHD UI acceptance for staged note/automation marks and source labels.

Launch with the project's uv-managed Python: `uv run python tests/workflow/staged_marks.py`
Optional binary override: DIVISI_WORKFLOW_BINARY=/path/to/divisi
Evidence is written under DIVISI_TEST_OUTPUT_DIR/<run-id>/ (evidence.json, desktop.log,
plus staged/discarded screenshots). Requires the built desktop and acceptance.py's
private Xvfb/PipeWire dependencies. This uses a disposable demo in private XDG dirs.
"""
from __future__ import annotations

import os
import sys
import traceback
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW_DIR = Path(__file__).resolve().parent
if str(WORKFLOW_DIR) not in sys.path:
    sys.path.insert(0, str(WORKFLOW_DIR))
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))

from acceptance import Harness, qn, qn_json, require  # noqa: E402
from divisi.sdk import DivisiClient  # noqa: E402

PATTERN_ID = "demo.upper_saw.pattern"
TRACK_ID = "demo.upper_saw"
CLIP_ID = "demo.upper_saw.pattern.clip"
CURVE_TRACK_ID = "demo.chord_bus"
CURVE_DEVICE_ID = "demo.chord_bus.filter"
NEW_NOTE_ID = "workflow.staged_marks.new_note"
CURVE_ID = "workflow.staged_marks.cutoff"


def read_values(harness: Harness, object_name: str, properties: list[str]) -> dict[str, Any]:
    response = harness.dbg("read", objectName=object_name, properties=properties)
    values = response.get("values", {})
    require(isinstance(values, dict), f"DebugBridge read {object_name} returned no values: {response!r}")
    return values


def visible_enabled(harness: Harness, object_name: str) -> bool:
    try:
        bounds = harness.dbg("bounds", objectName=object_name)
        return bounds.get("visible") is True and bounds.get("enabled") is True
    except RuntimeError:
        return False
def pan_canvas_to_zero(harness: Harness, object_name: str) -> dict[str, Any]:
    """Pan left with a real middle-button gesture; never write QML viewport state."""
    values = read_values(harness, object_name, ["visibleStartQuarterNotes", "pixelsPerQuarter"])
    start = float(values.get("visibleStartQuarterNotes", 0.0))
    scale = float(values.get("pixelsPerQuarter", 0.0))
    bounds = harness.dbg("bounds", objectName=object_name).get("bounds", {})
    width, height = float(bounds.get("width", 0)), float(bounds.get("height", 0))
    require(scale > 0 and width > 200 and height > 80,
            f"{object_name} has no usable pan viewport: {values!r}, {bounds!r}")
    origin = {"objectName": object_name, "x": width * 0.2, "y": height * 0.5}
    destination = {"objectName": object_name, "x": width * 0.8, "y": height * 0.5}
    for _ in range(12):
        if start <= 0.25:
            break
        harness.dbg("drag", **{"from": origin, "to": destination, "button": "middle", "steps": 8})
        values = read_values(harness, object_name, ["visibleStartQuarterNotes", "pixelsPerQuarter"])
        start = float(values.get("visibleStartQuarterNotes", 0.0))
    require(start <= 0.25, f"real middle-button pan did not reach the first bar: {values!r}")
    return values


def target_address(lane: dict[str, Any]) -> str:
    target = lane.get("target", {})
    return f"{target.get('device_id', '')}/{target.get('key', '')}"


def run_workflow(harness: Harness, client: DivisiClient) -> None:
    base_summary = harness.sdk_summary(client, branch="main")
    base_revision = str(base_summary.get("revision", ""))
    require(base_revision, f"main summary omitted its revision: {base_summary!r}")
    base_project = harness.sdk_project(client, branch="main", revision=base_revision)
    base_history = client.history(branch="main", limit=1000).get("revisions", [])
    require(isinstance(base_history, list) and base_history,
            "could not snapshot main history before candidate work")

    pattern = next((item for item in base_project.get("patterns", []) if item.get("id") == PATTERN_ID), None)
    clip = next((item for item in base_project.get("clips", []) if item.get("id") == CLIP_ID), None)
    require(pattern is not None and clip is not None,
            f"disposable demo is missing its expected upper-saw pattern/clip: {PATTERN_ID}, {CLIP_ID}")
    moved_note = next((item for item in pattern.get("notes", [])
                       if item.get("id") == "demo.upper_saw.harmony_0_voice_1"), None)
    require(moved_note is not None, "demo pattern has no stable first-bar visible note to propose moving")
    before_start = qn(moved_note.get("start"))
    after_start = before_start + 1.0

    # Choose the automation target from the real public UI so the preview curve
    # is drawn in the same visible editor context that the acceptance captures.
    harness.dbg("click", objectName="workspace.arrange")
    harness.wait_for("chord-bus track is visible", lambda: visible_enabled(
        harness, f"track:{CURVE_TRACK_ID}"))
    harness.dbg("click", objectName=f"track:{CURVE_TRACK_ID}")
    pan_canvas_to_zero(harness, "timeline.arrange")
    harness.dbg("click", objectName="dock.rack")
    harness.wait_for("chord-bus filter device is selectable", lambda: visible_enabled(
        harness, f"chain.device:{CURVE_DEVICE_ID}"))
    harness.dbg("click", objectName=f"chain.device:{CURVE_DEVICE_ID}")
    harness.wait_for("automation editor tab is available", lambda: visible_enabled(
        harness, "dock.automation"))
    harness.dbg("click", objectName="dock.automation")
    harness.wait_for("automation panel is visible", lambda: harness.dbg(
        "bounds", objectName="automationPanel").get("visible") is True)
    panel_state = read_values(harness, "automationPanel", [
        "trackId", "deviceId", "newTargetAddress", "baseValue", "logarithmic",
        "visibleStartQuarterNotes", "stagedPreviewText",
    ])
    require(float(panel_state.get("visibleStartQuarterNotes", 1.0)) <= 0.25,
            f"automation curve viewport is not showing the first bars: {panel_state!r}")
    address = str(panel_state.get("newTargetAddress", ""))
    base_value = float(panel_state.get("baseValue", 0.0))
    require(address == f"{CURVE_DEVICE_ID}/cutoff",
            f"automation UI did not select the expected filter cutoff: {panel_state!r}")
    require(panel_state.get("trackId") == CURVE_TRACK_ID and
            panel_state.get("deviceId") == CURVE_DEVICE_ID,
            f"automation editor did not retain the selected chord-bus filter: {panel_state!r}")
    require(not any(target_address(item) == address for item in base_project.get("automation", [])),
            f"selected UI automation target already has a lane; refusing ambiguous overlay: {address}")
    # The selected public parameter is the demo filter's cutoff (Hz, 10–20 kHz);
    # take its safe scalar baseValue from QML rather than reading its JS targetSpec.
    unit, lower, upper = "Hz", 10.0, 20_000.0
    require(lower <= base_value <= upper,
            f"automation UI cutoff base value is outside its public range: {base_value}")
    curve_values = [max(lower, base_value * 0.75), min(upper, base_value * 1.25)]
    require(curve_values[0] != curve_values[1],
            f"selected target range cannot show a curve: {panel_state!r}")

    stamp = harness.run_id.replace("-", "")[-10:]
    branch_name = "marks-" + stamp
    branch_result = client.branch(
        branch_name, from_revision=base_revision,
        idempotency_key="workflow-staged-marks-branch-" + harness.run_id,
    )
    require(str(branch_result.get("head_revision", "")) == base_revision,
            f"candidate branch did not start at the main base: {branch_result!r}")
    operations = [
        {"op": "note.update", "pattern_id": PATTERN_ID, "note_id": moved_note["id"],
         "scope": "shared", "fields": {"start": qn_json(after_start)}},
        {"op": "note.add", "pattern_id": PATTERN_ID, "scope": "shared",
         "note": {"id": NEW_NOTE_ID, "start": qn_json(2), "length": {"numerator": 1, "denominator": 2},
                  "pitch": 90, "velocity": 0.78}},
        {"op": "automation.create", "automation": {
            "id": CURVE_ID, "target": address, "unit": unit, "interpolation": "linear",
            "points": [
                {"at": qn_json(0), "value": curve_values[0]},
                {"at": qn_json(8), "value": curve_values[1]},
            ],
        }},
    ]
    staged = client.edit(
        branch_name, base_revision, operations, label="提议音符与自动化预览标记",
        idempotency_key="workflow-staged-marks-edit-" + harness.run_id,
    )
    transaction_id = str(staged.get("transaction_id", ""))
    require(transaction_id, f"candidate edit returned no transaction: {staged!r}")
    committed = client.commit(
        branch_name, transaction_id, base_revision,
        idempotency_key="workflow-staged-marks-commit-" + harness.run_id,
    )
    candidate_revision = str(committed.get("revision", ""))
    require(candidate_revision, f"candidate commit returned no revision: {committed!r}")
    candidate_history = client.history(branch=branch_name, limit=1000).get("revisions", [])
    commit_row = next((row for row in candidate_history if row.get("revision") == candidate_revision), None)
    require(commit_row is not None, f"candidate history omitted committed revision {candidate_revision}")
    author = str(commit_row.get("author", ""))
    if not author:
        branch_rows = client.branches().get("branches", [])
        branch_row = next((row for row in branch_rows if row.get("name") == branch_name), {})
        author = str(branch_row.get("author", ""))
    require(author, f"candidate commit/branch omitted its author label: {commit_row!r}")

    candidate_project = harness.sdk_project(client, branch=branch_name, revision=candidate_revision)
    candidate_pattern = next(item for item in candidate_project["patterns"] if item.get("id") == PATTERN_ID)
    require(qn(next(item for item in candidate_pattern["notes"]
                    if item.get("id") == moved_note["id"]).get("start")) == after_start,
            "candidate revision did not move the intended note")
    require(any(item.get("id") == NEW_NOTE_ID for item in candidate_pattern.get("notes", [])),
            "candidate revision omitted the new proposed note")
    candidate_lane = next((item for item in candidate_project.get("automation", [])
                           if item.get("id") == CURVE_ID), None)
    require(candidate_lane is not None and target_address(candidate_lane) == address and
            len(candidate_lane.get("points", [])) == 2 and
            [qn(point.get("at")) for point in candidate_lane["points"]] == [0.0, 8.0],
            f"candidate revision omitted the intended two-point automation curve: {candidate_lane!r}")
    require(str(harness.sdk_summary(client, branch="main").get("revision", "")) == base_revision,
            "creating/committing the private candidate changed main's head")

    diff = client.diff(branch_name, base_revision, candidate_revision, limit=1000)
    changes = diff.get("changes", [])
    require(changes and all(isinstance(item.get("selector"), dict) for item in changes),
            f"candidate diff did not expose selectable public selectors: {diff!r}")
    harness.record("candidate_branch_committed_privately", {
        "branch": branch_name, "author": author, "base_revision": base_revision,
        "candidate_revision": candidate_revision, "transaction_id": transaction_id,
        "moved_note": {"id": moved_note["id"], "from_qn": before_start, "to_qn": after_start},
        "new_note_id": NEW_NOTE_ID, "automation_id": CURVE_ID, "automation_target": address,
        "automation_unit": unit, "automation_values": curve_values,
        "change_count": len(changes), "main_head_unchanged": True,
    })

    require(str(harness.stats().get("project", {}).get("branchName", "")) == "main" and
            str(harness.stats().get("project", {}).get("revisionId", "")) == base_revision,
            "desktop did not remain on the original main head before human staging")
    harness.open_collaboration()
    harness.select_branch_control(branch_name, action="compare")
    control_names = [harness.selector_object_name(item["selector"]) for item in changes]
    harness.wait_for("every candidate change is selectable in real collaboration UI", lambda: all(
        visible_enabled(harness, name) for name in control_names), timeout=30)
    for name in control_names:
        harness.dbg("click", objectName=name)
    harness.wait_for("all candidate changes can be added to the merge tray", lambda: visible_enabled(
        harness, "collaboration.stash"), timeout=15)
    harness.dbg("click", objectName="collaboration.stash")
    harness.wait_for("selected candidate is ready to preview", lambda: visible_enabled(
        harness, "collaboration.preview"), timeout=30)
    harness.capture("01-staged-merge-tray")
    harness.dbg("click", objectName="collaboration.preview")
    harness.wait_for("real UI staged merge transaction is ready", lambda: visible_enabled(
        harness, "collaboration.commit"), timeout=45)

    def preview_text(name: str) -> str:
        return str(read_values(harness, name, ["stagedPreviewText"]).get("stagedPreviewText", ""))

    expected_label = f"{branch_name} / {author}"
    harness.wait_for("piano-roll staged branch and author label", lambda: expected_label in
                     preview_text("timeline.piano"), timeout=30)
    harness.wait_for("automation staged branch and author label", lambda: expected_label in
                     preview_text("automationPanel"), timeout=30)
    harness.close_collaboration()
    harness.wait_for("automation editor tab is available after merge review", lambda: visible_enabled(
        harness, "dock.automation"), timeout=20)
    harness.dbg("click", objectName="dock.automation")
    harness.wait_for("automation editor shows the staged curve", lambda:
                     harness.dbg("bounds", objectName="automationPanel").get("visible") is True and
                     read_values(harness, "automationPanel", ["stagedLaneDiffers"])
                         .get("stagedLaneDiffers") is True, timeout=20)
    automation = read_values(harness, "automationPanel", [
        "trackId", "deviceId", "newTargetAddress", "previewTargetAddress",
        "stagedLaneDiffers", "stagedPreviewText", "visibleStartQuarterNotes",
    ])
    require(automation.get("trackId") == CURVE_TRACK_ID and
            automation.get("deviceId") == CURVE_DEVICE_ID and
            automation.get("newTargetAddress") == address and
            automation.get("previewTargetAddress") == address and
            automation.get("stagedLaneDiffers") is True,
            f"automation UI did not receive the staged outline curve for its selected target: {automation!r}")
    require(expected_label in str(automation.get("stagedPreviewText", "")),
            f"automation pending label lost its source/author: {automation!r}")
    require(float(automation.get("visibleStartQuarterNotes", 1.0)) <= 0.25,
            f"staged automation curve is outside the visible first bars: {automation!r}")
    harness.capture("02-staged-automation-outline")

    # Close only the review drawer; the real Studio staged preview remains active.
    harness.dbg("click", objectName="workspace.arrange")
    harness.wait_for("upper-saw track is visible", lambda: visible_enabled(harness, f"track:{TRACK_ID}"))
    harness.dbg("click", objectName=f"track:{TRACK_ID}")
    arrangement = read_values(harness, "timeline.arrange", [
        "visibleStartQuarterNotes", "pixelsPerQuarter", "rowHeight", "headerHeight", "scrollY",
    ])
    track_order = sorted(base_project.get("tracks", []), key=lambda item: (item.get("order", 0), item.get("id", "")))
    row_index = next(index for index, item in enumerate(track_order) if item.get("id") == TRACK_ID)
    clip_start = qn(clip.get("start"))
    clip_length = qn(clip.get("length"))
    pixels_per_quarter = float(arrangement.get("pixelsPerQuarter", 0))
    row_height = float(arrangement.get("rowHeight", 0))
    view_start = float(arrangement.get("visibleStartQuarterNotes", 0))
    require(pixels_per_quarter > 0 and row_height > 0,
            f"live arrangement supplied invalid coordinates: {arrangement!r}")
    click_qn = max(clip_start + 0.5, view_start + 4.0)
    click_qn = min(click_qn, clip_start + clip_length - 0.5)
    x = (click_qn - view_start) * pixels_per_quarter
    y = float(arrangement.get("headerHeight", 0)) + row_index * row_height - float(arrangement.get("scrollY", 0)) + row_height / 2
    arrange_bounds = harness.dbg("bounds", objectName="timeline.arrange").get("bounds", {})
    require(0 <= x < float(arrange_bounds.get("width", 0)) and
            0 <= y < float(arrange_bounds.get("height", 0)),
            f"source clip is outside the visible arrangement: x={x}, y={y}, bounds={arrange_bounds!r}")
    harness.dbg("doubleClick", objectName="timeline.arrange", x=x, y=y)
    harness.wait_for("intended upper-saw piano roll opened", lambda: harness.dbg(
        "bounds", objectName="pianoRollCanvas").get("visible") is True)
    piano = read_values(harness, "pianoRollCanvas", [
        "clipId", "stagedMergePreview", "visibleStartQuarterNotes", "pixelsPerQuarter",
    ])
    if piano.get("clipId") != CLIP_ID:
        harness.dbg("click", objectName="workspace.piano")
        piano = read_values(harness, "pianoRollCanvas", [
            "clipId", "stagedMergePreview", "visibleStartQuarterNotes", "pixelsPerQuarter",
        ])
    require(piano.get("clipId") == CLIP_ID, f"piano roll opened the wrong clip: {piano!r}")
    if float(piano.get("visibleStartQuarterNotes", 1.0)) > 0.25:
        pan_canvas_to_zero(harness, "pianoRollCanvas")
        piano = read_values(harness, "pianoRollCanvas", [
            "clipId", "stagedMergePreview", "visibleStartQuarterNotes", "pixelsPerQuarter",
        ])
    require(float(piano.get("visibleStartQuarterNotes", 1.0)) <= 0.25,
            f"piano roll did not show the first-bar proposal: {piano!r}")
    piano_preview = piano.get("stagedMergePreview", {})
    require(isinstance(piano_preview, dict) and piano_preview.get("valid") is True,
            f"piano canvas received no valid staged preview: {piano_preview!r}")
    preview_pattern = next((item for item in piano_preview.get("project", {}).get("patterns", [])
                            if item.get("id") == PATTERN_ID), None)
    require(preview_pattern is not None and
            qn(next(item for item in preview_pattern["notes"]
                    if item.get("id") == moved_note["id"]).get("start")) == after_start and
            any(item.get("id") == NEW_NOTE_ID for item in preview_pattern.get("notes", [])),
            "visible piano-roll canvas did not receive both proposed notes")
    require(expected_label in preview_text("timeline.piano"),
            f"piano-roll pending label lost its source/author: {preview_text('timeline.piano')!r}")
    harness.capture("03-staged-note-outlines")


    staged_head = str(harness.sdk_summary(client, branch="main").get("revision", ""))
    staged_project = harness.sdk_project(client, branch="main")
    require(staged_head == base_revision and staged_project == base_project,
            "staged preview changed main's committed head/project")
    require([row.get("revision") for row in client.history(branch="main", limit=1000).get("revisions", [])] ==
            [row.get("revision") for row in base_history],
            "staged preview added a committed main history record")
    harness.record("real_ui_staged_marks_visible", {
        "branch": branch_name, "author": author, "target_branch": "main",
        "target_head": staged_head, "piano_label": preview_text("timeline.piano"),
        "automation_label": automation.get("stagedPreviewText"),
        "moved_note_and_new_note_in_canvas_preview": True,
        "curve_id": candidate_lane.get("id"), "curve_point_count": len(candidate_lane["points"]),
        "screenshots": ["03-staged-note-outlines.png", "02-staged-automation-outline.png"],
    })

    # Discard through the real MergeTray control, then assert that both editor
    # projections lose the preview while the committed main project stays byte-for-byte equal.
    harness.open_collaboration()
    harness.wait_for("discard control available for staged preview", lambda: visible_enabled(
        harness, "collaboration.discard"), timeout=20)
    harness.dbg("click", objectName="collaboration.discard")
    harness.wait_for("discard cleared piano and automation labels", lambda:
                     not preview_text("timeline.piano") and not preview_text("automationPanel"), timeout=30)
    harness.wait_for("automation curve overlay cleared", lambda:
                     read_values(harness, "automationPanel", ["stagedLaneDiffers"]).get("stagedLaneDiffers") is False,
                     timeout=30)
    harness.close_collaboration()
    cleared_canvas = read_values(harness, "pianoRollCanvas", ["stagedMergePreview"])
    require(not cleared_canvas.get("stagedMergePreview"),
            f"piano canvas retained a ghost staged preview after discard: {cleared_canvas!r}")
    harness.capture("04-discarded-notes-no-ghost")

    final_summary = harness.sdk_summary(client, branch="main")
    final_project = harness.sdk_project(client, branch="main")
    final_history = client.history(branch="main", limit=1000).get("revisions", [])
    require(str(final_summary.get("revision", "")) == base_revision and final_project == base_project and
            [row.get("revision") for row in final_history] == [row.get("revision") for row in base_history],
            "discard left a ghost change or committed anything to main")
    require(not preview_text("timeline.piano"), "discard left the piano-roll source label visible")
    harness.record("discard_cleared_both_previews_without_commit", {
        "main_head_before": base_revision, "main_head_after": final_summary.get("revision"),
        "main_project_unchanged": True, "main_history_unchanged": True,
        "piano_preview_cleared": True, "automation_preview_cleared": True,
        "candidate_branch_remains_private_and_unmerged": branch_name,
        "discard_control": "collaboration.discard",
        "screenshots": ["04-discarded-notes-no-ghost.png"],
    })


def main() -> int:
    os.environ["DIVISI_WORKFLOW_XVFB_SCREEN"] = "2560x1440x24"
    harness = Harness()
    client: DivisiClient | None = None
    outcome = 0
    try:
        harness.evidence["harness"] = "tests/workflow/staged_marks.py"
        harness.start_desktop()
        client = DivisiClient(str(harness.gateway_socket), client_identity="Staged Marks Operator", timeout=90)
        client.connect()
        run_workflow(harness, client)
        harness.evidence["status"] = "passed"
    except Exception as error:
        harness.evidence["status"] = "failed"
        harness.evidence["failure"] = {"message": str(error), "traceback": traceback.format_exc()}
        outcome = 1
    finally:
        if client is not None:
            try:
                client.close()
            except Exception:
                pass
        harness.close()
    if harness.evidence.get("cleanup_errors"):
        outcome = 1
    print(f"Workflow status: {harness.evidence['status']}")
    print(f"Evidence: {harness.evidence_path}")
    print(f"Desktop log: {harness.log_path}")
    if outcome:
        print("Staged-mark acceptance failed; see evidence.json.", file=sys.stderr)
    return outcome


if __name__ == "__main__":
    raise SystemExit(main())
