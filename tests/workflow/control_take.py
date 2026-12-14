#!/usr/bin/env python3
"""QHD acceptance for a disconnected controller-only MIDI Take."""
from __future__ import annotations

import argparse
import os
import shlex
import sys
import time
import traceback
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

from production import (  # noqa: E402
    BINARY, MIDI_DURATION_MS, ProductionHarness, bounds, find_device,
    find_owner, is_disconnected_incomplete_take, observe_recorded_midi_controls,
    pattern_control_data, project_content_digest, project_counts, require, tree_nodes,
)

DEFAULT_SENDER = BINARY.with_name("divisi-midi-sender")


def run_control_take(harness: ProductionHarness) -> None:
    h = harness
    h.start_desktop()
    h.qhd_display_controls()
    _, demo, _ = h.snapshot("control-take-demo-before-new")
    h.confirm_new_project(str(demo.get("id", "")), evidence_prefix="control-take-new")
    _, synth = h.make_synth_track()
    h.start_midi_sender()
    selected_input = h.choose_private_midi_input()

    before_summary, before, _ = h.snapshot("control-take-before-record")
    require(before_summary.get("id") == before.get("id") and
            before_summary.get("revision") == before.get("revision_id"),
            "SDK snapshot and active project disagree before recording")
    require(all(not pattern.get("notes") and not pattern.get("midi_controls", [])
                for pattern in before.get("patterns", [])),
            "controller-only fixture must start with no MIDI events in existing Patterns")
    synth_id = str(find_device(before, "synth")["id"])
    require(synth_id == str(synth["id"]), "Synth device changed before controller-only capture")
    track = find_owner(before, synth_id)
    row_name = "track:" + str(track["id"])
    row = h.dbg("bounds", objectName=row_name)
    h.click(row_name, x=min(19.0, float(row["width"]) * 0.06), y=float(row["height"]) / 2)
    h.wait_for("Synth track selected", lambda: (
        value if (value := h.read(row_name, "current")).get("current") is True else None))
    if h.read("performance.panel", "selectedArmed").get("selectedArmed") is not True:
        h.click("performance.arm")
        h.wait_for("Synth armed", lambda: (
            value if (value := h.read("performance.panel", "selectedArmed"))
            .get("selectedArmed") is True else None))
    if h.read("performance.panel", "midiMonitoring").get("midiMonitoring") is not True:
        h.click("performance.monitor")
        h.wait_for("MIDI monitoring enabled", lambda: (
            value if (value := h.read("performance.panel", "midiMonitoring"))
            .get("midiMonitoring") is True else None))
    transport = h.transport()
    if not transport.get("loopEnabled"):
        h.click("transport.loop")
        transport = h.wait_for("recording loop enabled", lambda: (
            value if (value := h.transport()).get("loopEnabled") is True else None))
    require(float(transport.get("loopEndQuarterNotes", 0)) >
            float(transport.get("loopStartQuarterNotes", 0)), "invalid MIDI recording loop")
    if not transport.get("playing"):
        h.click("transport.play")
        h.wait_for("transport playing", lambda: (
            value if (value := h.transport()).get("playing") is True else None))
    h.click("transport.record")
    h.wait_for("real Record button starts Take", lambda: (
        value if (value := h.read("transport.record", "checked")).get("checked") is True else None))
    started_at = time.monotonic()
    active = h.wait_for("recording Take receives controls but no notes", lambda: (
        next((take for take in h.midi_take_states()
              if take.get("status") == "recording" and
              int(take.get("note_count", 0)) == 0 and
              int(take.get("control_count", 0)) >= 2), None)), timeout=20)
    take_id = str(active.get("id", ""))
    require(take_id, f"controller-only Take has no ID: {active!r}")
    h.record("recording_controller_only_take", {
        "take_id": take_id, "note_count": int(active["note_count"]),
        "control_count": int(active["control_count"]), "selected_input": selected_input,
        "project_id": before_summary.get("id"), "branch": "main",
    })

    sender_stop = h.stop_private_midi_sender()
    midi_disconnected = h.wait_for("private MIDI input disconnected", lambda: (
        state if (state := h.read("performance.panel", "midiInputReady", "midiChoiceIndex"))
        .get("midiInputReady") is False else None), timeout=15)
    before_digest = project_content_digest(before)

    def retained_or_committed() -> dict[str, Any] | None:
        project = h.read_project()
        if project_content_digest(project) != before_digest:
            return {"auto_commit": True, "project": project}
        take = next((item for item in h.midi_take_states() if item.get("id") == take_id), None)
        if (take and is_disconnected_incomplete_take(take) and
                int(take.get("note_count", 0)) == 0 and
                int(take.get("control_count", 0)) >= int(active["control_count"])):
            return {"auto_commit": False, "take": take}
        return None

    try:
        outcome = h.wait_for("disconnect retains incomplete controller-only Take",
                             retained_or_committed, timeout=25)
    except Exception as error:
        h.record("disconnect_state_failure", {
            "error": str(error), "take_id": take_id,
            "take_states": h.midi_take_states(),
            "project_counts": project_counts(h.read_project()),
            "midi_input": h.read("performance.panel", "midiInputReady", "midiChoiceIndex"),
            "sender_stop": sender_stop,
        })
        h.read_tree(name="control-take-disconnect-failure-tree.json",
                    root="performance.panel", max_depth=16)
        raise
    if outcome["auto_commit"]:
        project = outcome["project"]
        previous_ids = {item.get("id") for item in before.get("patterns", [])}
        h.record("product_auto_committed_despite_explicit_disconnect", {
            "take_id": take_id, "sender_stop": sender_stop, "midi_disconnected": midi_disconnected,
            "project_counts": project_counts(project),
            "new_patterns": [{"id": item.get("id"), "notes": item.get("notes", []),
                              "midi_controls": item.get("midi_controls", [])}
                             for item in project.get("patterns", [])
                             if item.get("id") not in previous_ids],
            "expected": "retained incomplete Take until explicit Accept",
        })
        raise AssertionError("product auto-committed after source disconnect; no explicit Accept was exercised")

    retained = outcome["take"]
    require(retained.get("status") == "incomplete" and
            int(retained.get("note_count", -1)) == 0 and
            int(retained.get("control_count", 0)) > 0,
            f"disconnected Take is not a nonempty note-free incomplete Take: {retained!r}")
    after_disconnect = h.read_project()
    after_summary = h.sdk_summary(h.client, branch="main")
    require(project_content_digest(after_disconnect) == before_digest and
            after_summary.get("id") == before_summary.get("id") and
            after_summary.get("revision") == before_summary.get("revision"),
            "source disconnect changed the original project before explicit Accept")

    accept_name = f"performance.take.accept.{take_id}"
    tree = h.read_tree(name="control-take-before-accept-tree.json",
                       root="performance.panel", max_depth=16)
    accept_nodes = [node for node in tree_nodes(tree) if node.get("objectName") == accept_name]
    enabled = [node for node in accept_nodes
               if node.get("visible") is True and node.get("enabled") is True]
    ui_evidence = [{"visible": node.get("visible"), "enabled": node.get("enabled"),
                    "bounds": bounds(node)} for node in accept_nodes]
    h.record("retained_controller_only_take_before_accept", {
        "take": retained, "note_count": 0, "control_count": int(retained["control_count"]),
        "sender_stop": sender_stop, "midi_disconnected": midi_disconnected,
        "project_unchanged": True, "accept_control": accept_name,
        "accept_ui": ui_evidence, "record_seconds": round(time.monotonic() - started_at, 3),
    })
    h.capture("control-take-02-incomplete-before-accept")
    require(len(enabled) == 1,
            f"expected one visible enabled explicit Accept; observed {ui_evidence!r}")
    accept_bounds = bounds(enabled[0])
    require(accept_bounds["width"] > 0 and accept_bounds["height"] > 0,
            f"Accept control has empty bounds: {accept_bounds!r}")

    h.click(accept_name)  # Real UI action; no Take state or project content is injected.

    def accepted() -> dict[str, Any] | None:
        project = h.read_project()
        summary = h.sdk_summary(h.client, branch="main")
        new = [item for item in project.get("patterns", [])
               if item.get("id") not in {old.get("id") for old in before.get("patterns", [])}]
        if (summary.get("id") == before_summary.get("id") and
                summary.get("revision") != before_summary.get("revision") and len(new) == 1):
            return {"project": project, "summary": summary, "pattern": new[0]}
        return None

    commit = h.wait_for("explicit Accept commits one controller-only Pattern", accepted, timeout=25)
    pattern = commit["pattern"]
    require(len(commit["project"].get("patterns", [])) == len(before.get("patterns", [])) + 1 and
            not pattern.get("notes", []), f"Accept created extra Patterns or fabricated notes: {pattern!r}")
    controls = observe_recorded_midi_controls(before, commit["project"])
    require(all(item.get("kind") in {"cc", "pitch_bend"}
                for item in pattern.get("midi_controls", [])),
            f"new Pattern contains data other than CC/bend: {pattern!r}")
    require(commit["project"].get("revision_id") == commit["summary"].get("revision") and
            commit["summary"].get("branch", commit["summary"].get("branch_name", "main")) == "main",
            f"Accept did not commit in the original main project: {commit['summary']!r}")
    h.record("explicit_accept_committed_controls_without_notes", {
        "project_id": commit["summary"].get("id"), "branch": "main",
        "pattern_id": pattern.get("id"), "pattern_note_count": 0,
        "take_note_count": 0, "take_control_count": int(retained["control_count"]),
        "accept_bounds": accept_bounds, "persisted_controls": controls,
    })
    h.click("edit.undo")
    undo = h.wait_for("Undo restores original controller-only fixture", lambda: (
        state if (state := {"project": h.read_project(),
                           "summary": h.sdk_summary(h.client, branch="main")}) and
        project_content_digest(state["project"]) == before_digest and
        state["summary"].get("id") == before_summary.get("id") and
        state["summary"].get("revision") != commit["summary"].get("revision") else None), timeout=25)
    require(pattern_control_data(undo["project"]) == pattern_control_data(before) and
            project_counts(undo["project"])["patterns"] == project_counts(before)["patterns"] and
            not any(item.get("notes") for item in undo["project"].get("patterns", [])),
            "Undo did not restore the original project and remove the accepted Pattern")
    h.capture("control-take-03-undo-restored-original")
    h.record("gui_undo_restored_original_after_control_accept", {
        "project_id": undo["summary"].get("id"), "branch": "main",
        "revision_after_accept": commit["summary"].get("revision"),
        "revision_after_undo": undo["summary"].get("revision"),
        "project_content_restored": True, "note_count_after_undo": 0,
    })


