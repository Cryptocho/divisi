#!/usr/bin/env python3
"""Isolated real-GUI arrangement clip drag/Undo/Escape regression workflow."""
from __future__ import annotations

import math
import traceback
from typing import Any

from acceptance import Harness, qn, require


def read_clip(harness: Harness, clip_id: str) -> tuple[dict[str, Any], dict[str, Any]]:
    client = harness.client
    require(client is not None, "SDK client is unavailable")
    project = harness.sdk_project(client, branch="main")
    clip = next((item for item in project.get("clips", []) if item.get("id") == clip_id), None)
    require(clip is not None, f"SDK project lost arrangement clip {clip_id}")
    return project, clip


def revision(harness: Harness) -> str:
    client = harness.client
    require(client is not None, "SDK client is unavailable")
    return str(harness.sdk_summary(client, branch="main").get("revision", ""))


def history_count(harness: Harness) -> int:
    client = harness.client
    require(client is not None, "SDK client is unavailable")
    return len(client.history(branch="main", limit=1000).get("revisions", []))


def locate_clip(harness: Harness, clip_id: str) -> dict[str, Any]:
    client = harness.client
    require(client is not None, "SDK client is unavailable")
    project = harness.sdk_project(client, branch="main")
    clip = next((item for item in project.get("clips", []) if item.get("id") == clip_id), None)
    require(clip is not None, f"SDK project lost arrangement clip {clip_id}")
    timeline = harness.dbg("bounds", objectName="timeline.arrange")
    require(timeline.get("visible") is True, f"arrangement canvas is not visible: {timeline!r}")
    bounds = timeline.get("bounds", {})
    view = harness.dbg(
        "read", objectName="timeline.arrange",
        properties=["visibleStartQuarterNotes", "pixelsPerQuarter", "rowHeight",
                    "headerHeight", "scrollY", "snapQuarterNotes"],
    ).get("values", {})
    tracks = sorted(project.get("tracks", []), key=lambda item: (item.get("order", 0), item.get("id", "")))
    track_index = next((index for index, item in enumerate(tracks)
                        if item.get("id") == clip.get("track_id")), None)
    require(track_index is not None, f"clip track is absent from SDK project: {clip!r}")
    pixels_per_qn = float(view.get("pixelsPerQuarter", 0))
    require(pixels_per_qn > 0, f"invalid arrangement scale: {view!r}")
    start = qn(clip.get("start"))
    length = qn(clip.get("length"))
    visible_start = float(view.get("visibleStartQuarterNotes", 0))
    x_start = (start - visible_start) * pixels_per_qn
    x_end = (start + length - visible_start) * pixels_per_qn
    x_center = (x_start + x_end) / 2
    y = (float(view.get("headerHeight", 0)) + track_index * float(view.get("rowHeight", 0)) -
         float(view.get("scrollY", 0)) + float(view.get("rowHeight", 0)) / 2)
    snap = float(view.get("snapQuarterNotes", 0))
    delta = snap * max(1, math.ceil(1.0 / snap)) if snap > 0 else 1.0
    resize_press_qn = visible_start + (x_end - 2) / pixels_per_qn
    resize_target_qn = visible_start + (x_end + delta * pixels_per_qn) / pixels_per_qn
    if snap > 0:
        resize_press_qn = math.floor(resize_press_qn / snap + 0.5) * snap
        resize_target_qn = math.floor(resize_target_qn / snap + 0.5) * snap
    resize_expected_length = max(snap if snap > 0 else 0.0625,
                                 length + resize_target_qn - resize_press_qn)
    move_delta = delta if x_center + delta * pixels_per_qn < float(bounds.get("width", 0)) - 4 else -delta
    require(x_end - x_start > 16 and 4 < x_center < float(bounds.get("width", 0)) - 4 and
            x_end + delta * pixels_per_qn < float(bounds.get("width", 0)) - 4 and
            start + move_delta >= 0 and
            x_center + move_delta * pixels_per_qn > 4 and
            x_center + move_delta * pixels_per_qn < float(bounds.get("width", 0)) - 4 and
            0 < y < float(bounds.get("height", 0)),
            f"MIDI clip does not fit move/resize in the visible arrangement: "
            f"clip={clip!r}, view={view!r}, bounds={bounds!r}, points={(x_center, x_end, y)!r}")
    return {
        "clip": clip, "bounds": bounds, "view": view,
        "move_from": {"objectName": "timeline.arrange", "x": x_center, "y": y},
        "move_to": {"objectName": "timeline.arrange",
                    "x": x_center + move_delta * pixels_per_qn, "y": y},
        "move_delta_qn": move_delta,
        "resize_from": {"objectName": "timeline.arrange", "x": x_end - 2, "y": y},
        "resize_to": {"objectName": "timeline.arrange",
                      "x": x_end + delta * pixels_per_qn, "y": y},
        "resize_delta_qn": delta,
        "resize_expected_length": resize_expected_length,
    }


