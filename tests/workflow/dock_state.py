#!/usr/bin/env python3
"""Xvfb regressions for retained production and access dock context.

Uses the integrated desktop, its private services, and real DebugBridge QtTest
input. Reads only scalar QML state; it never reads access credentials or takes
screenshots.
"""
from __future__ import annotations

import math
import struct
import sys
import wave
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/workflow"))
from acceptance import Harness, require  # noqa: E402


def read(harness: Harness, object_name: str, *properties: str) -> dict[str, Any]:
    response = harness.dbg("read", objectName=object_name, properties=list(properties))
    return response.get("values", {})


def click(harness: Harness, object_name: str, *, x: float | None = None,
          y: float | None = None) -> dict[str, Any]:
    def ready() -> dict[str, Any] | None:
        item = harness.dbg("bounds", objectName=object_name)
        return item if item.get("visible") is True and item.get("enabled") is True else None

    bounds = harness.wait_for(f"visible enabled control {object_name}", ready, timeout=20)
    local: dict[str, float] = {}
    if x is not None and y is not None:
        local = {"x": x, "y": y}
    return harness.dbg("click", objectName=object_name, **local)


def visible(harness: Harness, object_name: str) -> dict[str, Any]:
    return harness.wait_for(
        f"visible item {object_name}",
        lambda: (item if (item := harness.dbg("bounds", objectName=object_name)).get("visible")
                 is True else None),
        timeout=30,
    )


def switch_dock(harness: Harness, editor: str, panel_object: str) -> None:
    click(harness, "dock." + editor)
    visible(harness, panel_object)


def set_entry(harness: Harness, object_name: str, value: str) -> None:
    click_bounds = harness.wait_for(
        f"editable field {object_name}",
        lambda: (item if (item := harness.dbg("bounds", objectName=object_name)).get("visible")
                 is True and item.get("enabled") is True else None),
        timeout=20,
    )
    harness.dbg("doubleClick", objectName=object_name)
    harness.wait_for(
        f"field {object_name} enters edit mode",
        lambda: read(harness, object_name, "editing").get("editing") is True,
        timeout=5,
    )
    input_name = object_name + ".input"
    harness.dbg("key", objectName=input_name, key="A", modifiers=["ctrl"])
    harness.dbg("key", objectName=input_name, text=value)
    harness.dbg("key", objectName=input_name, key="Return")
    require(click_bounds.get("visible") is True, f"field disappeared before edit: {object_name}")


def create_wave_fixture(path: Path) -> None:
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    rate, frames = 48_000, 8_192
    with wave.open(str(path), "wb") as output:
        output.setnchannels(2)
        output.setsampwidth(2)
        output.setframerate(rate)
        samples = bytearray()
        for frame in range(frames):
            phase = 2.0 * math.pi * 440.0 * frame / rate
            value = int(6000 * math.sin(phase))
            samples.extend(struct.pack("<hh", value, value))
        output.writeframes(samples)
    path.chmod(0o600)


def import_audio_clip(harness: Harness, path: Path) -> dict[str, Any]:
    require(harness.client is not None, "the private workflow SDK client is not connected")
    browser = read(harness, "sidebar.browser", "checked").get("checked")
    if browser is not True:
        click(harness, "sidebar.browser")
    click(harness, "source.import")
    visible(harness, "source.path")
    harness.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
    harness.dbg("key", objectName="source.path", text=str(path.resolve()))
    before = harness.sdk_project(harness.client, branch="main")
    old_ids = {str(clip.get("id")) for clip in before.get("clips", [])}
    click(harness, "source.submit")

    def imported() -> dict[str, Any] | None:
        project = harness.sdk_project(harness.client, branch="main")
        new_clips = [clip for clip in project.get("clips", [])
                     if str(clip.get("id")) not in old_ids and clip.get("asset_id")]
        return {"project": project, "clip": new_clips[-1]} if new_clips else None

    result = harness.wait_for("real UI audio import is committed", imported, timeout=45)
    audio_bounds = visible(harness, "editor.audio")
    audio_state = harness.wait_for(
        "AudioEditor has the imported source",
        lambda: (state if (state := read(harness, "editor.audio", "validSource", "assetId",
                                         "totalFrames", "regionStartFrame", "regionEndFrame"))
                 .get("validSource") is True else None),
        timeout=20,
    )
    require(int(audio_state["totalFrames"]) == 8_192,
            f"AudioEditor loaded unexpected fixture extent: {audio_state!r}")
    return {"project": result["project"], "clip": result["clip"],
            "audio": audio_state, "bounds": audio_bounds.get("bounds")}


