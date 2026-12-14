from __future__ import annotations

import copy
import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from fractions import Fraction
from pathlib import Path
from typing import Any
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
EXAMPLES = ROOT / "examples"
if str(EXAMPLES) not in sys.path:
    sys.path.insert(0, str(EXAMPLES))

import drop  # noqa: E402


class DropPlanningTests(unittest.TestCase):
    def setUp(self) -> None:
        self.project = starter_project()
        self.context, self.ops = drop.build_base_operations(self.project, "revision-fresh", "unit")

    def test_generated_project_name_is_hold_still(self) -> None:
        project_update = next(op for op in self.ops if op["op"] == "project.update")
        self.assertEqual(project_update["fields"]["name"], "Hold Still")

    def test_inspect_ids_drive_kick_bus_and_only_empty_fresh_project_is_accepted(self) -> None:
        self.assertEqual(self.context.base_revision, "revision-fresh")
        self.assertEqual(self.context.kit_device_id, "studio-drumrack-actual")
        self.assertEqual(self.context.pads["drop-kick"]["id"], "studio-pad-kick-actual")
        self.assertEqual(self.context.pads["drop-kick"]["key"], 36)

        pad_updates = [op for op in self.ops if op["op"] == "pad.update"]
        self.assertEqual({op["pad_id"] for op in pad_updates}, {
            "studio-pad-kick-actual", "studio-pad-snare-actual",
            "studio-pad-closed-hat-actual", "studio-pad-open-hat-actual",
        })
        kick_bus_id = self.context.ids["kick_bus"]
        kick_route = next(op for op in pad_updates if op["pad_id"] == "studio-pad-kick-actual")
        self.assertEqual(kick_route["fields"], {"output_track_id": kick_bus_id})
        self.assertNotIn("asset_id", kick_route["fields"])

        unrelated = copy.deepcopy(self.project)
        unrelated["tracks"].append({"id": "user-track", "kind": "instrument", "order": 4,
                                    "device_ids": [], "output_id": "master-real"})
        with self.assertRaises(drop.DropExampleError):
            drop.build_base_operations(unrelated, "revision-fresh", "unit2")

    def test_fail_closed_on_clips_notes_bad_meter_and_nonempty_automation(self) -> None:
        cases: list[dict[str, Any]] = []
        project = copy.deepcopy(self.project)
        project["clips"] = [{"id": "existing-clip"}]
        cases.append(project)

        project = copy.deepcopy(self.project)
        project["patterns"] = [{"id": "existing-pattern", "notes": [{"id": "existing-note"}]}]
        cases.append(project)

        project = copy.deepcopy(self.project)
        project["time_signature_map"] = [{"at": drop._time(0), "numerator": 3, "denominator": 4}]
        cases.append(project)

        project = copy.deepcopy(self.project)

        routed = copy.deepcopy(self.project)
        routed["tracks"][1]["sends"] = [{ "id": "user-send" }]
        cases.append(routed)

        routed = copy.deepcopy(self.project)
        routed["devices"][0]["pads"][0]["output_track_id"] = "user-bus"
        cases.append(routed)
        project["automation"] = [{"id": "existing-lane"}]
        cases.append(project)

        for candidate in cases:
            with self.subTest(candidate=candidate):
                with self.assertRaises(drop.DropExampleError):
                    drop.build_base_operations(candidate, "revision-fresh", "unsafe")

    def test_typed_operations_have_shared_motifs_and_exact_song_boundaries(self) -> None:
        operations = self.ops
        self.assertIn({"op": "tempo.set", "bpm": 120.0, "at": drop._time(0)}, operations)
        created_patterns = {
            op["pattern"]["id"]: op["pattern"]
            for op in operations if op["op"] == "pattern.create"
        }
        clips = [op["clip"] for op in operations if op["op"] == "clip.create"]
        self.assertTrue(created_patterns)
        self.assertEqual(len([clip for clip in clips if clip["track_id"] == self.context.kit_track_id]), 10)
        drum_pattern_ids = [
            self.context.ids["base_drums"], self.context.ids["base_drums"],
            self.context.ids["build_drums"], self.context.ids["build_drums"],
            self.context.ids["drop_drums"], self.context.ids["drop_drums"],
            self.context.ids["drop_drums"], self.context.ids["fill_drums"],
            self.context.ids["outro_drums"], self.context.ids["outro_drums"],
        ]
        self.assertEqual(
            [clip["pattern_id"] for clip in clips if clip["track_id"] == self.context.kit_track_id],
            drum_pattern_ids,
        )

        for clip in clips:
            start = clip["start"]["numerator"] / clip["start"]["denominator"]
            length = clip["length"]["numerator"] / clip["length"]["denominator"]
            self.assertGreater(length, 0.0)
            self.assertGreaterEqual(start, 0.0)
            self.assertLessEqual(start + length, drop.SONG_BARS * drop.BAR_QUARTERS)
            self.assertIn(clip["pattern_id"], created_patterns)
        self.assertEqual((drop.DROP_START_QN, drop.DROP_END_QN), (64, 96))
        self.assertEqual(drop.DROP_END_QN - drop.DROP_START_QN, 32)

        # The F#m chord clip at qn 60 spans the qn-64 bar-17 boundary; its MIDI
        # remains a shared pattern reference, and the chord bus sends its tail.
        crossing_clips = [clip for clip in clips
                          if clip["track_id"] == self.context.ids["mid_saw_track"] and
                          clip["start"] == drop._time(60)]
        self.assertEqual(len(crossing_clips), 1)
        crossing = crossing_clips[0]
        self.assertEqual(crossing["length"], drop._time(8))
        self.assertLess(60, drop.DROP_START_QN)
        self.assertGreater(60 + 8, drop.DROP_START_QN)
        chord_filter = next(op["device"] for op in operations
                            if op["op"] == "device.create" and
                            op["device"]["id"] == self.context.ids["chord_filter"])
        envelope = next(op["device"] for op in operations
                        if op["op"] == "device.create" and
                        op["device"]["id"] == self.context.ids["chord_envelope"])
        gain = next(op["device"] for op in operations
                    if op["op"] == "device.create" and
                    op["device"]["id"] == self.context.ids["chord_gain"])
        self.assertNotIn("sidechain_track_id", chord_filter)
        self.assertEqual(chord_filter["parameters"]["cutoff"], 12_000.0)
        self.assertEqual(chord_filter["parameters"]["depth_octaves"], 0.0)
        self.assertEqual(chord_filter["parameters"]["mode"], 4.0)
        self.assertEqual(chord_filter["parameter_units"]["depth_octaves"], "octave")
        self.assertEqual(envelope["kind"], "envelope")
        self.assertEqual(envelope["sidechain_track_id"], self.context.ids["kick_bus"])
        self.assertTrue(envelope["sidechain_pre_fader"])
        self.assertEqual(envelope["parameters"], {"attack_ms": 2.0, "release_ms": 150.0})
        self.assertEqual(envelope["parameter_units"], {"attack_ms": "ms", "release_ms": "ms"})
        self.assertNotIn("sidechain_track_id", gain)
        self.assertEqual(gain["parameters"], {"gain_db": 0.0})

        modulations = [op for op in operations if op["op"] == "modulation.connect"]
        self.assertEqual(len(modulations), 1)
        modulation = modulations[0]
        self.assertEqual(modulation["source"], f"{self.context.ids['chord_envelope']}/out")
        self.assertEqual(modulation["target"], f"{self.context.ids['chord_filter']}/cutoff")
        self.assertEqual(modulation["depth"], -3.0)
        self.assertEqual(modulation["unit"], "octave")
        self.assertFalse(modulation["bipolar"])

        sub_track = next(op["track"] for op in operations
                         if op["op"] == "track.create" and op["track"]["id"] == self.context.ids["sub_track"])
        self.assertEqual(sub_track["output_id"], self.context.master_track_id)
        self.assertEqual(sub_track["pan"], 0.0)
        reference = next(op["track"] for op in operations
                         if op["op"] == "track.create" and op["track"]["id"] == self.context.ids["reference_track"])
        self.assertEqual(reference["kind"], "reference")
        self.assertNotIn("output_id", reference)

        self.assertTrue(any(op["op"] == "routing.send.add" and
                            op["target_track_id"] == self.context.ids["reverb_return"]
                            for op in operations))
        pluck_clips = [clip for clip in clips
                       if clip["track_id"] == self.context.ids["pluck_track"]]
        self.assertEqual(len(pluck_clips), 4)
        self.assertEqual([clip["pattern_id"] for clip in pluck_clips],
                         [self.context.ids["pluck_pattern"]] * 3 +
                         [self.context.ids["pluck_turnaround_pattern"]])
        answer = created_patterns[self.context.ids["pluck_pattern"]]["notes"]
        turnaround = created_patterns[self.context.ids["pluck_turnaround_pattern"]]["notes"]
        self.assertEqual(len(answer), 6)
        self.assertEqual(len(turnaround), 6)
        starts = [Fraction(note["start"]["numerator"], note["start"]["denominator"])
                  for note in answer]
        self.assertIn(Fraction(5, 2), starts)  # answer just after beat-three snare
        self.assertIn(Fraction(13, 2), starts)
        self.assertGreater(len({note["velocity"] for note in answer}), 3)
        self.assertGreater(len({note["length"]["numerator"] / note["length"]["denominator"]
                                for note in answer}), 1)
        self.assertEqual(turnaround[-1]["start"], drop._time(Fraction(27, 4)))
        self.assertEqual(turnaround[-1]["length"], drop._time(Fraction(3, 4)))
        self.assertEqual([note["pitch"] for note in answer], [78, 81, 85, 88, 83, 81])
        self.assertEqual([note["pitch"] for note in turnaround], [88, 85, 83, 81, 85, 78])
        pluck_track = next(op["track"] for op in operations
                           if op["op"] == "track.create" and
                           op["track"]["id"] == self.context.ids["pluck_track"])
        self.assertEqual(pluck_track["fader_db"], -4.5)
        pluck_synth = next(op["device"] for op in operations
                           if op["op"] == "device.create" and
                           op["device"]["id"] == self.context.ids["pluck_synth"])
        pluck_patch = pluck_synth["parameters"]
        self.assertEqual(pluck_patch["level"], 0.60)
        self.assertEqual(pluck_patch["waveform"], 0.0)  # sine fundamental
        self.assertEqual(pluck_patch["oscillator2_waveform"], 1.0)  # triangle partial
        self.assertEqual(pluck_patch["oscillator2_level"], 0.38)
        self.assertEqual((pluck_patch["attack_ms"], pluck_patch["decay_ms"],
                          pluck_patch["sustain"], pluck_patch["release_ms"]),
                         (4.0, 280.0, 0.08, 220.0))
        upper_track = next(op["track"] for op in operations
                           if op["op"] == "track.create" and
                           op["track"]["id"] == self.context.ids["upper_saw_track"])
        self.assertEqual(upper_track["fader_db"], -4.0)
        upper_synth = next(op["device"] for op in operations
                           if op["op"] == "device.create" and
                           op["device"]["id"] == self.context.ids["upper_saw_synth"])
        self.assertEqual(upper_synth["parameters"]["level"], 0.46)
        for pattern in created_patterns.values():
            for note in pattern["notes"]:
                self.assertGreater(note["length"]["numerator"], 0)
                self.assertGreaterEqual(note["pitch"], 0)
                self.assertLessEqual(note["pitch"], 127)
                self.assertGreaterEqual(note["velocity"], 0.0)
                self.assertLessEqual(note["velocity"], 1.0)

    def test_master_trim_is_base_only_and_never_raises_an_existing_attenuation(self) -> None:
        master_updates = [op for op in self.ops if op["op"] == "track.update"]
        self.assertEqual(master_updates, [{
            "op": "track.update", "track_id": self.context.master_track_id,
            "fields": {"fader_db": -3.0},
        }])

        lower_project = copy.deepcopy(self.project)
        lower_project["tracks"][0]["fader_db"] = -6.0
        _, lower_ops = drop.build_base_operations(lower_project, "revision-fresh", "lower")
        self.assertEqual([op for op in lower_ops if op["op"] == "track.update"], [{
            "op": "track.update", "track_id": self.context.master_track_id,
            "fields": {"fader_db": -6.0},
        }])
        self.assertFalse(any(op["op"] == "track.update"
                             for op in drop.build_saw_candidate_ops(self.context)))
        self.assertFalse(any(op["op"] == "track.update"
                             for op in drop.build_filter_candidate_ops(self.context)))

    def test_a_and_b_are_child_only_changes_and_leave_shared_midi_low_end_untouched(self) -> None:
        saw_ops = drop.build_saw_candidate_ops(self.context)
        filter_ops = drop.build_filter_candidate_ops(self.context)
        protected = {"note.create", "pattern.create", "clip.create", "pad.update",
                     "track.create", "track.update", "routing.send.add"}
        self.assertFalse(protected.intersection(op["op"] for op in saw_ops))
        self.assertFalse(protected.intersection(op["op"] for op in filter_ops))

        saw_parameters = [op for op in saw_ops if op["op"] == "parameter.set"]
        self.assertEqual({op["target"] for op in saw_parameters}, {
            f"{self.context.ids['upper_saw_synth']}/unison",
            f"{self.context.ids['upper_saw_synth']}/detune_cents",
            f"{self.context.ids['upper_saw_synth']}/stereo_width",
        })
        self.assertEqual(
            {op["target"].rsplit("/", 1)[-1]: op["value"] for op in saw_parameters},
            {"unison": 10, "detune_cents": 32.0, "stereo_width": 0.98})
        for operation in self.ops:
            if operation["op"] == "device.create" and "parameters" in operation["device"]:
                device = operation["device"]
                self.assertEqual(set(device["parameters"]), set(device["parameter_units"]))
            if operation["op"] == "parameter.set":
                self.assertTrue(operation.get("unit"))
        saturation = next(op["device"] for op in saw_ops if op["op"] == "device.create")
        self.assertEqual(saturation["kind"], "saturation")
        self.assertEqual(saturation["track_id"], self.context.ids["upper_saw_track"])
        self.assertEqual(saturation["parameters"]["drive_db"], 5.5)
        self.assertEqual(saturation["parameters"]["mix"], 0.34)
        self.assertEqual(saturation["parameter_units"],
                         {"drive_db": "dB", "mix": "%", "oversample": "bool"})

        self.assertEqual([operation["op"] for operation in filter_ops], ["automation.create"])
        automation = filter_ops[0]["automation"]
        release_target = f"{self.context.ids['chord_envelope']}/release_ms"
        filter_cutoff_target = f"{self.context.ids['chord_filter']}/cutoff"
        self.assertEqual(automation["target"], release_target)
        self.assertNotEqual(automation["target"], filter_cutoff_target)
        self.assertEqual(automation["unit"], "ms")
        envelope = next(op["device"] for op in self.ops
                        if op["op"] == "device.create" and
                        op["device"]["id"] == self.context.ids["chord_envelope"])
        self.assertEqual(envelope["parameter_units"]["release_ms"], automation["unit"])
        self.assertEqual(automation["interpolation"], "step")
        points = automation["points"]
        actual_release_points = [
            (Fraction(point["at"]["numerator"], point["at"]["denominator"]), point["value"])
            for point in points
        ]
        self.assertEqual(actual_release_points, [
            (Fraction(64), 75.0), (Fraction(131, 2), 210.0),
            (Fraction(68), 90.0), (Fraction(143, 2), 220.0),
            (Fraction(72), 75.0), (Fraction(147, 2), 210.0),
            (Fraction(76), 90.0), (Fraction(159, 2), 220.0),
            (Fraction(80), 75.0), (Fraction(163, 2), 210.0),
            (Fraction(84), 90.0), (Fraction(175, 2), 220.0),
            (Fraction(88), 75.0), (Fraction(179, 2), 210.0),
            (Fraction(92), 90.0), (Fraction(191, 2), 220.0),
            (Fraction(96), 150.0),
        ])

    def test_protected_writer_refuses_main_before_any_edit_or_commit(self) -> None:
        class NeverCallClient:
            called = False

            def edit(self, *args: Any, **kwargs: Any) -> dict[str, Any]:
                self.called = True
                raise AssertionError("main must never be edited")

            def commit(self, *args: Any, **kwargs: Any) -> dict[str, Any]:
                self.called = True
                raise AssertionError("main must never be committed")

        client = NeverCallClient()
        with self.assertRaises(drop.DropExampleError):
            drop._edit_and_commit(client, "main", "revision", [{"op": "project.update"}], "unsafe")
        self.assertFalse(client.called)
        with self.assertRaises(drop.DropExampleError):
            drop._require_private_branch("")