def zoom_out_to_fit_clip(harness: Harness) -> list[dict[str, Any]]:
    history_before = history_count(harness)
    clicks: list[dict[str, Any]] = []
    for _ in range(12):
        timeline = harness.dbg("bounds", objectName="timeline.arrange")
        view = harness.dbg(
            "read", objectName="timeline.arrange",
            properties=["pixelsPerQuarter"],
        ).get("values", {})
        pixels_per_qn = float(view.get("pixelsPerQuarter", 0))
        width = float(timeline.get("bounds", {}).get("width", 0))
        if pixels_per_qn > 0 and width / pixels_per_qn >= 136:
            break

        studio = harness.dbg("bounds", objectName="workspace.studio").get("bounds", {})
        surface = harness.dbg("bounds", objectName="surface").get("bounds", {})
        scale = float(harness.dbg("read", objectName="surface", properties=["textScale"])
                      .get("values", {}).get("textScale", 1))
        desk_width = float(surface.get("width", 0)) / scale
        gap = (1 if desk_width < 840 else 3) * scale
        cursor = float(studio.get("x", 0)) + float(studio.get("width", 0))
        for item_width in (1, 33, 33, 33, 54, 1, 33, 33, 1):
            cursor += gap + item_width * scale
        zoom_x = cursor + gap + 16.5 * scale
        zoom_y = float(studio.get("y", 0)) + float(studio.get("height", 0)) / 2
        point = {
            "x": (zoom_x - float(surface.get("x", 0))) / scale,
            "y": (zoom_y - float(surface.get("y", 0))) / scale,
        }
        previous_scale = pixels_per_qn
        harness.dbg("click", objectName="surface", **point)
        harness.wait_for(
            "actual timeline zoom-out button click",
            lambda: float(harness.dbg(
                "read", objectName="timeline.arrange", properties=["pixelsPerQuarter"]
            ).get("values", {}).get("pixelsPerQuarter", previous_scale)) < previous_scale,
            timeout=3,
        )
        clicks.append(point)
    require(history_count(harness) == history_before,
            "actual timeline zoom-out clicks unexpectedly committed project edits")
    view = harness.dbg(
        "read", objectName="timeline.arrange",
        properties=["pixelsPerQuarter"],
    ).get("values", {})
    timeline = harness.dbg("bounds", objectName="timeline.arrange").get("bounds", {})
    require(float(timeline.get("width", 0)) / float(view.get("pixelsPerQuarter", 0)) >= 136,
            f"actual zoom-out controls did not fit a 128-QN clip: {view!r}, {timeline!r}")
    harness.record("gui_zoom_out_for_arrangement_clip", {
        "clicks": clicks, "pixels_per_quarter": view.get("pixelsPerQuarter"),
        "history_unchanged": history_count(harness) == history_before,
    })
    return clicks