def run(harness: Harness) -> dict[str, Any]:
    # Routing's pending destination choice must survive destruction-prone dock changes.
    switch_dock(harness, "routing", "routingPanel")
    routing_before = read(harness, "routingPanel", "newSendTargetId")
    initial_target = str(routing_before.get("newSendTargetId", ""))
    require(initial_target, f"routing panel did not initialize a valid send target: {routing_before!r}")
    route_bounds = visible(harness, "routing.sendTarget")
    require(route_bounds.get("height", 0) > 0, f"send target picker has no size: {route_bounds!r}")
    click(harness, "routing.sendTarget")
    # RoutePicker's menu is a real popup immediately below its named picker;
    # selecting the second real option avoids a synthetic QML state write.
    second_row_y = float(route_bounds["height"]) + 50.0
    harness.dbg("click", objectName="routing.sendTarget",
                x=float(route_bounds["width"]) / 2.0, y=second_row_y)
    chosen_target = harness.wait_for(
        "a non-default real routing choice",
        lambda: (value if (value := str(read(harness, "routingPanel", "newSendTargetId")
                                         .get("newSendTargetId", ""))) and value != initial_target else None),
        timeout=5,
    )
    switch_dock(harness, "automation", "automationPanel")
    switch_dock(harness, "routing", "routingPanel")
    restored_target = read(harness, "routingPanel", "newSendTargetId").get("newSendTargetId")
    require(restored_target == chosen_target,
            f"routing choice changed across dock layouts: {chosen_target!r} -> {restored_target!r}")

    # Select a known real instrument before requiring live keyboard capture.
    click(harness, "track:demo.mid_saw")
    switch_dock(harness, "performance", "performance.panel")
    target_state = read(harness, "performance.panel", "selectedInstrument",
                        "canPlayKeyboard", "keyboardApiAvailable")
    require(target_state.get("selectedInstrument") is True and
            target_state.get("canPlayKeyboard") is True and
            target_state.get("keyboardApiAvailable") is True,
            f"private workflow lacks a playable instrument target: {target_state!r}")
    perf_before = read(harness, "performance.panel", "keyboardOctaveOffset", "keyboardRangeLabel")
    octave = harness.dbg("bounds", objectName="performance.keyboard.octave.up")
    require(octave.get("visible") is True and octave.get("enabled") is True,
            f"octave-up control is unavailable for the selected instrument: {octave!r}")
    click(harness, "performance.keyboard.octave.up")
    perf_chosen = read(harness, "performance.panel", "keyboardOctaveOffset", "keyboardRangeLabel")
    require(int(perf_chosen["keyboardOctaveOffset"]) == int(perf_before["keyboardOctaveOffset"]) + 1,
            f"octave action did not change the keyboard range: {perf_before!r} -> {perf_chosen!r}")
    keyboard = read(harness, "performance.keyboard", "captureEnabled", "keyboardActive")
    require(keyboard.get("captureEnabled") is False,
            f"computer-keyboard capture was unexpectedly active before the test: {keyboard!r}")
    click(harness, "performance.keyboard.capture")
    keyboard_active = read(harness, "performance.keyboard", "captureEnabled")
    require(keyboard_active.get("captureEnabled") is True,
            f"computer-keyboard capture did not activate through the real UI: {keyboard_active!r}")
    switch_dock(harness, "automation", "automationPanel")
    hidden_keyboard = read(harness, "performance.keyboard", "captureEnabled", "keyboardActive")
    require(hidden_keyboard.get("captureEnabled") is False and hidden_keyboard.get("keyboardActive") is False,
            f"hidden performance dock retained keyboard capture: {hidden_keyboard!r}")
    switch_dock(harness, "performance", "performance.panel")
    perf_restored = read(harness, "performance.panel", "keyboardOctaveOffset", "keyboardRangeLabel")
    require(perf_restored == perf_chosen,
            f"performance octave/display state did not survive layout changes: {perf_chosen!r} -> {perf_restored!r}")
    switch_dock(harness, "automation", "automationPanel")

    # Export choices are user context, but a hidden pack confirmation is not.
    switch_dock(harness, "delivery", "delivery.panel")
    click(harness, "delivery.export.exportMidi")
    click(harness, "delivery.range.frames")
    delivery_chosen = read(harness, "delivery.panel", "exportMidi", "rangeMode", "tailMode")
    require(delivery_chosen.get("exportMidi") is True and delivery_chosen.get("rangeMode") == "frames",
            f"delivery controls did not accept real UI choices: {delivery_chosen!r}")
    switch_dock(harness, "routing", "routingPanel")
    switch_dock(harness, "delivery", "delivery.panel")
    delivery_restored = read(harness, "delivery.panel", "exportMidi", "rangeMode", "tailMode")
    require(delivery_restored == delivery_chosen,
            f"delivery selections did not survive layout changes: {delivery_chosen!r} -> {delivery_restored!r}")
    switch_dock(harness, "automation", "automationPanel")

    # Import a small private fixture through SourceActions and edit its selection
    # in the real AudioEditor; no project operation is committed by this test.
    fixture = harness.private / "dock-state.wav"
    create_wave_fixture(fixture)
    imported = import_audio_clip(harness, fixture)
    set_entry(harness, "audio.sourceStartFrame", "512")
    set_entry(harness, "audio.sourceEndFrame", "7000")
    set_entry(harness, "audio.songDownbeatQn", "4")
    click(harness, "audio.markDownbeat")
    wave_bounds = visible(harness, "audio.sourceWaveform")
    click(harness, "audio.sourceWaveform", x=float(wave_bounds["width"]) / 2.0,
          y=float(wave_bounds["height"]) / 2.0)
    audio_chosen = read(harness, "editor.audio", "regionStartFrame", "regionEndFrame",
                        "sourceDownbeatFrame", "songDownbeatQn")
    require(int(audio_chosen["regionStartFrame"]) == 512 and
            int(audio_chosen["regionEndFrame"]) == 7_000 and
            512 <= float(audio_chosen["sourceDownbeatFrame"]) < 7_000 and
            float(audio_chosen["songDownbeatQn"]) == 4.0,
            f"real AudioEditor selection/downbeat setup was not accepted: {audio_chosen!r}")
    switch_dock(harness, "automation", "automationPanel")
    switch_dock(harness, "audio", "editor.audio")
    audio_restored = read(harness, "editor.audio", "regionStartFrame", "regionEndFrame",
                          "sourceDownbeatFrame", "songDownbeatQn")
    require(audio_restored == audio_chosen,
            f"audio selection/downbeat did not survive layout changes: {audio_chosen!r} -> {audio_restored!r}")
    switch_dock(harness, "automation", "automationPanel")

    # Retain only the non-sensitive Access tab/draft; never read client identity,
    # destination paths, credentials, confirmation objects, or screenshots.
    switch_dock(harness, "access", "access.panel")
    click(harness, "access.create")
    draft_before = read(harness, "access.scope", "canWrite")
    require(draft_before.get("canWrite") is True,
            f"Access draft choice was not accepted: {draft_before!r}")
    click(harness, "access.help")
    access_tab = read(harness, "access.panel", "help", "showLog")
    require(access_tab.get("help") is True, f"Access help tab did not open: {access_tab!r}")
    switch_dock(harness, "compare", "compare.panel")
    switch_dock(harness, "access", "access.panel")
    access_restored = read(harness, "access.panel", "help", "showLog")
    draft_restored = read(harness, "access.scope", "canWrite")
    require(access_restored == access_tab and draft_restored.get("canWrite") is True,
            f"safe Access tab/draft did not survive layout changes: tab={access_tab!r}, "
            f"draft={draft_restored!r}, expected={draft_before!r}")

    return {
        "routing": {"before": initial_target, "chosen": chosen_target, "restored": restored_target},
        "performance": {"target": target_state, "chosen": perf_chosen, "restored": perf_restored,
                        "capture_activated": keyboard_active.get("captureEnabled"),
                        "hidden_keyboard": hidden_keyboard},
        "delivery": {"chosen": delivery_chosen, "restored": delivery_restored},
        "audio": {"clip_id": imported["clip"].get("id"),
                  "chosen": audio_chosen, "restored": audio_restored},
        "access": {"tab": access_restored, "safe_draft_flag": draft_restored.get("canWrite")},
    }


def main() -> int:
    harness = Harness()
    result: dict[str, Any] | None = None
    try:
        harness.start_desktop()
        result = run(harness)
        harness.evidence["status"] = "passed"
        harness.record("retained_dock_state_regression", result)
        print(f"dock-state regression passed; evidence: {harness.evidence_path}")
        return 0
    except BaseException as error:
        harness.evidence["status"] = "failed"
        harness.evidence["failure"] = str(error)
        harness.flush()
        raise
    finally:
        harness.close()


if __name__ == "__main__":
    raise SystemExit(main())