SYNTHETIC_GRANT = "synthetic-grant-never-print-this"


class RecordingGateway:
    instances: list["RecordingGateway"] = []

    def __init__(self, **options: Any):
        self.options = options
        self.calls: list[tuple[Any, ...]] = []
        self.__class__.instances.append(self)

    def __enter__(self) -> "RecordingGateway":
        return self

    def __exit__(self, *args: Any) -> bool:
        return False

    def inspect(self, **kwargs: Any) -> dict[str, Any]:
        self.calls.append(("inspect", kwargs))
        if kwargs["object"] == "summary":
            return {"branch": "main", "revision": "revision-fresh"}
        return {"branch": "main", "revision": "revision-fresh", "data": starter_project()}

    def branch(self, name: str, *, from_revision: str, private: bool) -> dict[str, Any]:
        self.calls.append(("branch", name, from_revision, private))
        return {"branch": name, "private": private, "head_revision": f"head-{name}"}

    def edit(self, branch: str, expected_head: str, operations: Any,
             *, label: str) -> dict[str, Any]:
        self.calls.append(("edit", branch, expected_head, list(operations), label))
        return {"branch": branch, "base_revision": expected_head,
                "transaction_id": f"transaction-{branch}"}

    def commit(self, branch: str, transaction_id: str, expected_head: str) -> dict[str, Any]:
        self.calls.append(("commit", branch, transaction_id, expected_head))
        return {"branch": branch, "revision": f"revision-{branch}"}