def choose_clip(harness: Harness) -> str:
    client = harness.client
    require(client is not None, "SDK client is unavailable")
    project = harness.sdk_project(client, branch="main")
    errors: list[str] = []
    for clip in project.get("clips", []):
        if not clip.get("pattern_id") or clip.get("asset_id"):
            continue
        clip_id = str(clip.get("id", ""))
        try:
            points = locate_clip(harness, clip_id)
            select_clip(harness, clip_id, points["move_from"], timeout=1.5)
            return clip_id
        except (AssertionError, TimeoutError) as error:
            errors.append(str(error))
    raise AssertionError(f"no visible MIDI clip is reachable in the arrangement: {errors[:3]!r}")


def select_clip(harness: Harness, clip_id: str, point: dict[str, Any],
                *, timeout: float = 15) -> None:
    harness.dbg("click", **point)
    harness.wait_for(
        f"actual arrangement click selects {clip_id}",
        lambda: clip_id in harness.dbg(
            "read", objectName="timeline.arrange", properties=["selectedIds"]
        ).get("values", {}).get("selectedIds", []),
        timeout=timeout,
    )


def wait_clip_value(harness: Harness, clip_id: str, key: str, expected: float) -> tuple[dict[str, Any], dict[str, Any]]:
    last: tuple[dict[str, Any], dict[str, Any]] | None = None

    def matches() -> bool:
        nonlocal last
        last = read_clip(harness, clip_id)
        return math.isclose(qn(last[1].get(key)), expected, abs_tol=1e-8)

    harness.wait_for(f"SDK clip {clip_id} {key}={expected:g}", matches)
    require(last is not None, "SDK clip readback was not captured")
    return last


def undo_and_check(harness: Harness, clip_id: str, key: str, expected: float,
                   committed_revision: str) -> str:
    button = harness.dbg("bounds", objectName="edit.undo")
    require(button.get("enabled") is True, f"Undo is not enabled after GUI drag: {button!r}")
    harness.dbg("click", objectName="edit.undo")
    _, clip = wait_clip_value(harness, clip_id, key, expected)
    undone_revision = revision(harness)
    require(undone_revision and undone_revision != committed_revision,
            f"GUI Undo did not create a new revision: {committed_revision!r} -> {undone_revision!r}")
    harness.wait_for(
        "GUI reflects Undo revision",
        lambda: harness.stats().get("project", {}).get("revisionId") == undone_revision,
    )
    return undone_revision