def main() -> int:
    parser = argparse.ArgumentParser(description="Real QHD controller-only disconnected MIDI Take acceptance")
    parser.add_argument("--midi-duration-ms", type=int, default=MIDI_DURATION_MS)
    parser.add_argument("--midi-sender", type=Path, default=DEFAULT_SENDER)
    args = parser.parse_args()
    if not 10_000 <= args.midi_duration_ms <= 120_000:
        parser.error("--midi-duration-ms must be in 10000..120000")
    if not args.midi_sender.is_file() or not os.access(args.midi_sender, os.X_OK):
        parser.error(f"private MIDI sender not executable: {args.midi_sender}")

    harness: ProductionHarness | None = None
    try:
        harness = ProductionHarness(phase="take-disconnect", midi_sender=args.midi_sender,
                                    midi_duration_ms=args.midi_duration_ms)
        wrapper = harness.out / "midi-sender-controls"
        wrapper.write_text("#!/bin/sh\nexec " + shlex.quote(str(args.midi_sender.resolve())) +
                           ' "$@" --pattern controls\n', encoding="utf-8")
        wrapper.chmod(0o700)
        harness.midi_sender = wrapper
        harness.evidence["harness"] = "tests/workflow/control_take.py (ProductionHarness)"
        harness.evidence["suite"] = "QHD controller-only MIDI Take UI + SDK acceptance"
        harness.evidence["requested_phase"] = "control-take"
        harness.evidence["midi_source"].update({
            "sender": str(args.midi_sender.resolve()), "pattern": "controls",
            "launch_wrapper": str(wrapper),
            "message_contract": ["channel 9 CC1=80", "channel 9 pitch bend=10272", "no NoteOn"],
        })
        harness.flush()
        run_control_take(harness)
        harness.evidence["status"] = "passed"
        harness.record("suite_pass", {"scenario": "controller-only disconnect/Accept/Undo"})
        print(f"Controller-only Take acceptance passed: {harness.evidence_path}")
        return 0
    except Exception as error:
        if harness is not None:
            harness.evidence["status"] = "failed"
            try:
                harness.record("fatal", {"error": str(error), "traceback": traceback.format_exc()})
            except Exception:
                pass
            print(f"Controller-only Take acceptance failed: {error}\n"
                  f"Evidence: {harness.evidence_path}\nLog: {harness.log_path}", file=sys.stderr)
        else:
            print(f"Controller-only Take acceptance failed: {error}", file=sys.stderr)
        return 1
    finally:
        if harness is not None:
            harness.close()


if __name__ == "__main__":
    raise SystemExit(main())