class LeakingErrorGateway(RecordingGateway):
    def inspect(self, **kwargs: Any) -> dict[str, Any]:
        self.calls.append(("inspect", kwargs))
        raise drop.DivisiError(
            f"gateway-echo:{SYNTHETIC_GRANT}", data={"grant": SYNTHETIC_GRANT})


class DropCliAuthTests(unittest.TestCase):
    def _grant_file(self, directory: str, *, mode: int = 0o600) -> Path:
        path = Path(directory) / "studio.grant"
        path.write_text(SYNTHETIC_GRANT, encoding="utf-8")
        os.chmod(path, mode)
        return path

    def test_opt_in_grant_flows_to_sdk_and_writes_only_private_candidates(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            grant_path = self._grant_file(directory)
            stdout, stderr = io.StringIO(), io.StringIO()
            from divisi.sdk import read_grant_file as sdk_read_grant_file
            self.assertIs(drop.read_grant_file, sdk_read_grant_file)
            with patch.object(drop, "read_grant_file", wraps=drop.read_grant_file) as reader, \
                    patch.object(drop, "DivisiClient", RecordingGateway), \
                    redirect_stdout(stdout), redirect_stderr(stderr):
                result = drop.main([
                    "--client-identity", "studio-drop-example",
                    "--grant-file", str(grant_path), "--with-ab", "--prefix", "harbor",
                ])
            reader.assert_called_once_with(str(grant_path))
            self.assertEqual(result, 0)
            client = RecordingGateway.instances[-1]
            self.assertEqual(client.options["client_identity"], "studio-drop-example")
            self.assertEqual(client.options["grant"], SYNTHETIC_GRANT)
            self.assertEqual(client.options["capabilities"], {
                "audio": False, "image": False,
                "structured_data": True, "local_file_refs": False,
            })
            self.assertNotIn(SYNTHETIC_GRANT, stdout.getvalue() + stderr.getvalue())
            self.assertTrue(all(SYNTHETIC_GRANT not in repr(call) for call in client.calls))

            branches = [call for call in client.calls if call[0] == "branch"]
            self.assertEqual(
                [(call[1], call[2]) for call in branches],
                [("drop-harbor-base", "revision-fresh"),
                 ("drop-harbor-A", "revision-drop-harbor-base"),
                 ("drop-harbor-B", "revision-drop-harbor-base")])
            self.assertTrue(all(call[3] is True for call in branches))
            output = stdout.getvalue()
            self.assertIn("已创建私有基线分支", output)
            self.assertIn("私有候选 A：drop-harbor-A", output)
            self.assertIn("（from revision-drop-harbor-base）", output)
            self.assertIn("私有候选 B：drop-harbor-B", output)
            inspections = [call for call in client.calls if call[0] == "inspect"]
            self.assertTrue(inspections)
            self.assertTrue(all(call[1]["branch"] == "main" for call in inspections))
            writes = [call for call in client.calls if call[0] in {"edit", "commit"}]
            self.assertTrue(writes)
            self.assertTrue(all(call[1] != "main" for call in writes))
            self.assertFalse(any(call[0] in {"media", "execute", "merge"}
                                 for call in client.calls))

    def test_legacy_mode_keeps_empty_grant_and_prefix_independent_identity(self) -> None:
        RecordingGateway.instances.clear()
        stdout = io.StringIO()
        with patch.object(drop, "DivisiClient", RecordingGateway), redirect_stdout(stdout):
            result = drop.main(["--prefix", "harbor"])
        self.assertEqual(result, 0)
        client = RecordingGateway.instances[-1]
        self.assertEqual(client.options["grant"], "")
        self.assertRegex(client.options["client_identity"], r"^production-drop-[0-9a-f]{12}$")
        self.assertNotEqual(client.options["client_identity"], "production-drop-harbor")
        output = stdout.getvalue()
        self.assertIn("drop-harbor-base", output)
        self.assertIn("本次只创建了基线，不能事后给它追加 A/B。", output)
        self.assertIn("需要一组对照时，请在首次运行时加 --with-ab。", output)
        self.assertIn(
            "也可以从仍只含内置鼓组的 main 另建一组：保留连接和授权参数，使用 "
            "--with-ab --prefix <未用过的新前缀>。新组不会改动本次基线。",
            output)
        branches = [call for call in client.calls if call[0] == "branch"]
        self.assertEqual([(call[1], call[2], call[3]) for call in branches],
                         [("drop-harbor-base", "revision-fresh", True)])
        writes = [call for call in client.calls if call[0] in {"edit", "commit"}]
        self.assertTrue(writes)
        self.assertTrue(all(call[1] != "main" for call in writes))

    def test_auth_fails_closed_and_gateway_errors_cannot_echo_grants(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            unsafe_path = self._grant_file(directory, mode=0o644)
            for argv in (
                ["--client-identity", "studio-drop-example"],
                ["--grant-file", str(unsafe_path)],
                ["--client-identity", "studio-drop-example", "--grant-file", str(unsafe_path)],
                ["--grant", SYNTHETIC_GRANT],
            ):
                with self.subTest(argv=argv):
                    stderr = io.StringIO()
                    with patch.object(drop, "DivisiClient") as client, redirect_stderr(stderr):
                        result = drop.main(argv)
                    self.assertEqual(result, 2)
                    client.assert_not_called()
                    self.assertNotIn(SYNTHETIC_GRANT, stderr.getvalue())

            safe_path = self._grant_file(directory)
            stderr = io.StringIO()
            with patch.object(drop, "DivisiClient", LeakingErrorGateway), redirect_stderr(stderr):
                result = drop.main([
                    "--client-identity", "studio-drop-example",
                    "--grant-file", str(safe_path),
                ])
            self.assertEqual(result, 3)
            self.assertNotIn(SYNTHETIC_GRANT, stderr.getvalue())
            self.assertNotIn("gateway-echo", stderr.getvalue())


def starter_project() -> dict[str, Any]:
    pads = [
        ("drop-kick", "studio-pad-kick-actual", 36, "asset-kick"),
        ("layered-snare", "studio-pad-snare-actual", 38, "asset-snare"),
        ("closed-metal-hat", "studio-pad-closed-hat-actual", 42, "asset-closed"),
        ("open-metal-hat", "studio-pad-open-hat-actual", 46, "asset-open"),
        ("low-tom", "studio-pad-tom-actual", 45, "asset-tom"),
        ("multi-hit-clap", "studio-pad-clap-actual", 39, "asset-clap"),
        ("wood-rim", "studio-pad-rim-actual", 37, "asset-rim"),
        ("wide-metal-crash", "studio-pad-crash-actual", 49, "asset-crash"),
    ]
    return {
        "id": "fresh-project", "name": "Master", "revision_id": "revision-fresh",
        "sample_rate": 48_000,
        "tempo_map": [{"at": drop._time(0), "bpm": 120.0}],
        "time_signature_map": [{"at": drop._time(0), "numerator": 4, "denominator": 4}],
        "outputs": [], "clips": [], "patterns": [], "automation": [], "modulations": [],
        "assets": [{"id": asset, "sample_rate": 48_000, "channels": 2, "frames": 100_000}
                   for _, _, _, asset in pads],
        "tracks": [
            {"id": "master-real", "kind": "master", "name": "Master", "order": 0,
             "device_ids": [], "sends": [], "output_id": ""},
            {"id": "kit-track-real", "kind": "instrument", "name": "Built-in Drop Kit",
             "order": 1, "device_ids": ["studio-drumrack-actual"], "sends": [],
             "output_id": "master-real"},
        ],
        "devices": [{
            "id": "studio-drumrack-actual", "kind": "drums", "seed": 1234,
            "asset_ids": [asset for _, _, _, asset in pads],
            "pads": [{"id": pad_id, "name": name, "key": key, "asset_id": asset,
                      "start_frame": 0, "end_frame": 100_000, "root_key": key}
                     for name, pad_id, key, asset in pads],
        }],
    }


if __name__ == "__main__":
    unittest.main()