def run(harness: Harness) -> None:
    require(harness.client is not None, "SDK client did not start")
    if harness.transport().get("playing"):
        harness.dbg("click", objectName="transport.stop")
        harness.wait_for("transport stopped before arrangement gesture", lambda: not harness.transport().get("playing"))
    harness.dbg("click", objectName="workspace.arrange")
    harness.wait_for("arrangement canvas visible", lambda: (
        item if (item := harness.dbg("bounds", objectName="timeline.arrange")).get("visible") is True else None))
    zoom_out_to_fit_clip(harness)

    clip_id = choose_clip(harness)
    _, before_clip = read_clip(harness, clip_id)
    before_start = qn(before_clip.get("start"))
    before_length = qn(before_clip.get("length"))
    initial_revision = revision(harness)
    initial_history = history_count(harness)

    move = locate_clip(harness, clip_id)
    select_clip(harness, clip_id, move["move_from"])
    move_before = revision(harness)
    harness.real_drag(move["move_from"], move["move_to"], steps=8)
    moved_start = before_start + float(move["move_delta_qn"])
    _, moved_clip = wait_clip_value(harness, clip_id, "start", moved_start)
    moved_revision = revision(harness)
    require(moved_revision != move_before, "real arrangement move drag did not commit a revision")
    require(history_count(harness) == initial_history + 1,
            "one clip move drag must create exactly one history record")
    harness.record("gui_clip_move", {
        "clip_id": clip_id, "start_before_qn": before_start,
        "start_after_qn": qn(moved_clip.get("start")), "revision_before": move_before,
        "revision_after": moved_revision, "drag": move,
    })
    move_undo_revision = undo_and_check(harness, clip_id, "start", before_start, moved_revision)

    resize = locate_clip(harness, clip_id)
    select_clip(harness, clip_id, resize["move_from"])
    resize_before = revision(harness)
    resize_to = float(resize["resize_expected_length"])
    harness.real_drag(resize["resize_from"], resize["resize_to"], steps=8)
    _, resized_clip = wait_clip_value(harness, clip_id, "length", resize_to)
    resized_revision = revision(harness)
    require(resized_revision != resize_before, "real arrangement resize drag did not commit a revision")
    harness.record("gui_clip_resize", {
        "clip_id": clip_id, "length_before_qn": before_length,
        "length_after_qn": qn(resized_clip.get("length")), "revision_before": resize_before,
        "revision_after": resized_revision, "drag": resize,
    })
    resize_undo_revision = undo_and_check(harness, clip_id, "length", before_length, resized_revision)

    cancel = locate_clip(harness, clip_id)
    select_clip(harness, clip_id, cancel["move_from"])
    cancel_history = history_count(harness)
    cancel_revision = revision(harness)
    start = {**cancel["move_from"], "objectName": "timelineCanvas"}
    end = {**cancel["move_to"], "objectName": "timelineCanvas"}
    harness.dbg("mousePress", **start)
    harness.dbg("mouseMove", **end)
    harness.dbg("key", objectName="timelineCanvas", key="Escape")
    harness.dbg("mouseRelease", **end)
    _, after_escape_clip = read_clip(harness, clip_id)
    after_escape_revision = revision(harness)
    require(after_escape_revision == cancel_revision,
            f"Escape created a revision during clip drag: {cancel_revision!r} -> {after_escape_revision!r}")
    require(math.isclose(qn(after_escape_clip.get("start")), before_start, abs_tol=1e-8),
            f"Escape changed clip start: {after_escape_clip!r}")
    require(history_count(harness) == cancel_history,
            "Escape created a history entry despite leaving the revision unchanged")
    harness.record("gui_clip_escape_cancel", {
        "clip_id": clip_id, "revision_before": cancel_revision,
        "revision_after": after_escape_revision, "start_after_qn": qn(after_escape_clip.get("start")),
        "drag": cancel,
    })

    future = locate_clip(harness, clip_id)
    select_clip(harness, clip_id, future["move_from"])
    future_before = revision(harness)
    future_start = before_start + float(future["move_delta_qn"])
    harness.real_drag(future["move_from"], future["move_to"], steps=8)
    _, future_clip = wait_clip_value(harness, clip_id, "start", future_start)
    future_revision = revision(harness)
    require(future_revision != future_before,
            "a future GUI clip edit failed after Escape; the cancelled gesture may have retained ownership")
    future_undo_revision = undo_and_check(harness, clip_id, "start", before_start, future_revision)
    harness.record("gui_clip_edit_after_escape", {
        "clip_id": clip_id, "start_after_qn": qn(future_clip.get("start")),
        "revision_after": future_revision, "revision_after_undo": future_undo_revision,
        "escape_revision_unchanged": cancel_revision == after_escape_revision,
        "previous_undo_revision": move_undo_revision,
        "resize_undo_revision": resize_undo_revision,
    })
    require(revision(harness) != initial_revision,
            "GUI move/resize Undo history did not retain immutable revisions")


def main() -> int:
    harness = Harness()
    harness.evidence["harness"] = "tests/workflow/timeline_drag.py"
    status = 0
    try:
        harness.start_desktop()
        run(harness)
        harness.evidence["status"] = "passed"
    except Exception as error:
        harness.evidence["status"] = "failed"
        harness.evidence["failure"] = {"message": str(error), "traceback": traceback.format_exc()}
        status = 1
    finally:
        harness.close()
    print(f"Timeline drag workflow: {harness.evidence['status']}")
    print(f"Evidence: {harness.evidence_path}")
    print(f"Desktop log: {harness.log_path}")
    return status


if __name__ == "__main__":
    raise SystemExit(main())
