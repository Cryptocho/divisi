#!/usr/bin/env python3
"""Private QHD workflow for the opt-in, track-bounded live-edit grant.

Run only after the GUI handoff with a built desktop binary. It drives the trusted
Qt controls and the real local gateway in a private Xvfb/PipeWire fixture; it
never reads, stores, or prints bearer credential contents.
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import traceback
import sys
import uuid
from datetime import datetime, timezone
from pathlib import Path
import re
from typing import Any

from access import AccessHarness, require
from divisi.sdk import DivisiClient


class LiveScopeHarness(AccessHarness):
    def __init__(self, screen: str | None = None) -> None:
        super().__init__(screen)
        self.evidence["harness"] = "tests/workflow/live_scope.py"
        self.evidence["suite"] = "QHD trusted UI + real gateway scoped live-edit regression"
        self.identity = "live-scope-" + self.run_id.replace("-", "")[-16:]
        self.target_track = "demo.chord_bus"
        self.target_device = "demo.chord_bus.filter"
        self.target_parameter = "cutoff"
        self.grant_file = self.private / "grant-files" / "live-scope.grant"
        self.grant_id = ""
        self.live_client: DivisiClient | None = None
        self.save_as_path: Path | None = None

    def _edit(self, client: DivisiClient, branch: str, revision: str,
              target: str, value: float, label: str) -> dict[str, Any]:
        staged = client.call("edit", {
            "branch": branch,
            "base_revision": revision,
            "label": label,
            "idempotency_key": "live-scope-edit-" + uuid.uuid4().hex,
            "ops": [{"op": "parameter.set", "target": target,
                     "value": value, "unit": "Hz"}],
        })
        transaction = staged.get("transaction_id") if isinstance(staged, dict) else None
        require(isinstance(transaction, str) and transaction,
                "scoped live edit did not return a staged transaction")
        committed = client.call("commit", {
            "branch": branch,
            "transaction_id": transaction,
            "expected_head": revision,
            "idempotency_key": "live-scope-commit-" + uuid.uuid4().hex,
        })
        require(isinstance(committed, dict) and isinstance(committed.get("revision"), str)
                and committed["revision"], "scoped live commit omitted its new revision")
        return committed

    def click_scope_control(self, name: str) -> None:
        last_clip: dict[str, bool] = {}
        for _ in range(72):
            viewport = self.safe_bounds("access.scope")
            control = self.safe_bounds(name)
            view = viewport.get("bounds", {}) if viewport else {}
            box = control.get("bounds", {}) if control else {}
            center_x = float(box.get("x", -1)) + float(box.get("width", 0)) / 2
            center_y = float(box.get("y", -1)) + float(box.get("height", 0)) / 2
            inside = bool(viewport and control and control.get("visible") is True and
                          float(view.get("x", -1)) <= center_x <= float(view.get("x", -1)) + float(view.get("width", 0)) and
                          float(view.get("y", -1)) <= center_y <= float(view.get("y", -1)) + float(view.get("height", 0)))
            last_clip = {
                "viewport_visible": bool(viewport and viewport.get("visible") is True),
                "control_visible": bool(control and control.get("visible") is True),
                "control_enabled": bool(control and control.get("enabled") is True),
                "center_inside_viewport": inside,
            }
            if inside:
                self.click_ui(name)
                self.dbg("waitFrame", timeoutMs=1000)
                return
            self.dbg("key", objectName="access.scope", key="Down")
            self.dbg("waitFrame", timeoutMs=1000)
        self.record("scope_control_clip_diagnostic", {"control": name, **last_clip})
        raise AssertionError(f"trusted scope control never entered its clipped viewport: {name}")

    def set_scope_text(self, name: str, value: str) -> None:
        self.click_scope_control(name)
        self.dbg("key", objectName=name, text=value)
        self.dbg("waitFrame", timeoutMs=1000)
        require(self.read(name, "text").get("text") == value,
                "trusted scope field did not retain typed input")

    def verify_live_parameter_choice_sync(self) -> None:
        combo = "access.live.parameter"
        require(self.read("access.scope", "liveParameterAddress").get("liveParameterAddress") == "",
                "optional live parameter unexpectedly has a selected default")
        count = int(self.read(combo, "count").get("count", 0))
        require(count > 1 and self.read(combo, "currentIndex").get("currentIndex") == 0,
                "selected Studio track parameter choices or optional default are unavailable")

        self.click_scope_control(combo)
        self.dbg("key", objectName=combo, key="End")
        self.dbg("key", objectName=combo, key="Enter")
        self.dbg("waitFrame", timeoutMs=1000)
        selected = self.read("access.scope", "liveParameterAddress").get("liveParameterAddress")
        selected_index = int(self.read(combo, "currentIndex").get("currentIndex", -1))
        require(isinstance(selected, str) and selected and selected_index == count - 1,
                "real parameter choice did not synchronize with its combo index")
        self.record("live_parameter_choice_selected_through_ui", {
            "choice_count": count,
            "explicit_choice_synchronized": True,
            "selection_was_optional": True,
        })

        self.click_scope_control(combo)
        self.dbg("key", objectName=combo, key="Home")
        self.dbg("key", objectName=combo, key="Enter")
        self.dbg("waitFrame", timeoutMs=1000)
        require(self.read("access.scope", "liveParameterAddress").get("liveParameterAddress") == "" and
                self.read(combo, "currentIndex").get("currentIndex") == 0,
                "unbounded optional parameter choice did not restore its safe default")

        # The built-in chord-bus chain orders blank, envelope attack/release, then filter cutoff.
        self.click_scope_control(combo)
        self.dbg("key", objectName=combo, key="Home")
        navigation_indices: list[int] = []
        for _ in range(3):
            self.dbg("key", objectName=combo, key="Down")
            navigation_indices.append(int(self.read(combo, "currentIndex").get("currentIndex", -1)))
        self.dbg("key", objectName=combo, key="Enter")
        self.dbg("waitFrame", timeoutMs=1000)
        target = self.target_device + "/" + self.target_parameter
        selected = self.read("access.scope", "liveParameterAddress").get("liveParameterAddress")
        selected_index = int(self.read(combo, "currentIndex").get("currentIndex", -1))
        self.record("live_parameter_target_choice_selected_through_ui", {
            "expected_parameter_selected": selected == target,
            "selected_index": selected_index,
            "expected_index": 3,
            "navigation_indices": navigation_indices,
        })
        require(selected == target and selected_index == 3,
                "real Studio parameter choice did not select the granted device/parameter")

    def preflight_bounded_time_range(self) -> None:
        def shown_qn_bounds() -> tuple[float, float] | None:
            text = str(self.read("access.live.rangeSelection", "text").get("text", ""))
            match = re.search(r"\[(-?\d+(?:\.\d+)?),\s*(-?\d+(?:\.\d+)?)\)\s*QN", text)
            if not match:
                return None
            start, end = (float(value) for value in match.groups())
            return (start, end) if end > start else None

        transport = self.stats().get("transport", {})
        if (transport.get("loopEnabled") is not True or shown_qn_bounds() is None):
            if transport.get("loopEnabled") is True:
                self.click_ui("transport.loop")
                self.wait_for("invalid loop disabled before range preflight", lambda:
                              self.stats().get("transport", {}).get("loopEnabled") is False)
            self.click_ui("transport.loop")
            self.wait_for("real Studio loop provides valid QN bounds", lambda:
                          self.stats().get("transport", {}).get("loopEnabled") is True and
                          shown_qn_bounds() is not None)

        bounds = shown_qn_bounds()
        require(bounds is not None, "real Studio loop did not expose a bounded QN range")
        self.click_scope_control("access.live.range")
        self.wait_for("live range checkbox selected from Studio loop", lambda:
                      self.read("access.live.range", "checked").get("checked") is True)
        require(shown_qn_bounds() == bounds,
                "selected live range did not retain the exact Studio QN bounds")
        self.click_scope_control("access.live.op.parameterSet")
        problem = str(self.read("access.problem", "text").get("text", ""))
        require("限时授权不能包含" in problem and
                self.safe_bounds("access.review").get("enabled") is False,
                "bounded QN range did not reject timeless parameter.set")
        self.click_scope_control("access.live.range")
        self.wait_for("bounded QN range unticked", lambda:
                      self.read("access.live.range", "checked").get("checked") is False)
        problem_after = str(self.read("access.problem", "text").get("text", ""))
        require("限时授权不能包含" not in problem_after,
                "unticking QN range did not remove its timeless-operation conflict")
        self.record("live_qn_toggle_preflight", {
            "real_loop_selection_used": True,
            "bounded_qn_displayed": True,
            "timeless_parameter_set_rejected": True,
            "range_can_be_unticked": True,
            "conflict_cleared_after_untick": True,
        })

    @staticmethod
    def _other_track_parameter(project: dict[str, Any], selected_track: str) -> str:
        devices = {str(item.get("id")): item for item in project.get("devices", [])
                   if isinstance(item, dict) and item.get("id")}
        for track in project.get("tracks", []):
            if not isinstance(track, dict) or track.get("id") == selected_track:
                continue
            for device_id in track.get("device_ids", []):
                device = devices.get(str(device_id))
                if not device or device.get("kind") != "filter":
                    continue
                parameters = device.get("parameters", {})
                if isinstance(parameters, dict) and isinstance(parameters.get("cutoff"), (int, float)):
                    return str(device_id) + "/cutoff"
        raise AssertionError("demo fixture has no writable filter parameter on another track")

    def _read_context_key(self) -> list[Any]:
        raw = self.read("access.panel", "contextKey").get("contextKey")
        require(isinstance(raw, str), "AccessPanel omitted its project/authority context key")
        value = json.loads(raw)
        require(isinstance(value, list) and len(value) == 3,
                "AccessPanel context key omitted project ID/epoch/authority epoch")
        return value

    def _save_as_resets_confirmation(self) -> None:
        before = self._read_context_key()
        self.save_as_path = self.out / "live-scope-save-as.divisi"
        require(not self.save_as_path.exists(), "Save As fixture destination must be new")
        self.click_ui("project.menu")
        self.click_ui("project.saveAs")
        require(self.read("access.live.mainConfirm", "checked").get("checked") is True and
                self.read("access.issue", "enabled").get("enabled") is True,
                "opening Save As alone incorrectly dismissed the pending live-main confirmation")
        self.set_text("source.path", str(self.save_as_path))
        self.wait_for("Save As destination accepted", lambda:
                      (item := self.safe_bounds("source.submit")) and
                      item.get("visible") is True and item.get("enabled") is True)
        self.click_ui("source.submit")

        before_epoch = float(before[1])
        def save_as_epoch_advanced() -> list[Any] | None:
            value = self._read_context_key()
            return value if float(value[1]) > before_epoch else None
        after = self.wait_for("Save As advanced project epoch", save_as_epoch_advanced, timeout=60)
        require(float(after[2]) > float(before[2]),
                "project replacement did not advance the access authority epoch")
        require(before[0] == after[0],
                "Save As fixture unexpectedly changed project ID; this test requires the surviving-ID case")
        self.wait_for("Save As project service settled",
                      lambda: self.stats().get("project", {}).get("loading") is False,
                      timeout=60)
        self.open_access_scope_form()
        self.wait_for("Save As cleared pending identity", lambda:
                      self.read("access.identity", "text").get("text") == "")
        require(self.read("access.liveEdit", "checked").get("checked") is False and
                self.read("access.live.op.parameterSet", "checked").get("checked") is False and
                self.read("access.live.mainWrite", "checked").get("checked") is False and
                self.read("access.scope", "liveParameterAddress").get("liveParameterAddress") == "" and
                self.read("access.live.range", "checked").get("checked") is False and
                self.read("access.file", "text").get("text") == "" and
                self.safe_bounds("access.issue").get("visible") is not True,
                "Save As retained a live-scope choice, credential path, or confirmation")
        self.wait_for("Save As revoked old host grant metadata", lambda:
                      not self.current_grant_ids())
        self.record("save_as_project_epoch_clears_pending_live_confirmation", {
            "project_epoch_advanced": True,
            "authority_epoch_advanced": True,
            "project_id_preserved": before[0] == after[0],
            "pending_confirmation_and_paths_cleared": True,
            "old_grants_removed": True,
        })

        # Save As may preserve the project ID; epoch, not ID inequality, is the
        # authority boundary. Rebuild the same deliberate scope for gateway tests.
        self.start_access()
        self.click_ui("track:" + self.target_track)
        self.open_access_scope_form()
        self.click_scope_control("access.clear")
        self.set_scope_text("access.identity", self.identity)
        self.click_scope_control("access.read:main")
        self.click_scope_control("access.liveEdit")
        self.click_scope_control("access.live.mainWrite")
        self.verify_live_parameter_choice_sync()
        self.click_scope_control("access.live.op.parameterSet")
        require(self.target_track in str(self.read("access.live.target", "text").get("text", "")),
                "Save As did not retain an actual selected target track")
        self.set_scope_text("access.file", str(self.grant_file))
        self.click_scope_control("access.review")
        require(self.safe_bounds("access.issue").get("enabled") is False,
                "Save As did not reset the independent main confirmation")
        self.click_scope_control("access.live.mainConfirm")

    def _choose_live_grant(self) -> None:
        self.open_access_scope_form()
        self.click_scope_control("access.clear")
        self.wait_for("candidate-only default for live mode", lambda:
                       self.read("access.liveEdit", "checked").get("checked") is False)
        self.wait_for("main live-write default is off", lambda:
                       self.read("access.live.mainWrite", "checked").get("checked") is False)
        self.set_scope_text("access.identity", self.identity)
        self.click_scope_control("access.read:main")
        self.click_scope_control("access.liveEdit")
        self.click_scope_control("access.live.mainWrite")
        self.preflight_bounded_time_range()
        self.verify_live_parameter_choice_sync()
        target = str(self.read("access.live.target", "text").get("text", ""))
        require("main" in target and self.target_track in target,
                "live scope is not bound to the actual selected main track")
        operation_states = {
            "live_mode": self.read("access.liveEdit", "checked").get("checked"),
            "parameter_set": self.read("access.live.op.parameterSet", "checked").get("checked"),
            "automation_points": self.read("access.live.op.automationPoints", "checked").get("checked"),
            "track_notes": self.read("access.live.op.trackNotes", "checked").get("checked"),
            "main_write": self.read("access.live.mainWrite", "checked").get("checked"),
            "parameter_set_visible": self.read("access.live.op.parameterSet", "visible").get("visible"),
            "parameter_set_enabled": self.read("access.live.op.parameterSet", "enabled").get("enabled"),
        }
        self.record("live_operation_checkbox_states_after_named_UI_click", operation_states)
        require(operation_states.get("parameter_set") is True and
                operation_states.get("automation_points") is False and
                operation_states.get("track_notes") is False,
                "typed live operations did not retain explicit checkbox state")
        require(operation_states.get("main_write") is True,
                "high-risk main live-write opt-in was not visibly selected")
        require(not self.grant_file.exists(), "live grant destination must be a new private file")
        self.grant_files.append(self.grant_file)
        self.set_scope_text("access.file", str(self.grant_file))
        self.click_scope_control("access.review")
        require(self.safe_bounds("access.live.mainConfirm") is not None,
                "main-write confirmation was not separated onto the review screen")
        require(self.safe_bounds("access.issue").get("enabled") is False,
                "main live write was issuable before its independent confirmation")

        # AccessScope must retain safe choices when the parent dock hides it, but
        # dismiss this confirmation and clear both credential/export path fields.
        self.click_ui("dock.rack")
        self.wait_for("live scope dock deactivated", lambda:
                       self.safe_bounds("access.scope") is not None and
                       self.safe_bounds("access.issue").get("visible") is not True)
        self.click_ui("dock.access")
        self.wait_for("retained access scope restored", lambda:
                       self.safe_bounds("access.liveEdit") is not None and
                       self.safe_bounds("access.liveEdit").get("visible") is True)
        require(self.read("access.identity", "text").get("text") == self.identity and
                self.read("access.liveEdit", "checked").get("checked") is True and
                self.read("access.live.op.parameterSet", "checked").get("checked") is True and
                self.read("access.scope", "liveParameterAddress").get("liveParameterAddress") ==
                self.target_device + "/" + self.target_parameter and
                self.read("access.live.range", "checked").get("checked") is False,
                "hiding the panel discarded its safe draft/choice")
        require(self.read("access.file", "text").get("text") == "" and
                self.safe_bounds("access.issue").get("visible") is not True,
                "hiding the panel retained a credential path or pending confirmation")
        self.set_scope_text("access.file", str(self.grant_file))
        self.click_scope_control("access.review")
        require(self.safe_bounds("access.issue").get("enabled") is False,
                "main write confirmation reset did not fail closed after hiding")
        main_confirmation = self.safe_bounds("access.live.mainConfirm") or {}
        issue_button = self.safe_bounds("access.issue") or {}
        self.record("reopened_main_confirmation_ui_state", {
            "main_opt_in_checked": self.read("access.live.mainWrite", "checked").get("checked"),
            "panel_active": self.read("access.scope", "panelActive").get("panelActive"),
            "confirmation_visible": main_confirmation.get("visible") is True,
            "confirmation_enabled": main_confirmation.get("enabled") is True,
            "issue_visible": issue_button.get("visible") is True,
            "issue_enabled": issue_button.get("enabled") is True,
            "review_active_focus": self.read("access.review", "activeFocus").get("activeFocus"),
        })
        self.click_scope_control("access.live.mainConfirm")
        require(self.read("access.live.mainConfirm", "checked").get("checked") is True,
                "separate main-write confirmation did not retain its explicit checkbox state")
        self._save_as_resets_confirmation()

        before = self.current_grant_ids()
        self.click_scope_control("access.issue")
        added = self.wait_for("live grant issued by trusted UI", lambda:
                              (current - before) if (current := self.current_grant_ids()) - before else None,
                              timeout=25)
        require(len(added) == 1, "trusted UI created an unexpected number of live grants")
        self.grant_id = next(iter(added))
        activity_tab = self.safe_bounds("access.activityTab")
        if activity_tab and activity_tab.get("visible") is True and \
                self.read("access.activityTab", "checked").get("checked") is not True:
            self.click_ui("access.activityTab")
        scope_name = "access.grant.liveScope:" + self.grant_id
        scope_row = self.wait_for("exact granted live scope visible in ledger", lambda:
                                  self.read(scope_name, "text").get("text") or None)
        require(all(part in str(scope_row) for part in
                    ("main", self.target_track, self.target_device + "/" + self.target_parameter,
                     "设置设备参数", "双重确认")),
                "issued live scope ledger omitted branch, track, parameter, operation, or risk")
        self.record("trusted_ui_issued_explicit_track_live_scope", {
            "live_mode_default_off": True,
            "main_opt_in_and_second_confirmation": True,
            "scope_row_visible": True,
            "parameter_control_choices_synced": True,
            "parameter_scope_selected": True,
            "track_bound": self.target_track,
            "operation": "parameter.set",
            "writable_branches_empty": True,
            "credential_contents_recorded": False,
        })

    def _verify_live_gateway(self) -> tuple[str, str]:
        self.live_client = self.connect_grant(self.identity, self.grant_file)
        initial = self.sdk_summary(self.live_client, branch="main")
        revision = str(initial.get("revision", ""))
        require(revision, "authorized client could not read its scoped target branch")
        target = self.target_device + "/" + self.target_parameter
        committed = self._edit(self.live_client, "main", revision, target, 10_400.0,
                               "trusted track-bounded live-scope allow")
        new_revision = committed["revision"]
        project = self.sdk_project(self.live_client, branch="main", revision=new_revision)
        require(self.cutoff(project, self.target_device) == 10_400.0,
                "authorized in-scope parameter edit was not published to main")

        event_index, _ = self.event_for(self.identity, "commit", timeout=15)
        detail = self.wait_for("highlighted authorized live change", lambda:
                               self.read("access.liveChange.detail:" + str(event_index), "text")
                               .get("text") or None, timeout=15)
        detail_text = str(detail)
        live_change_row = self.safe_bounds("access.liveChange:" + str(event_index)) or {}
        try:
            event_change = self.read("access.event:" + str(event_index), "liveEditChange").get("liveEditChange")
            event_change_present: bool | None = isinstance(event_change, dict) and bool(event_change)
        except RuntimeError:
            event_change_present = None
        feedback = {
            "blind_mode": self.read("access.log", "blind").get("blind"),
            "track_selector_visible": self.target_track in detail_text,
            "device_parameter_selector_visible":
                (self.target_device + "/" + self.target_parameter) in detail_text,
            "operation_selector_visible": "设备参数" in detail_text,
            "live_change_highlight_visible": live_change_row.get("visible") is True,
            "revision_visible": "修订" in detail_text,
            "revision_matches_commit": new_revision in detail_text,
            "request_body_echo_detected":
                "trusted track-bounded live-scope allow" in detail_text or
                "10,400" in detail_text or "10400" in detail_text,
            "detail_is_prefix_only": detail_text.strip() == "现场变更已发布",
            "commit_response_marker_present": isinstance(committed.get("live_edit_change"), dict),
            "activity_event_marker_present": event_change_present,
        }
        self.record("authorized_live_change_highlighted", feedback)
        require(feedback.get("blind_mode") is False and
                feedback.get("live_change_highlight_visible") is True and
                feedback.get("track_selector_visible") is True and
                feedback.get("device_parameter_selector_visible") is True and
                feedback.get("operation_selector_visible") is True and
                feedback.get("revision_matches_commit") is True and
                feedback.get("request_body_echo_detected") is False,
                "live activity feedback omitted the committed trusted scope selector/revision")


        def out_of_parameter_edit() -> dict[str, Any]:
            staged = self.live_client.call("edit", {
                "branch": "main", "base_revision": new_revision,
                "idempotency_key": "live-scope-out-of-parameter-" + uuid.uuid4().hex,
                "label": "out-of-parameter live scope denial",
                "ops": [{"op": "parameter.set",
                         "target": self.target_device + "/resonance",
                         "value": 0.9, "unit": "Q"}],
            })
            transaction = staged.get("transaction_id") if isinstance(staged, dict) else None
            if not isinstance(transaction, str) or not transaction:
                return staged
            return self.live_client.call("commit", {
                "branch": "main", "transaction_id": transaction,
                "expected_head": new_revision,
                "idempotency_key": "live-scope-out-of-parameter-commit-" + uuid.uuid4().hex,
            })

        out_of_parameter = self.check_denied(
            "live_edit_other_parameter_denied", out_of_parameter_edit)
        require(out_of_parameter.get("denied") is True,
                "gateway accepted a parameter outside the explicitly granted device parameter")
        self.record("live_scope_rejected_out_of_parameter_write", {
            "denied": True, "target_details_disclosed": False,
        })
        denied_target = self._other_track_parameter(project, self.target_track)
        result = self.check_denied("live_edit_other_track_denied", lambda: self.live_client.call("edit", {
            "branch": "main", "base_revision": new_revision,
            "idempotency_key": "live-scope-out-of-track-" + uuid.uuid4().hex,
            "label": "out-of-track live scope denial",
            "ops": [{"op": "parameter.set", "target": denied_target,
                     "value": 10_100.0, "unit": "Hz"}],
        }))
        require(result.get("denied") is True,
                "gateway accepted an operation on a different track")
        self.record("live_scope_rejected_out_of_track_write", {
            "denied": True, "target_track_disclosed": False,
        })
        return new_revision, denied_target

    def _verify_blind_feedback_suppression(self, revision: str) -> str:
        prior_index, _ = self.event_for(self.identity, "commit", timeout=5)
        require(self.read("access.liveChange:" + str(prior_index), "visible").get("visible") is True,
                "pre-blind live selector was not available before review mode changed")
        self.click_ui("dock.compare")
        self.wait_for("comparison panel visible", lambda:
                       (item := self.safe_bounds("compare.panel")) and item.get("visible") is True)
        self.wait_for("blind comparison preparation available", lambda:
                       (item := self.safe_bounds("compare.prepareBlind")) and
                       item.get("visible") is True and item.get("enabled") is True, timeout=25)
        self.click_ui("compare.prepareBlind")
        self.wait_for("blind comparison entered through UI", lambda:
                       self.read("compare.panel", "blind").get("blind") is True, timeout=120)
        previous_feedback = self.read("access.liveChange:" + str(prior_index), "visible").get("visible")
        require(previous_feedback is False,
                "blind mode did not redact selectors from earlier live activity")
        scope_details_visible = self.read(
            "access.grant.liveScope:" + self.grant_id, "visible").get("visible")
        require(scope_details_visible is False,
                "blind mode showed the configured live-edit target scope")

        identity_before = set(self.access_event_indexes())
        committed = self._edit(self.live_client, "main", revision,
                               self.target_device + "/" + self.target_parameter, 10_600.0,
                               "blind-mode scoped live-scope commit")
        new_revision = committed["revision"]
        found: dict[str, Any] = {}
        def newest_commit() -> bool:
            for index in self.access_event_indexes():
                if index in identity_before:
                    continue
                values = self.read("access.event:" + str(index), "clientIdentity", "method")
                if values.get("clientIdentity") == self.identity and values.get("method") == "commit":
                    found["index"] = index
                    return True
            return False
        self.wait_for("blind live commit ledger event", newest_commit, timeout=15)
        feedback = self.read("access.liveChange:" + str(found["index"]), "visible").get("visible")
        generic = self.read("access.operation:" + str(found["index"]), "text").get("text", "")
        require("commit" in generic and "成功" in generic,
                "blind suppression incorrectly hid the safe generic activity summary")
        require(feedback is False,
                "blind-mode live commit leaked its track/parameter highlight into AccessActivity")
        require(self.read("compare.panel", "blind").get("blind") is True,
                "blind comparison was unexpectedly revealed while testing live activity")
        self.record("blind_mode_live_selector_suppressed", {
            "blind_mode_active": True, "current_live_change_details_visible": False,
            "earlier_live_change_details_hidden": True, "grant_scope_details_hidden": True,
            "generic_activity_retained": True,
        })
        self.click_ui("compare.reveal")
        self.wait_for("comparison revealed through UI", lambda:
                       self.read("compare.panel", "blind").get("blind") is False, timeout=20)
        return new_revision

    def _verify_disconnect_clears_draft(self) -> None:
        require(self.live_client is not None, "authorized client is required for disconnect reset")
        self.open_access_scope_form()
        self.click_scope_control("access.clear")
        probe_identity = self.identity + "-disconnect-probe"
        probe_path = self.private / "grant-files" / "disconnect-pending.grant"
        require(not probe_path.exists(), "disconnect probe credential path must be new")
        self.grant_files.append(probe_path)
        self.set_scope_text("access.identity", probe_identity)
        self.click_scope_control("access.liveEdit")
        self.click_scope_control("access.live.mainWrite")
        self.verify_live_parameter_choice_sync()
        self.click_scope_control("access.live.op.parameterSet")
        self.set_scope_text("access.file", str(probe_path))
        before = self._read_context_key()
        self.live_client.close()
        def disconnect_epoch_advanced() -> list[Any] | None:
            value = self._read_context_key()
            return value if float(value[2]) > float(before[2]) else None
        after = self.wait_for("authorized disconnect advanced authority epoch",
                              disconnect_epoch_advanced, timeout=20)
        require(float(after[1]) == float(before[1]),
                "ordinary client disconnect unexpectedly replaced the project")
        self.wait_for("disconnect cleared all sensitive scope draft state", lambda:
                      self.read("access.identity", "text").get("text") == "" and
                      self.read("access.file", "text").get("text") == "" and
                      self.read("access.liveEdit", "checked").get("checked") is False and
                      self.read("access.live.op.parameterSet", "checked").get("checked") is False and
                      self.read("access.live.mainWrite", "checked").get("checked") is False and
                      self.read("access.scope", "liveParameterAddress").get("liveParameterAddress") == "" and
                      self.read("access.live.range", "checked").get("checked") is False,
                      timeout=10)
        require(self.grant_id in self.current_grant_ids(),
                "ordinary disconnect unexpectedly revoked the reusable host grant")
        self.record("authorized_disconnect_clears_sensitive_scope_draft", {
            "authority_epoch_advanced": True, "project_epoch_unchanged": True,
            "draft_choices_and_paths_cleared": True, "grant_remains_reusable": True,
        })
        self.live_client = self.connect_grant(self.identity, self.grant_file)

    def run(self) -> int:
        outcome = 1
        try:
            self.start_desktop()
            self.click_ui("track:" + self.target_track)
            self.open_access()
            require(self.access_state() == "已关闭", "gateway must remain opt-in before user action")
            self.start_access()
            self._choose_live_grant()
            revision, _ = self._verify_live_gateway()
            self._verify_blind_feedback_suppression(revision)
            self._verify_disconnect_clears_draft()
            self.open_access()
            self.revoke_grant(self.grant_id)
            require(self.live_client is not None, "authorized live client disappeared")
            self.verify_live_revoke(self.grant_id, self.grant_file, self.live_client, self.identity)
            self.record("live_scope_revocation_closes_active_client", {
                "grant_removed": True, "active_session_closed": True,
                "stale_credential_reconnect_denied": True,
            })
            outcome = 0
            self.evidence["status"] = "passed"
        except Exception as error:
            self.evidence["status"] = "failed"
            self.evidence["failure"] = {
                "phase": "live_scope_ui_gateway",
                "type": type(error).__name__,
                "source": [
                    {"file": Path(frame.filename).name, "function": frame.name,
                     "line": frame.lineno}
                    for frame in traceback.extract_tb(error.__traceback__)[-4:]
                ],
            }
        finally:
            self.close()
            if self.save_as_path is not None:
                try:
                    if self.save_as_path.is_symlink():
                        self.save_as_path.unlink()
                    elif self.save_as_path.is_dir():
                        shutil.rmtree(self.save_as_path)
                    else:
                        self.save_as_path.unlink(missing_ok=True)
                except OSError:
                    self.evidence.setdefault("cleanup_errors", []).append(
                        "Save As fixture cleanup failed")
        self.evidence["finished_utc"] = datetime.now(timezone.utc).isoformat()
        if self.evidence.get("cleanup_errors"):
            self.evidence["status"] = "failed_cleanup"
            outcome = 1
        self.flush()
        print(f"Live-scope workflow status: {self.evidence['status']}")
        print(f"Evidence: {self.evidence_path}")
        return outcome


def main() -> int:
    parser = argparse.ArgumentParser(description="Isolated QHD live-scope UI/gateway regression")
    parser.add_argument("--screen", help="Private Xvfb screen; at least 2560x1440x16")
    args = parser.parse_args()
    if sys.prefix == sys.base_prefix:
        parser.error("use the project's uv-managed Python environment; do not run with system Python")
    return LiveScopeHarness(args.screen).run()


if __name__ == "__main__":
    raise SystemExit(main())
