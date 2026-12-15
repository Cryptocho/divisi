#!/usr/bin/env python3
"""Black-box QHD UI proof for trusted audio stretch, refit, undo, and restore.

Run only after the desktop is relinked, in the workflow's private Xvfb/PipeWire
harness. This script never sends transport or edits the model through the SDK:
all changes are visible QML actions; SDK/DebugBridge use is read-only.
"""
from __future__ import annotations

import argparse
import hashlib
import math
import os
import re
import struct
import sys
import time
from pathlib import Path
from typing import Any

os.environ.pop("GIT_PAT", None)
ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = Path(__file__).resolve().parent
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(WORKFLOW) not in sys.path:
    sys.path.insert(0, str(WORKFLOW))

from acceptance import qn, require  # noqa: E402
from production import (  # noqa: E402
    ProductionHarness,
    project_content_digest,
)

# 10 s is long enough to sample the private worker's busy/cancel state without
# turning this UI proof into an offline-processing benchmark.
FIXTURE_FRAMES = 441_000
PROJECT_RATE = 48_000
FIXTURE_RATE = 44_100
RATIO = 1.5
TARGET_QN = 16.0
INITIAL_TEMPO_AT_4 = 90.0
INITIAL_TEMPO_AT_7 = 60.0
REFIT_TEMPO_AT_7 = 120.0

AUDIO_EDITOR = "editor.audio"
WAVEFORM = "audio.sourceWaveform"
STRETCH_ROOT = "audio.stretch"
STRETCH_DIALOG = "audio.stretch.dialog"


def clip_by_id(project: dict[str, Any], clip_id: str) -> dict[str, Any] | None:
    return next((clip for clip in project.get("clips", []) if clip.get("id") == clip_id), None)


def asset_by_id(project: dict[str, Any], asset_id: str) -> dict[str, Any] | None:
    return next((asset for asset in project.get("assets", []) if asset.get("id") == asset_id), None)


def tempo_points(project: dict[str, Any]) -> list[tuple[float, float]]:
    points = sorted(
        ((qn(point.get("at")), float(point.get("bpm", 120.0)))
         for point in project.get("tempo_map", [])),
        key=lambda item: item[0],
    )
    if not points:
        return [(0.0, 120.0)]
    if points[0][0] > 1e-10:
        points.insert(0, (0.0, points[0][1]))
    return points


def seconds_at_qn(project: dict[str, Any], position: float) -> float:
    target = max(0.0, float(position))
    points = tempo_points(project)
    cursor, elapsed, bpm = 0.0, 0.0, points[0][1]
    for next_at, next_bpm in points[1:]:
        if next_at <= cursor + 1e-10:
            bpm = next_bpm
            continue
        boundary = min(target, next_at)
        elapsed += max(0.0, boundary - cursor) * 60.0 / bpm
        if target <= next_at + 1e-10:
            return elapsed
        cursor, bpm = next_at, next_bpm
    return elapsed + max(0.0, target - cursor) * 60.0 / bpm


def frame_at_qn(project: dict[str, Any], position: float) -> int:
    rate = int(project.get("sample_rate", 0))
    require(rate == PROJECT_RATE, f"工程采样率不是 48 kHz：{rate}")
    return math.floor(seconds_at_qn(project, position) * rate + 0.5)


def qn_at_frame(project: dict[str, Any], frame: int) -> float:
    """Invert a public tempo map for an absolute project-frame position."""
    rate = int(project.get("sample_rate", 0))
    require(rate == PROJECT_RATE, f"工程采样率不是 48 kHz：{rate}")
    target_seconds = max(0.0, float(frame)) / rate
    points = tempo_points(project)
    cursor, elapsed, bpm = 0.0, 0.0, points[0][1]
    for next_at, next_bpm in points[1:]:
        if next_at <= cursor + 1e-10:
            bpm = next_bpm
            continue
        segment_seconds = (next_at - cursor) * 60.0 / bpm
        if target_seconds <= elapsed + segment_seconds + 1e-12:
            return cursor + max(0.0, target_seconds - elapsed) * bpm / 60.0
        elapsed += segment_seconds
        cursor, bpm = next_at, next_bpm
    return cursor + max(0.0, target_seconds - elapsed) * bpm / 60.0


def clip_interval(project: dict[str, Any], clip: dict[str, Any]) -> tuple[int, int]:
    if clip.get("timebase") == "absolute":
        start = int(clip.get("absolute_frame_anchor", 0))
        duration = int(clip.get("absolute_duration_frames", 0))
        require(duration > 0, f"绝对定位片段缺少正帧长：{clip!r}")
        return start, start + duration
    start_qn = qn(clip.get("start"))
    end_qn = start_qn + qn(clip.get("length"))
    return frame_at_qn(project, start_qn), frame_at_qn(project, end_qn)


def clip_signature(clip: dict[str, Any] | None) -> dict[str, Any]:
    require(clip is not None, "音频片段缺失")
    keys = (
        "id", "track_id", "start", "length", "timebase", "asset_id",
        "source_start_frame", "source_end_frame", "loop", "gain",
        "source_offset", "absolute_frame_anchor", "absolute_duration_frames",
        "extensions",
    )
    return {key: clip.get(key) for key in keys}


def clip_identity_signature(clip: dict[str, Any] | None) -> dict[str, Any]:
    """Keep real clip/audio identity while omitting absolute-tempo display fields."""
    signature = clip_signature(clip)
    if clip is not None and clip.get("timebase") == "absolute":
        signature.pop("start", None)
        signature.pop("length", None)
    return signature


def asset_identity_signatures(project: dict[str, Any]) -> list[tuple[Any, ...]]:
    return sorted(
        (
            str(asset.get("id", "")), str(asset.get("uri", "")),
            str(asset.get("content_hash", "")).lower(),
            int(asset.get("sample_rate", 0)), int(asset.get("channels", 0)),
            int(asset.get("frames", 0)),
        )
        for asset in project.get("assets", [])
    )


def absolute_display_matches_tempo(
    project: dict[str, Any], clip: dict[str, Any] | None,
) -> bool:
    if clip is None:
        return False
    if clip.get("timebase") != "absolute":
        return True
    start_frame, end_frame = clip_interval(project, clip)
    start_qn = qn(clip.get("start"))
    end_qn = start_qn + qn(clip.get("length"))
    tolerance = max(bpm for _at, bpm in tempo_points(project)) / (
        60.0 * int(project.get("sample_rate", 0))
    ) + 1e-8
    return (
        abs(start_qn - qn_at_frame(project, start_frame)) <= tolerance and
        abs(end_qn - qn_at_frame(project, end_frame)) <= tolerance
    )


def absolute_interval_qn(project: dict[str, Any], clip: dict[str, Any]) -> float:
    start_frame, end_frame = clip_interval(project, clip)
    return qn_at_frame(project, end_frame) - qn_at_frame(project, start_frame)


def recipe_target_qn_matches_interval(
    recipe: Any, project: dict[str, Any], clip: dict[str, Any] | None,
) -> bool:
    if recipe is None:
        return True
    if not isinstance(recipe, dict) or clip is None:
        return False
    # Ratio/fixed-frame recipes derive this presentation value from the
    # absolute interval. Explicit beat-duration requests must retain their
    # requested QN even when the current tempo map makes them stale.
    if recipe.get("mode") not in ("ratio", "fixed-duration") or \
            clip.get("timebase") != "absolute" or recipe.get("target_qn") is None:
        return True
    try:
        return abs(float(recipe["target_qn"]) -
                   absolute_interval_qn(project, clip)) < 1e-8
    except (TypeError, ValueError):
        return False


def elastic_restore_source_asset_id(clip: dict[str, Any] | None) -> str:
    require(clip is not None, "Restore 前 baked clip 缺失")
    provenance = clip.get("divisi.elastic_edit")
    if not isinstance(provenance, dict):
        extensions = clip.get("extensions")
        provenance = extensions.get("divisi.elastic_edit") if isinstance(extensions, dict) else None
    require(isinstance(provenance, dict),
            f"Restore 前 public clip 没有 elastic provenance：{clip!r}")
    asset_id = str(provenance.get("source_asset_id", ""))
    require(asset_id, f"elastic provenance 缺少 retained source_asset_id：{provenance!r}")
    return asset_id


def restored_asset_matches(
    project: dict[str, Any], clip: dict[str, Any] | None,
    expected_asset_id: str, original_source: dict[str, Any],
) -> bool:
    if clip is None or str(clip.get("asset_id", "")) != expected_asset_id:
        return False
    restored_asset = asset_by_id(project, expected_asset_id)
    return (
        restored_asset is not None and
        str(restored_asset.get("content_hash", "")).lower() ==
        str(original_source.get("content_hash", "")).lower() and
        int(restored_asset.get("sample_rate", 0)) == int(original_source.get("sample_rate", 0)) and
        int(restored_asset.get("frames", 0)) == int(original_source.get("frames", 0)) and
        int(restored_asset.get("channels", 0)) == int(original_source.get("channels", 0))
    )


def restored_clip_matches_original_fields(
    project: dict[str, Any], clip: dict[str, Any] | None,
    original_signature: dict[str, Any], expected_asset_id: str,
) -> bool:
    if clip is None:
        return False
    actual = clip_signature(clip)
    expected = dict(original_signature)
    actual["asset_id"] = expected_asset_id
    expected["asset_id"] = expected_asset_id
    for signature in (actual, expected):
        if signature.get("extensions") in (None, {}):
            signature["extensions"] = {}
    absolute_coordinates_valid = absolute_display_matches_tempo(project, clip)
    if clip.get("timebase") == "absolute" and expected.get("timebase") == "absolute":
        actual.pop("start", None)
        actual.pop("length", None)
        expected.pop("start", None)
        expected.pop("length", None)
    return absolute_coordinates_valid and actual == expected


def set_entry(harness: ProductionHarness, object_name: str, text: str) -> None:
    # Entry.qml is read-only until Enter/double-click activates its named
    # .input TextInput; native TextField controls are already editable.
    try:
        harness.dbg("bounds", objectName=object_name + ".input")
        entry_input = object_name + ".input"
        harness.dbg("key", objectName=object_name, key="Enter")
    except Exception:
        entry_input = object_name
        harness.click(object_name)
    harness.dbg("key", objectName=entry_input, key="A", modifiers=["ctrl"])
    harness.dbg("key", objectName=entry_input, text=text)
    harness.dbg("key", objectName=entry_input, key="Enter")


def combo_state(harness: ProductionHarness, object_name: str) -> dict[str, Any]:
    return harness.read(object_name, "count", "currentIndex", "currentText")


def select_combo_index(
    harness: ProductionHarness, object_name: str, index: int, *, label: str,
) -> dict[str, Any]:
    before = combo_state(harness, object_name)
    count = int(before.get("count", 0))
    require(0 <= index < count,
            f"{label} 下拉项不足：index={index}, state={before!r}")
    current = int(before.get("currentIndex", -1))
    if current != index:
        harness.click(object_name)
        harness.dbg("key", objectName=object_name, key="Home")
        for _ in range(index):
            harness.dbg("key", objectName=object_name, key="Down")
        harness.dbg("key", objectName=object_name, key="Enter")
    after = harness.wait_for(label + " 下拉选择已显示", lambda: (
        state if int((state := combo_state(harness, object_name)).get("currentIndex", -1)) == index
        else None
    ))
    return after


def visible_text(harness: ProductionHarness, object_name: str) -> tuple[dict[str, Any], str]:
    box = harness.dbg("bounds", objectName=object_name)
    require(box.get("visible") is True, f"预期可见的中文控件未显示：{object_name}: {box!r}")
    values = harness.read(object_name, "text")
    text = next((str(values[key]) for key in ("text", "label", "display", "value")
                 if values.get(key) not in (None, "")), "")
    return values, text


def frame_tokens(text: str) -> set[int]:
    numbers = re.findall(r"\d[\d,， _]*", text)
    result: set[int] = set()
    for value in numbers:
        digits = re.sub(r"\D", "", value)
        if digits:
            result.add(int(digits))
    return result


def visible_qn_value(text: str, *, label: str) -> float:
    match = re.search(r"([0-9]+(?:[.,][0-9]+)?)\s*QN\b", text, re.IGNORECASE)
    require(match is not None, f"{label}: visible timing text lacks a QN extent: {text!r}")
    return float(match.group(1).replace(",", "."))


def assert_preview_frames(
    harness: ProductionHarness, start_frame: int, end_frame: int, *, label: str,
) -> dict[str, Any]:
    box = harness.dbg("bounds", objectName=STRETCH_ROOT + ".preview")
    require(box.get("visible") is True, f"{label}: 精确预览面板未显示：{box!r}")
    _, old_text = visible_text(harness, STRETCH_ROOT + ".oldTime")
    new_values, new_text = visible_text(harness, STRETCH_ROOT + ".newTime")
    shown = frame_tokens(new_text)
    require(start_frame in shown and end_frame in shown,
            f"{label} 预览未显示精确绝对帧端点 {start_frame}→{end_frame}："
            f"text={new_text!r}, values={new_values!r}")
    return {"preview_bounds": box, "new_time_values": new_values,
            "old_time": old_text, "new_time": new_text,
            "expected_start_frame": start_frame, "expected_end_frame": end_frame}


def read_wav_metrics(path: Path) -> dict[str, Any]:
    """Inspect a managed WAV with stdlib only; never opens an audio device."""
    raw = path.read_bytes()
    require(len(raw) >= 44 and raw[:4] == b"RIFF" and raw[8:12] == b"WAVE",
            f"处理后公开素材不是 RIFF/WAVE：{path}")
    fmt: tuple[int, int, int, int, int] | None = None
    pcm: memoryview | None = None
    offset = 12
    while offset + 8 <= len(raw):
        chunk_id = raw[offset:offset + 4]
        size = struct.unpack_from("<I", raw, offset + 4)[0]
        start, end = offset + 8, offset + 8 + size
        require(end <= len(raw), f"WAV 块越界：{path}, {chunk_id!r}")
        if chunk_id == b"fmt ":
            require(size >= 16, f"WAV fmt 块长度无效：{path}")
            audio_format, channels, rate, _byte_rate, align, bits = struct.unpack_from("<HHIIHH", raw, start)
            fmt = (audio_format, channels, rate, align, bits)
        elif chunk_id == b"data":
            pcm = memoryview(raw)[start:end]
        offset = end + (size & 1)
    require(fmt is not None and pcm is not None, f"WAV 缺少 fmt/data 块：{path}")
    audio_format, channels, rate, align, bits = fmt
    require(channels == 2 and align > 0 and bits in (16, 24, 32),
            f"WAV 音频格式无法安全分析：fmt={fmt!r}")
    require(audio_format in (1, 3), f"WAV 编码非 PCM / float：{fmt!r}")
    bytes_per_sample = bits // 8
    require(align == channels * bytes_per_sample and len(pcm) % align == 0,
            f"WAV blockAlign 与 data 长度不一致：fmt={fmt!r}, data={len(pcm)}")
    frames = len(pcm) // align
    require(frames > 0, f"WAV 素材无帧：{path}")

    peak = 0.0
    power = 0.0
    crossing_times: list[list[float]] = [[], []]
    first = frames // 5
    last = frames * 4 // 5
    previous = [0.0, 0.0]

    def sample_at(frame: int, channel: int) -> float:
        pos = frame * align + channel * bytes_per_sample
        if audio_format == 3 and bits == 32:
            return float(struct.unpack_from("<f", pcm, pos)[0])
        if bits == 16:
            return struct.unpack_from("<h", pcm, pos)[0] / 32768.0
        if bits == 24:
            value = int.from_bytes(pcm[pos:pos + 3], "little", signed=False)
            if value & 0x800000:
                value -= 0x1000000
            return value / 8388608.0
        return struct.unpack_from("<i", pcm, pos)[0] / 2147483648.0

    for frame in range(frames):
        values = [sample_at(frame, 0), sample_at(frame, 1)]
        for channel, value in enumerate(values):
            require(math.isfinite(value), f"WAV 含非有限 PCM：frame={frame}, channel={channel}")
            peak = max(peak, abs(value))
            power += value * value
            if first < frame < last and previous[channel] <= 0.0 < value:
                fraction = -previous[channel] / (value - previous[channel])
                crossing_times[channel].append(frame - 1 + fraction)
            previous[channel] = value
    frequencies = []
    for points in crossing_times:
        if len(points) < 3:
            frequencies.append(0.0)
        else:
            frequencies.append((len(points) - 1) * rate / (points[-1] - points[0]))
    return {
        "path": str(path), "sha256": hashlib.sha256(raw).hexdigest(),
        "format": audio_format, "channels": channels, "sample_rate": rate,
        "bits_per_sample": bits, "frames": frames,
        "peak": peak, "rms": math.sqrt(power / (frames * channels)),
        "central_zero_crossing_hz": frequencies,
    }


class StretchHarness(ProductionHarness):
    def __init__(self) -> None:
        super().__init__(phase="audio", midi_sender=ROOT / "tests/pipewire/audio_sender",
                         midi_duration_ms=10_000)
        previous_root = self.out
        retained_root = ROOT / "build" / "P3-join" / self.run_id
        retained_root.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        previous_root.rename(retained_root)

        def retained(path: Path) -> Path:
            return retained_root / path.relative_to(previous_root)

        self.out = retained_root
        self.private = retained(self.private)
        self.gateway_dir = retained(self.gateway_dir)
        self.gateway_socket = retained(self.gateway_socket)
        self.debug_socket = retained(self.debug_socket)
        self.log_path = retained(self.log_path)
        self.evidence_path = retained(self.evidence_path)
        for attr in (
            "midi_start_flag", "midi_stop_flag", "midi_stop_ack_flag",
            "xvfb_focus_info_file", "midi_sender_log", "fixture_path",
            "saved_project_path", "take_copy_path", "loop_demo_copy_path",
        ):
            setattr(self, attr, retained(getattr(self, attr)))
        self.evidence["isolation"]["home_and_xdg"] = str(self.private)
        self.evidence["isolation"]["gateway_socket"] = str(self.gateway_socket)
        self.fixture_frames = FIXTURE_FRAMES
        self.evidence["harness"] = "tests/workflow/p3_stretch.py"
        self.evidence["suite"] = "trusted local StretchEditor QHD black-box workflow"
        self.evidence["requested_phase"] = "p3-stretch"
        self.evidence["phases"] = ["private-demo", "visible-new", "visible-import",
                                    "visible-ratio", "visible-beat-refit", "visible-undo-redo",
                                    "visible-save-as-reopen", "visible-restore"]
        self.evidence["audio_devices"] = "private PipeWire graph only; no record/monitor/playback"
        self.flush()

    def stretch_state(self) -> dict[str, Any]:
        stats = self.dbg("stats", audioWorkspace=True)
        workspace = stats.get("audioWorkspace")
        state = workspace.get("audioBake") if isinstance(workspace, dict) else None
        require(isinstance(state, dict),
                f"DebugBridge stats 未公开只读 audioWorkspace.audioBake：{stats!r}")
        return state

    def tempo_map_editor(self) -> None:
        # StretchEditor is modal; close it through its visible Pad before
        # opening the independent tempo-map popup.
        self.close_stretch_dialog()
        box = self.wait_for("可见速度 / 拍号编辑入口", lambda: (
            item if (item := self.dbg("bounds", objectName="transport.timeSignature")).get("visible") is True
            and item.get("enabled") is True else None
        ))
        activation = self.dbg("key", objectName="transport.timeSignature", key="Enter")
        button_state = self.read("transport.timeSignature", "checked", "enabled")
        self.record("tempo_map_toggle_activated_via_visible_key", {
            "activation": activation, "button_state": button_state,
        })
        self.capture("p3-stretch-tempo-map-after-toggle")
        require(button_state.get("checked") is True,
                f"速度图按钮点击后没有显示已打开状态：{button_state!r}")

        def editor_controls() -> dict[str, Any] | None:
            close_box = self.dbg("bounds", objectName="tempoMap.close")
            type_box = self.dbg("bounds", objectName="tempoMap.type")
            if close_box.get("visible") is True and type_box.get("visible") is True:
                return {"close": close_box, "type": type_box}
            return None

        self.wait_for("速度 / 拍号编辑可见控件", editor_controls)
        self.record("visible_tempo_map_editor_opened", {"entry": box})

    def add_tempo_point(self, at_qn: float, bpm: float) -> dict[str, Any]:
        before_summary = self.sdk_summary(self.client, branch="main")
        prior = self.read_project()
        require(not any(abs(at - at_qn) < 1e-8 for at, _ in tempo_points(prior)),
                f"测试新工程意外已经有 QN {at_qn} 的速度点：{tempo_points(prior)!r}")
        self.tempo_map_editor()
        select_combo_index(self, "tempoMap.type", 0, label="速度图")
        select_combo_index(self, "tempoMap.positionMode", 0, label="QN 位置模式")
        set_entry(self, "tempoMap.position", str(at_qn))
        set_entry(self, "tempoMap.value", str(bpm))
        preview_entry = self.read("tempoMap.position", "display", "value")
        self.click("tempoMap.add")

        def added() -> dict[str, Any] | None:
            current = self.read_project()
            matches = [(at, value) for at, value in tempo_points(current)
                       if abs(at - at_qn) < 1e-8 and abs(value - bpm) < 1e-7]
            return current if matches else None

        project = self.wait_for(f"Session 确认真实速度点 QN {at_qn} / {bpm} BPM", added)
        summary = self.sdk_summary(self.client, branch="main")
        require(summary.get("revision") != before_summary.get("revision"),
                f"真实速度点没有产生新 Session 版本：before={before_summary!r}, after={summary!r}")
        node_name = f"tempoMap.node.tempo.{len(tempo_points(project)) - 1}"
        node_box = self.dbg("bounds", objectName=node_name)
        node_values = self.read(node_name, "atQN", "chosen")
        require(node_box.get("visible") is True and
                abs(float(node_values.get("atQN", -1)) - at_qn) < 1e-8,
                f"新速度点未出现在可见速度列表：{node_name}, {node_box!r}, {node_values!r}")
        self.record("visible_add_tempo_point", {
            "at_qn": at_qn, "bpm": bpm, "node": node_name, "node_values": node_values,
            "position_entry": preview_entry, "revision_before": before_summary.get("revision"),
            "revision_after": summary.get("revision"), "tempo_map": tempo_points(project),
        })
        self.click("tempoMap.close")
        return project

    def update_tempo_point(self, at_qn: float, bpm: float) -> dict[str, Any]:
        before_summary = self.sdk_summary(self.client, branch="main")
        before = self.read_project()
        index = next((i for i, (at, _value) in enumerate(tempo_points(before))
                      if abs(at - at_qn) < 1e-8), None)
        require(index is not None and index > 0,
                f"不能通过真实点列表定位 QN {at_qn} 的非首速度点：{tempo_points(before)!r}")
        self.tempo_map_editor()
        node_name = f"tempoMap.node.tempo.{index}"
        self.click(node_name)
        set_entry(self, "tempoMap.value", str(bpm))
        selected = self.read("tempoMap.position", "display", "value")
        self.click("tempoMap.update")

        def updated() -> dict[str, Any] | None:
            current = self.read_project()
            if any(abs(at - at_qn) < 1e-8 and abs(value - bpm) < 1e-7
                   for at, value in tempo_points(current)):
                return current
            return None

        project = self.wait_for(f"Session 确认 QN {at_qn} 速度点更新到 {bpm} BPM", updated)
        summary = self.sdk_summary(self.client, branch="main")
        require(summary.get("revision") != before_summary.get("revision"),
                f"速度点更新没有提交新版本：before={before_summary!r}, after={summary!r}")
        node_values = self.read(node_name, "atQN", "chosen")
        node_box = self.dbg("bounds", objectName=node_name)
        require(node_box.get("visible") is True and
                abs(float(node_values.get("atQN", -1)) - at_qn) < 1e-8 and
                node_values.get("chosen") is True,
                f"更新后可见速度点状态与提交不符：{node_name}, {node_values!r}")
        self.record("visible_update_tempo_point", {
            "at_qn": at_qn, "bpm": bpm, "node": node_name, "node_values": node_values,
            "selected_position": selected, "revision_before": before_summary.get("revision"),
            "revision_after": summary.get("revision"), "tempo_map": tempo_points(project),
        })
        self.click("tempoMap.close")
        return project

    def set_text125(self) -> dict[str, Any]:
        self.click("display.settings")
        self.wait_for("真实显示设置控件", lambda: (
            item if (item := self.dbg("bounds", objectName="display.scale")).get("visible") is True
            else None
        ))
        initial = self.read("display.scale", "value", "display")
        percent = int(initial.get("value", -1))
        require(85 <= percent <= 140 and (125 - percent) % 5 == 0,
                f"显示设置当前百分比无法通过 5% 可见步进到达 125：{initial!r}")
        adjustments: list[dict[str, Any]] = []
        while percent != 125:
            next_percent = percent + (5 if percent < 125 else -5)
            button = "display.plus" if next_percent > percent else "display.minus"
            self.click(button)
            state = self.wait_for(f"可见显示控件提交 {next_percent}%", lambda: (
                values if int((values := self.read("display.scale", "value")).get("value", -1))
                == next_percent else None
            ))
            adjustments.append({"button": button, "state": state})
            percent = next_percent
        scale_box = self.dbg("bounds", objectName="display.scale")
        scale_values = self.read("display.scale", "value", "display")
        require(scale_box.get("visible") is True and
                str(scale_values.get("value", "")) == "125" and
                str(scale_values.get("display", "")) == "125%",
                f"实际文字大小控件没有显示 125%：{scale_box!r}, {scale_values!r}")
        self.record("visible_display_scale_set_to_125", {
            "initial": initial, "adjustments": adjustments, "scale_control": scale_values,
        })
        self.capture("p3-stretch-qhd-text125-display")
        self.dbg("key", objectName="display.scale", key="Escape")
        return {"percent": 125, "scale_control": scale_values}

    def stretch_dialog_visible(self) -> bool:
        try:
            close_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".close")
            mode_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".mode")
        except Exception:
            return False
        return close_box.get("visible") is True and mode_box.get("visible") is True

    def open_stretch_dialog(self) -> dict[str, Any]:
        if not self.stretch_dialog_visible():
            self.click(STRETCH_ROOT + ".open")

        def visible_controls() -> dict[str, Any] | None:
            close_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".close")
            mode_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".mode")
            if close_box.get("visible") is True and mode_box.get("visible") is True:
                return {"close": close_box, "mode": mode_box}
            return None

        return self.wait_for("StretchEditor 中文弹窗控件可见", visible_controls)

    def close_stretch_dialog(self) -> dict[str, Any] | None:
        if not self.stretch_dialog_visible():
            return None
        self.click(STRETCH_ROOT + ".close")
        return self.wait_for("通过可见关闭 Pad 关闭 StretchEditor 弹窗", lambda: (
            True if not self.stretch_dialog_visible() else None
        ), timeout=5)

    def open_editor_and_stretch(self, project: dict[str, Any], clip: dict[str, Any]) -> dict[str, Any]:
        editor = self.open_audio_editor(project, clip)
        require(editor.get("validSource") is True and editor.get("validAudioTrack") is True and
                editor.get("assetId") == clip.get("asset_id") and
                int(editor.get("sourceRate", 0)) == FIXTURE_RATE and
                int(editor.get("projectRate", 0)) == PROJECT_RATE and
                int(editor.get("totalFrames", 0)) == FIXTURE_FRAMES,
                f"AudioEditor 未显示生成的 44.1→48 kHz WAV / 当前片段：{editor!r}, clip={clip!r}")
        source_asset = asset_by_id(project, str(clip.get("asset_id", "")))
        require(source_asset is not None, f"AudioEditor 的 public source asset 缺失：{clip!r}")
        def source_waveform_ready() -> dict[str, Any] | None:
            values = self.read(
                AUDIO_EDITOR, "peaksForCurrentSource", "peakStatus", "assetContentHash",
                "assetId", "sourceRate", "projectRate", "totalFrames",
                "waveformSourceKey", "peaksAssetKey",
            )
            waveform_state = self.read(
                WAVEFORM, "hasPeaks", "sourceFrames", "sourceSampleRate", "sourceKey",
                "peaksSourceKey", "peaksFirstFrame", "peaksFrameCount",
                "peaksSourceFrameCount", "peaksSourceSampleRate",
            )
            if (values.get("peaksForCurrentSource") is True and
                    str(values.get("peakStatus", "")).startswith("真实源波形") and
                    values.get("assetId") == clip.get("asset_id") and
                    str(values.get("assetContentHash", "")).lower() ==
                    str(source_asset.get("content_hash", "")).lower() and
                    waveform_state.get("hasPeaks") is True and
                    int(waveform_state.get("sourceFrames", 0)) == FIXTURE_FRAMES and
                    int(waveform_state.get("sourceSampleRate", 0)) == FIXTURE_RATE and
                    waveform_state.get("sourceKey") == waveform_state.get("peaksSourceKey") and
                    int(waveform_state.get("peaksFirstFrame", -1)) == 0 and
                    int(waveform_state.get("peaksFrameCount", 0)) == FIXTURE_FRAMES and
                    int(waveform_state.get("peaksSourceFrameCount", 0)) == FIXTURE_FRAMES and
                    int(waveform_state.get("peaksSourceSampleRate", 0)) == FIXTURE_RATE):
                return {"editor": values, "waveform": waveform_state}
            return None

        waveform = self.wait_for(
            "AudioEditor 真实波形峰值完成", source_waveform_ready, timeout=30)
        self.record("visible_original_source_waveform", {
            "clip_id": clip.get("id"), "asset_id": source_asset.get("id"),
            "asset_hash": source_asset.get("content_hash"), "waveform_read": waveform,
        })
        self.open_stretch_dialog()
        state = self.stretch_state()
        require(state.get("clip_id") == clip.get("id"),
                f"StretchEditor 未绑定当前公开音频片段：{state!r}")
        self.capture("p3-stretch-editor-opened-text125")
        return editor

    def assert_waveform_refreshed(
        self, clip_id: str, *, asset: dict[str, Any], label: str,
    ) -> dict[str, Any]:
        expected_frames = int(asset.get("frames", 0))
        expected_rate = int(asset.get("sample_rate", 0))

        def ready() -> dict[str, Any] | None:
            values = self.read(
                AUDIO_EDITOR, "assetId", "assetContentHash", "sourceRate", "projectRate",
                "totalFrames", "sourceStart", "sourceEnd", "peaksForCurrentSource",
                "waveformSourceKey", "peaksAssetKey", "peakStatus",
            )
            waveform_state = self.read(
                WAVEFORM, "sourceFrames", "sourceSampleRate", "hasPeaks", "sourceKey",
                "peaksSourceKey", "peaksFirstFrame", "peaksFrameCount",
                "peaksSourceFrameCount", "peaksSourceSampleRate",
            )
            if (values.get("assetId") == asset.get("id") and
                    str(values.get("assetContentHash", "")).lower() == str(asset.get("content_hash", "")).lower() and
                    int(values.get("sourceRate", 0)) == expected_rate and
                    int(values.get("projectRate", 0)) == PROJECT_RATE and
                    int(values.get("totalFrames", 0)) == expected_frames and
                    abs(float(values.get("sourceStart", -1))) < 0.5 and
                    abs(float(values.get("sourceEnd", -1)) - expected_frames) < 0.5 and
                    values.get("peaksForCurrentSource") is True and
                    str(values.get("peakStatus", "")).startswith("真实源波形") and
                    str(values.get("peaksAssetKey", "")) == str(values.get("waveformSourceKey", "")) and
                    int(waveform_state.get("sourceFrames", 0)) == expected_frames and
                    int(waveform_state.get("sourceSampleRate", 0)) == expected_rate and
                    waveform_state.get("hasPeaks") is True and
                    waveform_state.get("sourceKey") == waveform_state.get("peaksSourceKey") and
                    int(waveform_state.get("peaksFirstFrame", -1)) == 0 and
                    int(waveform_state.get("peaksFrameCount", 0)) == expected_frames and
                    int(waveform_state.get("peaksSourceFrameCount", 0)) == expected_frames and
                    int(waveform_state.get("peaksSourceSampleRate", 0)) == expected_rate):
                return {"editor": values, "waveform": waveform_state}
            return None

        try:
            state = self.wait_for(
                f"{label}: real waveform and metadata refreshed for baked clip {clip_id}",
                ready, timeout=40)
        except TimeoutError as error:
            try:
                editor_state = self.read(
                    AUDIO_EDITOR, "validSource", "validAudioClip", "validAudioTrack",
                    "assetId", "assetContentHash", "sourceRate", "projectRate", "totalFrames",
                    "sourceStart", "sourceEnd", "regionStartFrame", "regionEndFrame",
                    "pendingRange", "operationPending", "peaksPending",
                    "peakRequestId", "peakRequestAssetKey", "requestedPeaksAssetKey",
                    "peaksForCurrentSource", "peaksFirstFrame", "peaksFrameCount",
                    "peaksSourceSampleRate", "peaksSourceFrameCount",
                    "peakStatus", "waveformSourceKey", "peaksAssetKey",
                )
            except Exception as read_error:
                editor_state = {"read_error": str(read_error)}
            try:
                waveform_state = self.read(
                    WAVEFORM, "hasPeaks", "sourceFrames", "sourceSampleRate", "sourceKey",
                    "peaksSourceKey", "peaksFirstFrame", "peaksFrameCount",
                    "peaksSourceFrameCount", "peaksSourceSampleRate",
                )
                waveform_box = self.dbg("bounds", objectName=WAVEFORM)
            except Exception as read_error:
                waveform_state = {"read_error": str(read_error)}
                waveform_box = {}
            diagnostic = {
                "expected_asset": asset, "expected_frames": expected_frames,
                "expected_rate": expected_rate, "audioEditor": editor_state,
                "waveform": waveform_state, "waveform_bounds": waveform_box,
                "audioBakeState": self.stretch_state(),
                "wait_failure": str(error),
            }
            self.record("waveform_refresh_timeout_diagnostic:" + label, diagnostic)
            self.capture("p3-stretch-" + label + "-waveform-refresh-timeout")
            raise TimeoutError(
                f"{label}: visible waveform/metadata did not refresh; diagnostic={diagnostic!r}"
            ) from error
        box = self.dbg("bounds", objectName=WAVEFORM)
        require(box.get("visible") is True and box.get("enabled") is True,
                f"{label}: refreshed waveform is not a usable visible control: {box!r}")
        self.capture("p3-stretch-" + label + "-waveform-refreshed")
        self.record("visible_waveform_and_metadata_refreshed:" + label, {
            "clip_id": clip_id, "asset_id": asset.get("id"), "asset_hash": asset.get("content_hash"),
            "frames": expected_frames, "sample_rate": expected_rate,
            "waveform_bounds": box, "state": state,
        })
        return state

    def assert_baked_clip(
        self, *, clip_id: str, source_asset: dict[str, Any], expected_start: int,
        expected_end: int, expected_mode: str, expected_qn: float | None,
        label: str,
    ) -> tuple[dict[str, Any], dict[str, Any], dict[str, Any]]:
        summary, project, meta = self.snapshot("stretch-" + label)
        clip = clip_by_id(project, clip_id)
        require(clip is not None, f"{label}: public project lost the audio clip")
        start, end = clip_interval(project, clip)
        require(clip.get("timebase") == "absolute" and start == expected_start and end == expected_end,
                f"{label}: baked absolute frame extent is wrong: expected=({expected_start},{expected_end}), "
                f"actual=({start},{end}), clip={clip!r}")
        require(int(clip.get("absolute_frame_anchor", -1)) == expected_start and
                int(clip.get("absolute_duration_frames", 0)) == expected_end - expected_start,
                f"{label}: public clip absolute anchor/duration mismatch: {clip!r}")
        processed = asset_by_id(project, str(clip.get("asset_id", "")))
        require(processed is not None and processed.get("id") != source_asset.get("id"),
                f"{label}: bake did not produce a distinct managed audio asset: clip={clip!r}")
        require(int(processed.get("sample_rate", 0)) == PROJECT_RATE and
                int(processed.get("frames", 0)) == expected_end - expected_start and
                int(processed.get("channels", 0)) == 2,
                f"{label}: processed asset public metadata is wrong: {processed!r}")
        original = asset_by_id(project, str(source_asset.get("id", "")))
        require(original is not None and
                str(original.get("content_hash", "")).lower() == str(source_asset.get("content_hash", "")).lower() and
                int(original.get("sample_rate", 0)) == FIXTURE_RATE and
                int(original.get("frames", 0)) == FIXTURE_FRAMES,
                f"{label}: the immutable original source asset was lost or altered: {original!r}")
        state = self.stretch_state()
        require(state.get("busy") is False and state.get("job_clip_id", "") == "",
                f"{label}: worker 完成后仍暴露活动 job_clip_id：{state!r}")
        recipe = state.get("recipe")
        require(isinstance(recipe, dict) and recipe.get("mode") == expected_mode,
                f"{label}: public audioBake recipe mode mismatch: {state!r}")
        require(int(recipe.get("source_frames", -1)) ==
                round(FIXTURE_FRAMES * PROJECT_RATE / FIXTURE_RATE),
                f"{label}: recipe no longer refers to the unbaked 48 kHz source frames: {recipe!r}")
        require(int(recipe.get("target_frames", -1)) == expected_end - expected_start,
                f"{label}: recipe target frame metadata disagrees with clip: {recipe!r}")
        if expected_qn is not None:
            require(abs(float(recipe.get("target_qn", -1)) - expected_qn) < 1e-8,
                    f"{label}: recipe lost its explicit musical QN target: {recipe!r}")
        self.open_stretch_dialog()
        status_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".status")
        status_values = self.read(STRETCH_ROOT + ".status", "text")
        error_values = self.read(STRETCH_ROOT + ".error", "text")
        require(status_box.get("visible") is True and status_values.get("text"),
                f"{label}: 成功 bake 没有可见状态说明：{status_box!r}, {status_values!r}")
        require(not error_values.get("text") and not state.get("error"),
                f"{label}: bake 状态仍报告错误：{error_values!r}, {state!r}")
        require(state.get("restore_available") is True,
                f"{label}: baked source no longer exposes safe restore: {state!r}")
        self.record("public_absolute_stretch_metadata:" + label, {
            "revision": summary.get("revision"), "project_snapshot": meta["snapshot"],
            "clip": clip, "interval": {"start_frame": start, "end_frame": end},
            "processed_asset": processed, "retained_original_asset": original,
            "audioBakeState": state,
        })
        waveform = self.assert_waveform_refreshed(clip_id, asset=processed, label=label)
        return project, clip, {"asset": processed, "audioBakeState": state,
                               "waveform": waveform, "revision": summary.get("revision")}

    def submit_bake(
        self, *, mode: str, value: str, source_asset: dict[str, Any],
        expected_start: int, expected_end: int,
        expected_qn: float | None, label: str, allow_cancel: bool = False,
    ) -> tuple[dict[str, Any], dict[str, Any], dict[str, Any]]:
        before_summary = self.sdk_summary(self.client, branch="main")
        before_project = self.read_project()
        before_clip = clip_by_id(before_project, str(self.stretch_state().get("clip_id", "")))
        require(before_clip is not None, f"{label}: no selected public clip before stretch")
        before_signature = clip_signature(before_clip)
        state_before = self.stretch_state()
        require(state_before.get("available") is True,
                f"{label}: optional trusted stretch processor is unavailable: {state_before!r}")
        mode_state = select_combo_index(self, STRETCH_ROOT + ".mode", 0 if mode == "ratio" else 2,
                                        label="拉伸模式：" + mode)
        field = STRETCH_ROOT + (".ratio" if mode == "ratio" else ".targetQn")
        set_entry(self, field, value)
        visible_target = self.read(field, "text").get("text", "")
        require(abs(float(visible_target) - float(value)) < 1e-8,
                f"{label}: 可见目标输入没有保留真实操作值：field={field}, value={visible_target!r}")
        expected_source_frames = round(
            int(source_asset.get("frames", 0)) * PROJECT_RATE /
            int(source_asset.get("sample_rate", 0)))
        source_values, source_text = visible_text(self, STRETCH_ROOT + ".sourceLength")
        require(int(source_asset.get("sample_rate", 0)) == FIXTURE_RATE and
                expected_source_frames == round(FIXTURE_FRAMES * PROJECT_RATE / FIXTURE_RATE) and
                expected_source_frames in frame_tokens(source_text),
                f"{label}: 44.1→48 kHz 源基准工程帧没有体现在可见预览："
                f"asset={source_asset!r}, text={source_text!r}, values={source_values!r}")
        preview = assert_preview_frames(self, expected_start, expected_end, label=label)
        self.record("stretch_exact_visible_preview:" + label, {
            "mode": mode, "mode_control": mode_state, "value": value, "preview": preview,
            "audioBakeState_before": state_before,
        })
        revision_before_apply = str(before_summary.get("revision", ""))
        self.click(STRETCH_ROOT + ".apply")
        self.capture("p3-stretch-" + label + "-submitted")

        cancel_record: dict[str, Any] = {"requested": False, "available": False}
        if allow_cancel:
            deadline = time.monotonic() + 1.5
            while time.monotonic() < deadline:
                try:
                    live_state = self.stretch_state()
                    cancel_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".cancel")
                except Exception:
                    break
                if live_state.get("busy") is True:
                    require(str(live_state.get("job_clip_id", "")) == str(before_clip.get("id", "")),
                            f"{label}: busy/cancel 状态没有绑定到实际 bake 目标片段：{live_state!r}")
                    status_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".progressLabel")
                    progress_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".progress")
                    status_text = self.read(STRETCH_ROOT + ".progressLabel", "text").get("text", "")
                    progress_values = self.read(STRETCH_ROOT + ".progress", "value")
                    require(status_box.get("visible") is True and status_text and
                            progress_box.get("visible") is True,
                            f"{label}: busy 状态未在 QML 显示状态和进度："
                            f"status={status_box!r}/{status_text!r}, progress={progress_box!r}")
                    cancel_record = {
                        "requested": True,
                        "available": live_state.get("cancellable") is True and
                                     cancel_box.get("visible") is True and
                                     cancel_box.get("enabled") is True,
                        "state": live_state, "control": cancel_box,
                        "visible_feedback": {
                            "status": status_text, "status_bounds": status_box,
                            "progress": progress_values, "progress_bounds": progress_box,
                        },
                    }
                    if cancel_record["available"]:
                        self.click(STRETCH_ROOT + ".cancel")
                        cancel_record["clicked"] = True
                    break
                if live_state.get("busy") is not True:
                    break
                time.sleep(0.03)
        if allow_cancel and not cancel_record.get("clicked"):
            gap = {"item": "stretch_cancel_window", "status": "NOT_MEASURED",
                   "reason": "取消控件在受限时间内未达到 busy+cancellable+enabled。"}
            cancel_record["unmeasured_gap"] = gap
            self.evidence["evidence_gaps"].append(gap)
            self.record("stretch_cancel_unmeasured_gap:" + label, gap)
        if cancel_record.get("clicked"):
            self.wait_for("取消非破坏性拉伸任务结束", lambda: (
                current if (current := self.stretch_state()).get("busy") is False else None
            ), timeout=12)
            cancel_record["worker_stopped"] = True

        outcome_project = self.read_project()
        outcome_clip = clip_by_id(outcome_project, str(before_clip.get("id", "")))
        outcome_summary = self.sdk_summary(self.client, branch="main")
        if cancel_record.get("clicked") and outcome_clip is not None and \
                outcome_clip.get("asset_id") == before_clip.get("asset_id"):
            require(str(outcome_summary.get("revision", "")) == revision_before_apply,
                    f"取消拉伸仍提交了 Session 版本：before={revision_before_apply}, "
                    f"after={outcome_summary.get('revision')!r}")
            require(clip_signature(outcome_clip) == before_signature,
                    f"取消拉伸改变了原片段：before={before_signature!r}, after={clip_signature(outcome_clip)!r}")
            state_after_cancel = self.stretch_state()
            require(state_after_cancel.get("job_clip_id", "") == "" and
                    state_after_cancel.get("recipe") == state_before.get("recipe") and
                    state_after_cancel.get("restore_available") == state_before.get("restore_available"),
                    f"取消拉伸覆写了 job 绑定 / 已发布 recipe / restore 状态："
                    f"before={state_before!r}, after={state_after_cancel!r}")
            cancel_record["audioBakeState_before"] = state_before
            cancel_record["audioBakeState_after"] = state_after_cancel
            cancel_record["confirmed_no_commit"] = True
            self.record("stretch_cancel_confirmed_no_commit:" + label, cancel_record)
            # Retry the same visible action so the main proof still includes a
            # successful ratio/beat render after exercising cancellation.
            self.click(STRETCH_ROOT + ".apply")
            self.capture("p3-stretch-" + label + "-retry-after-cancel")
        elif cancel_record.get("clicked"):
            cancel_record["confirmed_no_commit"] = False
            cancel_record["cancel_raced_with_commit"] = (
                outcome_clip is not None and outcome_clip.get("asset_id") != before_clip.get("asset_id"))
            self.record("stretch_cancel_raced_with_completion:" + label, cancel_record)

        self.wait_for(label + " visible UI stretch commit in public project", lambda: (
            project if (project := self.read_project()) and
            (clip := clip_by_id(project, str(before_clip.get("id", "")))) is not None and
            clip.get("asset_id") != before_clip.get("asset_id")
            else None
        ), timeout=120)
        after_summary, after_project, meta = self.snapshot("stretch-" + label + "-committed")
        require(after_summary.get("revision") != before_summary.get("revision"),
                f"{label}: successful stretch did not change the public Session head")
        after_clip = clip_by_id(after_project, str(before_clip.get("id", "")))
        require(after_clip is not None, f"{label}: public clip vanished after stretch")
        start, end = clip_interval(after_project, after_clip)
        require((start, end) == (expected_start, expected_end),
                f"{label}: committed public frames differ from visible preview: "
                f"expected=({expected_start},{expected_end}), actual=({start},{end}), clip={after_clip!r}")
        self.record("stretch_session_commit:" + label, {
            "revision_before": before_summary.get("revision"),
            "revision_after": after_summary.get("revision"),
            "source_clip_before": before_signature, "clip_after": after_clip,
            "public_snapshot": meta["snapshot"], "cancel_probe": cancel_record,
        })
        self.wait_for(label + " audioBake worker 已完成发布", lambda: (
            state if (state := self.stretch_state()).get("busy") is False else None
        ), timeout=30)
        project, baked_clip, result = self.assert_baked_clip(
            clip_id=str(before_clip.get("id")), source_asset=source_asset,
            expected_start=expected_start, expected_end=expected_end,
            expected_mode=mode, expected_qn=expected_qn, label=label,
        )
        return project, baked_clip, result


    def save_as_and_reopen(self, target: Path, *, label: str) -> dict[str, Any]:
        save_result = self.save_as_copy_via_gui(target)
        saved_summary, saved_project, saved_meta = self.snapshot(label + "-saved")
        saved_id = str(saved_project.get("id", ""))
        saved_revision = str(saved_summary.get("revision", ""))
        require(saved_id and saved_revision, f"{label}: Save As 缺少可验证的工程身份 / 版本")

        spacer = self.confirm_new_project(saved_id, evidence_prefix=label + "-spacer")
        spacer_summary = self.sdk_summary(self.client, branch="main")
        old_client = self.client
        require(old_client is not None and old_client.client_id and old_client.session_id,
                f"{label}: Open saved clone 缺少旧 Gateway session identity")
        old_client_id, old_session_id = old_client.client_id, old_client.session_id
        self.trigger_project_action("open")
        self.wait_for(label + ": Open Project 路径控件可见", lambda: (
            item if (item := self.dbg("bounds", objectName="source.path")).get("visible") is True
            and item.get("enabled") is True else None
        ))
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(target))
        typed = self.read("source.path", "text")
        require(typed.get("text") == str(target), f"{label}: Open 未输入准确 Save As 路径：{typed!r}")
        self.click("source.submit")

        def opened_ui() -> dict[str, Any] | None:
            stats = self.dbg("stats")
            project_stats = stats.get("controller", {}).get("project", {})
            revision = str(project_stats.get("revisionId", ""))
            project_id = str(project_stats.get("projectId", project_stats.get("id", "")))
            if (project_stats.get("loading") is False and revision == saved_revision and
                    (project_id == saved_id or str(project_stats.get("projectName", "")))):
                return {"project": project_stats, "stats": stats}
            return None

        opened = self.wait_for(label + ": Open 加载确切保存版本", opened_ui, timeout=45)
        ui_path = self.current_project_path_via_open_dialog()
        require(ui_path == target.resolve(), f"{label}: Open 实际路径不符：{ui_path} != {target.resolve()}")
        self.reconnect_gateway_after_project_replacement(
            action=label + "-open-saved-clone",
            previous_project_id=str(spacer.get("id", "")),
            previous_revision=str(spacer_summary.get("revision", "")),
            old_client_id=old_client_id, old_session_id=old_session_id,
            expected_project_id=saved_id, expected_revision=saved_revision,
            require_project_id_change=True, project_stats=opened["project"],
        )
        reopened_summary, reopened_project, reopened_meta = self.snapshot(label + "-reopened")
        self.record(label + "-save-as-reopen", {
            "target": str(target), "typed_path": typed.get("text"),
            "opened_ui_path": str(ui_path), "save_result": save_result,
            "spacer_project_id": spacer.get("id"),
            "saved_project_id": saved_id, "saved_revision": saved_revision,
            "reopened_project_id": reopened_project.get("id"),
            "reopened_revision": reopened_summary.get("revision"),
            "saved_snapshot": saved_meta["snapshot"],
            "reopened_snapshot": reopened_meta["snapshot"],
        })
        self.capture(label + "-reopened")
        return {
            "save_result": save_result, "saved_summary": saved_summary,
            "saved_project": saved_project, "saved_meta": saved_meta,
            "reopened_summary": reopened_summary, "reopened_project": reopened_project,
            "reopened_meta": reopened_meta, "spacer": spacer,
            "opened_ui_path": ui_path, "typed_path": typed.get("text"),
        }

    def probe_stale_result(
        self, clip: dict[str, Any], source_asset: dict[str, Any],
        start_frame: int, source_project_frames: int,
    ) -> tuple[dict[str, Any], bool]:
        before_summary = self.sdk_summary(self.client, branch="main")
        before_project = self.read_project()
        before_clip = clip_by_id(before_project, str(clip.get("id", "")))
        require(before_clip is not None, "stale probe 开始前 public source clip 缺失")
        before_signature = clip_signature(before_clip)
        before_asset_ids = sorted(str(asset.get("id", "")) for asset in before_project.get("assets", []))
        before_asset_signatures = asset_identity_signatures(before_project)
        before_state = self.stretch_state()
        require(before_state.get("available") is True,
                f"stale probe 缺少受信任的离线处理器：{before_state!r}")
        self.record("stale_probe_initial_public_state", {
            "clip": before_signature, "asset_ids": before_asset_ids,
            "audioBakeState": before_state,
        })
        self.open_stretch_dialog()

        select_combo_index(self, STRETCH_ROOT + ".mode", 0, label="stale probe 长度倍率模式")
        set_entry(self, STRETCH_ROOT + ".ratio", "2.0")
        stale_end = start_frame + source_project_frames * 2
        preview = assert_preview_frames(self, start_frame, stale_end, label="stale-result-ratio-2")
        source_values, source_text = visible_text(self, STRETCH_ROOT + ".sourceLength")
        require(source_project_frames in frame_tokens(source_text),
                f"stale probe 的 UI 源基准不是 44.1→48 kHz 工程帧：{source_text!r}")
        self.click(STRETCH_ROOT + ".apply")

        outcome_state: dict[str, Any] = {}
        outcome_project: dict[str, Any] = {}
        outcome_summary: dict[str, Any] = {}
        outcome_clip: dict[str, Any] | None = None
        saw_busy = False
        deadline = time.monotonic() + 8.0
        while time.monotonic() < deadline:
            outcome_state = self.stretch_state()
            if outcome_state.get("busy") is True:
                saw_busy = True
                break
            outcome_project = self.read_project()
            outcome_clip = clip_by_id(outcome_project, str(clip.get("id", "")))
            outcome_summary = self.sdk_summary(self.client, branch="main")
            if (outcome_clip is not None and outcome_clip.get("asset_id") != before_clip.get("asset_id")) or \
                    outcome_state.get("error"):
                break
            time.sleep(0.05)

        if saw_busy:
            state_before_close = self.stretch_state()
            still_busy = state_before_close.get("busy") is True
            if still_busy:
                require(str(state_before_close.get("job_clip_id", "")) == str(clip.get("id", "")),
                        f"stale worker 的 job_clip_id 未绑定目标片段：{state_before_close!r}")
                progress_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".progress")
                progress_label_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".progressLabel")
                progress_label = self.read(STRETCH_ROOT + ".progressLabel", "text").get("text", "")
                cancel_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".cancel")
                require(progress_box.get("visible") is True and
                        progress_label_box.get("visible") is True and progress_label,
                        f"stale render busy 时没有可见进度/状态："
                        f"{progress_box!r}, {progress_label_box!r}, {progress_label!r}")
                stale_busy_feedback = {
                    "progress": self.read(STRETCH_ROOT + ".progress", "value"),
                    "progress_bounds": progress_box, "status": progress_label,
                    "status_bounds": progress_label_box, "cancel": cancel_box,
                }
            self.close_stretch_dialog()
            still_busy = self.stretch_state().get("busy") is True
            if still_busy:
                # Commit a real tempo-map mutation while the frozen render is
                # busy. The worker must reject its old expected head, not publish.
                project_with_new_head = self.update_tempo_point(7.0, 81.0)
                map_summary = self.sdk_summary(self.client, branch="main")
                require(any(abs(at - 7.0) < 1e-8 and abs(bpm - 81.0) < 1e-8
                            for at, bpm in tempo_points(project_with_new_head)),
                        f"stale probe 没有通过真实速度图 UI 改变工程 head：{tempo_points(project_with_new_head)!r}")
                self.wait_for("过期渲染结束且没有发布结果", lambda: (
                    state if (state := self.stretch_state()).get("busy") is False else None
                ), timeout=45)
                outcome_summary = self.sdk_summary(self.client, branch="main")
                outcome_project = self.read_project()
                outcome_clip = clip_by_id(outcome_project, str(clip.get("id", "")))
                outcome_state = self.stretch_state()
                error_text = str(outcome_state.get("error", ""))
                stale_error = any(marker in error_text.lower()
                                  for marker in ("过期", "版本", "stale", "revision"))
                current_asset_ids = sorted(str(asset.get("id", ""))
                                           for asset in outcome_project.get("assets", []))
                current_asset_signatures = asset_identity_signatures(outcome_project)
                outcome_recipe = outcome_state.get("recipe")
                before_recipe = before_state.get("recipe")
                recipe_fields = ("mode", "source_frames", "target_frames")
                recipe_base_preserved = (
                    (outcome_recipe is None and before_recipe is None) or
                    (isinstance(outcome_recipe, dict) and isinstance(before_recipe, dict) and
                     all(outcome_recipe.get(key) == before_recipe.get(key) for key in recipe_fields))
                )
                recipe_target_qn_matches = (
                    recipe_target_qn_matches_interval(before_recipe, before_project, before_clip) and
                    recipe_target_qn_matches_interval(outcome_recipe, outcome_project, outcome_clip)
                )
                stale_checks = {
                    "clip_unchanged": outcome_clip is not None and
                                      clip_identity_signature(outcome_clip) ==
                                      clip_identity_signature(before_clip),
                    "tempo_derived_display_matches":
                        absolute_display_matches_tempo(outcome_project, outcome_clip),
                    "head_unchanged_since_tempo_commit":
                        outcome_summary.get("revision") == map_summary.get("revision"),
                    "assets_unchanged": current_asset_ids == before_asset_ids and
                                        current_asset_signatures == before_asset_signatures,
                    "recipe_request_fields_preserved": recipe_base_preserved,
                    "recipe_target_qn_matches_current_map": recipe_target_qn_matches,
                    "job_released": outcome_state.get("job_clip_id", "") == "",
                    "stale_error": stale_error,
                }
                stale_rejected = all(stale_checks.values())
                self.record("stale_result_public_guard_checks", {
                    "checks": stale_checks, "recipe_before": before_recipe,
                    "recipe_after": outcome_recipe,
                    "clip_before": before_signature,
                    "clip_after": clip_signature(outcome_clip),
                    "asset_signatures_before": before_asset_signatures,
                    "asset_signatures_after": current_asset_signatures,
                    "derived_target_qn_before_after": (
                        before_recipe.get("target_qn") if isinstance(before_recipe, dict) else None,
                        outcome_recipe.get("target_qn") if isinstance(outcome_recipe, dict) else None,
                    ),
                    "expected_target_qn_before_after": (
                        absolute_interval_qn(before_project, before_clip)
                        if before_clip.get("timebase") == "absolute" else None,
                        absolute_interval_qn(outcome_project, outcome_clip)
                        if outcome_clip is not None and outcome_clip.get("timebase") == "absolute" else None,
                    ),
                })
                if stale_rejected:
                    self.open_stretch_dialog()
                    error_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".error")
                    status_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".status")
                    error_ui = self.read(STRETCH_ROOT + ".error", "text").get("text", "")
                    status_ui = self.read(STRETCH_ROOT + ".status", "text").get("text", "")
                    require(error_box.get("visible") is True and
                            any(marker in error_ui.lower()
                                for marker in ("过期", "版本", "stale", "revision")) and
                            status_box.get("visible") is True and status_ui,
                            f"丢弃 stale 结果没有在中文 UI 报告错误 / 状态："
                            f"error={error_box!r}/{error_ui!r}, status={status_box!r}/{status_ui!r}")
                    self.record("stale_bake_result_dropped_after_visible_head_change", {
                        "busy_observed": True, "revision_before": before_summary.get("revision"),
                        "revision_after_visible_tempo_commit": map_summary.get("revision"),
                        "revision_after_worker": outcome_summary.get("revision"),
                        "clip_before": before_signature,
                        "clip_after": clip_signature(outcome_clip),
                        "asset_ids_before": before_asset_ids, "asset_ids_after": current_asset_ids,
                        "committed_recipe_before": before_state.get("recipe"),
                        "committed_recipe_after": outcome_recipe,
                        "audioBakeState_after_worker": outcome_state, "error_text": error_text,
                        "visible_preview": preview,
                        "busy_feedback": stale_busy_feedback,
                        "visible_error": error_ui, "visible_status": status_ui,
                    })
                    self.close_stretch_dialog()
                    project = self.update_tempo_point(7.0, INITIAL_TEMPO_AT_7)
                    self.open_stretch_dialog()
                    return project, True

                # If the result committed before the tempo-map CAS landed, this
                # was not a stale publish. Restore it through the UI and report
                # that the race window was not measurable rather than mislabel it.
                if outcome_clip is not None and \
                        outcome_clip.get("asset_id") != before_clip.get("asset_id") and \
                        outcome_summary.get("revision") == map_summary.get("revision") and \
                        not error_text:
                    self.record("stale_guard_raced_before_visible_head_commit", {
                        "revision_before": before_summary.get("revision"),
                        "revision_after_tempo_commit": map_summary.get("revision"),
                        "audioBakeState_after_worker": outcome_state,
                        "status": "STALE_WINDOW_NOT_OBSERVED",
                    })
                    self.open_stretch_dialog()
                    require(self.stretch_state().get("restore_available") is True,
                            f"head-change race 后没有可见 Restore：{self.stretch_state()!r}")
                    restore_source_id = elastic_restore_source_asset_id(outcome_clip)
                    self.click(STRETCH_ROOT + ".restore")
                    self.wait_for("恢复 head-change race 中及时完成的 bake", lambda: (
                        project_now if (project_now := self.read_project()) and
                        (current := clip_by_id(project_now, str(clip.get("id", "")))) is not None and
                        restored_asset_matches(project_now, current, restore_source_id, source_asset)
                        else None
                    ), timeout=45)
                    self.wait_for("head-change race 的 Restore 已结束", lambda: (
                        state if (state := self.stretch_state()).get("busy") is False else None
                    ), timeout=30)
                    restored_project = self.read_project()
                    restored_clip = clip_by_id(restored_project, str(clip.get("id", "")))
                    require(restored_asset_matches(restored_project, restored_clip,
                                                   restore_source_id, source_asset) and
                            restored_clip_matches_original_fields(
                                restored_project, restored_clip, before_signature, restore_source_id),
                            f"head-change race 后 Restore 未还原 clip 属性 / retained 源内容："
                            f"clip={restored_clip!r}, source_id={restore_source_id!r}")
                    self.close_stretch_dialog()
                    project = self.update_tempo_point(7.0, INITIAL_TEMPO_AT_7)
                    self.open_stretch_dialog()
                    gap = {"item": "in_flight_stale_result_guard", "status": "NOT_MEASURED",
                           "reason": "处理结果在速度图 head 提交前完成并已恢复。"}
                    self.evidence["evidence_gaps"].append(gap)
                    self.record("stale_guard_unmeasured_gap", gap)
                    return project, False
                raise AssertionError(
                    f"head 在后台渲染期间变化，但过期结果未按原 clip / head / recipe 状态拒绝："
                    f"clip={outcome_clip!r}, map_head={map_summary!r}, "
                    f"after={outcome_summary!r}, state={outcome_state!r}")

        # If the private processor finishes before a head mutation can be
        # committed, preserve the valid source and report the race as unmeasured.
        outcome_project = self.read_project()
        outcome_summary = self.sdk_summary(self.client, branch="main")
        outcome_clip = clip_by_id(outcome_project, str(clip.get("id", "")))
        outcome_state = self.stretch_state()
        if outcome_clip is not None and outcome_clip.get("asset_id") != before_clip.get("asset_id"):
            self.open_stretch_dialog()
            state = self.stretch_state()
            require(state.get("restore_available") is True,
                    f"stale probe raced a successful bake without safe UI restore: {state!r}")
            restore_source_id = elastic_restore_source_asset_id(outcome_clip)
            self.click(STRETCH_ROOT + ".restore")
            self.wait_for("恢复 stale probe 的及时完成结果", lambda: (
                project_now if (project_now := self.read_project()) and
                (current := clip_by_id(project_now, str(clip.get("id", "")))) is not None and
                restored_asset_matches(project_now, current, restore_source_id, source_asset)
                else None
            ), timeout=45)
            self.wait_for("stale probe 结果恢复完成", lambda: (
                state_now if (state_now := self.stretch_state()).get("busy") is False else None
            ), timeout=30)
            restored_project = self.read_project()
            restored_clip = clip_by_id(restored_project, str(clip.get("id", "")))
            require(restored_asset_matches(restored_project, restored_clip,
                                           restore_source_id, source_asset) and
                    restored_clip_matches_original_fields(
                        restored_project, restored_clip, before_signature, restore_source_id),
                    f"及时完成 stale probe 后 Restore 未还原 clip 属性 / retained 源内容："
                    f"clip={restored_clip!r}, source_id={restore_source_id!r}")
            self.record("stale_probe_finished_before_head_change_and_was_restored", {
                "busy_observed": saw_busy, "revision_before": before_summary.get("revision"),
                "revision_after": outcome_summary.get("revision"),
                "audioBakeState": outcome_state, "clip_restored": clip_signature(restored_clip),
                "status": "STALE_WINDOW_NOT_OBSERVED",
            })
            return restored_project, False

        self.record("stale_probe_window_not_observed", {
            "busy_observed": saw_busy, "revision_before": before_summary.get("revision"),
            "revision_after": outcome_summary.get("revision"),
            "audioBakeState": outcome_state, "clip": clip_signature(outcome_clip),
            "status": "STALE_WINDOW_NOT_OBSERVED",
        })
        self.open_stretch_dialog()
        return outcome_project, False
    def run_proof(self) -> None:
        screen = tuple(int(part) for part in self.xvfb_screen.split("x"))
        require(screen[:2] == (2560, 1440),
                f"本工作流必须使用 QHD 2560×1440 Xvfb，实际配置为 {self.xvfb_screen!r}")
        self.start_desktop()
        fixture = self.create_wave_fixture()
        source_metrics = read_wav_metrics(Path(fixture["path"]))
        require(source_metrics["sample_rate"] == FIXTURE_RATE and
                source_metrics["frames"] == FIXTURE_FRAMES and
                source_metrics["sha256"] == fixture["sha256"],
                f"生成 fixture 的 WAV 元数据/hash 不匹配：{fixture!r}, metrics={source_metrics!r}")
        self.record("deterministic_fixture_stdlib_pcm_metrics", source_metrics)

        initial_summary, initial_project = self.project_now(label="stretch-demo-before-new")
        new_project = self.confirm_new_project(str(initial_project.get("id", "")),
                                               evidence_prefix="p3-stretch-new")
        display_state = self.set_text125()
        imported = self.import_fixture("audio", label="stretch-source")
        project = imported["project"]
        source_asset = imported["asset"]
        clip = imported["clip"]
        require(str(source_asset.get("content_hash", "")).lower() == fixture["sha256"] and
                int(source_asset.get("sample_rate", 0)) == FIXTURE_RATE and
                int(source_asset.get("frames", 0)) == FIXTURE_FRAMES and
                int(project.get("sample_rate", 0)) == PROJECT_RATE,
                f"GUI import did not retain the exact local 44.1→48 kHz fixture: {imported!r}")
        require(clip.get("loop") is False,
                f"stretch proof must use a non-loop clip: {clip!r}")
        self.record("stretch_fixture_imported_and_text125", {
            "demo_revision": initial_summary.get("revision"), "new_project": new_project.get("id"),
            "display_profile": display_state, "fixture": fixture,
            "source_metrics": source_metrics, "imported_asset": source_asset, "clip": clip,
        })
        self.capture("p3-stretch-source-imported-text125")
        self.open_editor_and_stretch(project, clip)
        original_clip = clip_signature(clip)
        original_project = self.read_project()
        original_asset = asset_by_id(original_project, str(source_asset.get("id", "")))
        require(original_asset is not None, "公开工程中缺少刚导入的原始 WAV asset")
        original_file = Path(fixture["path"])
        require(hashlib.sha256(original_file.read_bytes()).hexdigest() ==
                str(original_asset.get("content_hash", "")).lower(),
                "原始生成 WAV 的字节 hash 与导入后 public asset 不同")

        # Points at QN 4 and 7 make the target interval cross three tempo
        # segments (0..4, 4..7, 7..48), all created/edited through the visible map.
        project = self.add_tempo_point(4.0, INITIAL_TEMPO_AT_4)
        project = self.add_tempo_point(7.0, INITIAL_TEMPO_AT_7)
        start_frame, original_end_frame = clip_interval(project, clip)
        source_project_frames = round(FIXTURE_FRAMES * PROJECT_RATE / FIXTURE_RATE)
        project, stale_guard_proven = self.probe_stale_result(
            clip, source_asset, start_frame, source_project_frames)
        require(any(abs(at - 7.0) < 1e-8 and abs(bpm - INITIAL_TEMPO_AT_7) < 1e-8
                    for at, bpm in tempo_points(project)),
                f"stale probe 未恢复公开速度图基准：{tempo_points(project)!r}")
        if not stale_guard_proven:
            gap = {"item": "in_flight_stale_result_guard",
                   "status": "NOT_MEASURED",
                   "reason": "私有处理器在可见 head 变更提交前完成；未捕获 stale 渲染窗口。"}
            self.evidence["evidence_gaps"].append(gap)
            self.record("stale_guard_unmeasured_gap", gap)
        source_after_probe = clip_by_id(project, str(clip.get("id", "")))
        require(clip_identity_signature(source_after_probe) ==
                clip_identity_signature(clip_by_id(original_project, str(clip.get("id", "")))) and
                absolute_display_matches_tempo(project, source_after_probe),
                "stale probe 后 source clip 的音频身份或 tempo 派生坐标异常")
        ratio_end = start_frame + round(source_project_frames * RATIO)
        self.submit_bake(
            mode="ratio", value=str(RATIO), source_asset=source_asset,
            expected_start=start_frame, expected_end=ratio_end, expected_qn=None,
            label="ratio-1_5", allow_cancel=True,
        )
        require(original_end_frame > start_frame and
                original_clip["asset_id"] == source_asset.get("id"),
                "比例 bake 前原始片段锚点/素材身份异常")

        beat_end_frame = frame_at_qn(project, qn(clip.get("start")) + TARGET_QN)
        qn4_frame, qn7_frame = frame_at_qn(project, 4.0), frame_at_qn(project, 7.0)
        require((qn4_frame, qn7_frame, beat_end_frame) == (96_000, 192_000, 624_000),
                f"公开速度图的 4/7/16 QN 帧映射不符：{(qn4_frame, qn7_frame, beat_end_frame)!r}; "
                f"map={tempo_points(project)!r}")
        self.record("multi_tempo_clock_frame_extents_before_fit", {
            "tempo_map": tempo_points(project), "qn0_frame": start_frame,
            "qn4_frame": qn4_frame, "qn7_frame": qn7_frame,
            "qn16_frame": beat_end_frame, "source_project_frames": source_project_frames,
        })
        beat_project, beat_clip, _beat_meta = self.submit_bake(
            mode="beats", value=str(TARGET_QN), source_asset=source_asset,
            expected_start=start_frame, expected_end=beat_end_frame,
            expected_qn=TARGET_QN, label="beats-16-through-qn4-qn7", allow_cancel=False,
        )
        before_tempo_edit_summary = self.sdk_summary(self.client, branch="main")
        before_tempo_edit_signature = clip_signature(beat_clip)
        before_tempo_edit_interval = clip_interval(beat_project, beat_clip)

        # Map A is the original visible map; Map B changes both interior tempo
        # segments but preserves the same QN16 end frame. No render is launched.
        map_a = self.read_project()
        map_a_clip = clip_by_id(map_a, str(clip.get("id", "")))
        map_a_qn4 = frame_at_qn(map_a, 4.0)
        map_a_qn7 = frame_at_qn(map_a, 7.0)
        map_a_end = frame_at_qn(map_a, qn(clip.get("start")) + TARGET_QN)
        map_a_state = self.stretch_state()
        map_a_recipe = map_a_state.get("recipe")
        require((map_a_qn4, map_a_qn7, map_a_end) == (96_000, 192_000, 624_000) and
                clip_signature(map_a_clip) == before_tempo_edit_signature and
                clip_interval(map_a, map_a_clip) == before_tempo_edit_interval and
                isinstance(map_a_recipe, dict) and map_a_recipe.get("stale") is False and
                abs(float(map_a_recipe.get("target_qn", -1)) - TARGET_QN) < 1e-8,
                f"map A 与原始 baked recipe 不符：map={tempo_points(map_a)!r}, "
                f"clip={map_a_clip!r}, state={map_a_state!r}")
        map_a_preview = assert_preview_frames(
            self, start_frame, map_a_end, label="equal-total-retime-map-a")
        self.record("equal_total_retime_map_a", {
            "tempo_map": tempo_points(map_a), "qn4_frame": map_a_qn4,
            "qn7_frame": map_a_qn7, "qn16_frame": map_a_end,
            "baked_clip_unchanged": clip_signature(map_a_clip),
            "recipe": map_a_recipe, "visible_preview": map_a_preview,
        })
        self.close_stretch_dialog()
        self.update_tempo_point(4.0, 60.0)
        map_b = self.update_tempo_point(7.0, 67.5)
        map_b_clip = clip_by_id(map_b, str(clip.get("id", "")))
        map_b_qn4 = frame_at_qn(map_b, 4.0)
        map_b_qn7 = frame_at_qn(map_b, 7.0)
        map_b_end = frame_at_qn(map_b, qn(clip.get("start")) + TARGET_QN)
        map_b_state = self.stretch_state()
        map_b_recipe = map_b_state.get("recipe")
        require(abs(map_a_end - map_b_end) <= 1 and
                (map_b_qn4, map_b_qn7) == (96_000, 240_000) and
                map_b_qn7 != map_a_qn7 and
                clip_identity_signature(map_b_clip) ==
                clip_identity_signature(beat_clip) and
                absolute_display_matches_tempo(map_b, map_b_clip) and
                clip_interval(map_b, map_b_clip) == before_tempo_edit_interval and
                isinstance(map_b_recipe, dict) and map_b_recipe.get("stale") is True and
                abs(float(map_b_recipe.get("target_qn", -1)) - TARGET_QN) < 1e-8,
                f"map B 未保持同终点而改变内部 knot / 原 QN 配方："
                f"mapA={tempo_points(map_a)!r}, mapB={tempo_points(map_b)!r}, "
                f"qn7=({map_a_qn7},{map_b_qn7}), clip={map_b_clip!r}, state={map_b_state!r}")
        self.open_stretch_dialog()
        map_b_preview = assert_preview_frames(
            self, start_frame, map_b_end, label="equal-total-retime-map-b")
        self.record("equal_total_different_segment_retime", {
            "map_a": {"points": tempo_points(map_a), "qn7_frame": map_a_qn7,
                      "qn16_frame": map_a_end, "preview": map_a_preview},
            "map_b": {"points": tempo_points(map_b), "qn7_frame": map_b_qn7,
                      "qn16_frame": map_b_end, "preview": map_b_preview},
            "absolute_baked_interval_unchanged": before_tempo_edit_interval,
            "recipe_target_qn": TARGET_QN,
        })

        # A second visible tempo edit makes the displayed old interval differ
        # from QN16 while the persisted request remains QN16.
        before_tempo_edit_summary = self.sdk_summary(self.client, branch="main")
        before_tempo_edit_interval = clip_interval(map_b, map_b_clip)
        self.close_stretch_dialog()
        project_after_tempo = self.update_tempo_point(4.0, INITIAL_TEMPO_AT_4)
        project_after_tempo = self.update_tempo_point(7.0, REFIT_TEMPO_AT_7)
        after_tempo_summary, project_after_tempo, _ = self.snapshot(
            "stretch-tempo-edited-still-baked")
        tempo_clip = clip_by_id(project_after_tempo, str(clip.get("id", "")))
        require(tempo_clip is not None and
                clip_interval(project_after_tempo, tempo_clip) == before_tempo_edit_interval and
                clip_identity_signature(tempo_clip) ==
                clip_identity_signature(map_b_clip) and
                absolute_display_matches_tempo(project_after_tempo, tempo_clip),
                f"显式重拟合前速度编辑意外移动/重渲染了绝对片段：{tempo_clip!r}")
        stale_state = self.stretch_state()
        recipe = stale_state.get("recipe")
        require(isinstance(recipe, dict) and recipe.get("stale") is True and
                abs(float(recipe.get("target_qn", -1)) - TARGET_QN) < 1e-8,
                f"tempo edit 未保留 QN16 并标为 stale：{stale_state!r}")
        refreshed_end_frame = frame_at_qn(project_after_tempo, qn(clip.get("start")) + TARGET_QN)
        qn7_after = frame_at_qn(project_after_tempo, 7.0)
        require((qn7_after, refreshed_end_frame) == (192_000, 408_000),
                f"tempo edit 后当前 map 的实际 QN16 端点不符："
                f"qn7={qn7_after}, end={refreshed_end_frame}, map={tempo_points(project_after_tempo)!r}")
        old_start_frame, old_end_frame = before_tempo_edit_interval
        expected_old_qn = (
            qn_at_frame(project_after_tempo, old_end_frame) -
            qn_at_frame(project_after_tempo, old_start_frame)
        )
        require(abs(expected_old_qn - TARGET_QN) > 0.5 and
                abs(frame_at_qn(project_after_tempo, expected_old_qn) - old_end_frame) <= 1,
                f"绝对旧区间在最终公开 tempo map 下未能与请求 QN16 区分："
                f"expected_old_qn={expected_old_qn}, request={TARGET_QN}, "
                f"interval={before_tempo_edit_interval}, map={tempo_points(project_after_tempo)!r}")
        self.open_stretch_dialog()

        def pre_save_clock_ready() -> dict[str, Any] | None:
            preview = assert_preview_frames(
                self, start_frame, refreshed_end_frame, label="stale-re-fit-after-tempo-edit")
            inferred = visible_qn_value(
                str(preview["old_time"]), label="tempo-edited stale interval")
            if abs(inferred - expected_old_qn) < 1e-6:
                return {"preview": preview, "inferred_qn": inferred}
            return None

        try:
            pre_save_clock = self.wait_for(
                "编辑态 visible old-time 与最终 public tempo map 一致",
                pre_save_clock_ready, timeout=8)
            pre_save_clock_matches = True
            visible_refit_preview = pre_save_clock["preview"]
            inferred_before_save = float(pre_save_clock["inferred_qn"])
        except TimeoutError:
            pre_save_clock_matches = False
            visible_refit_preview = assert_preview_frames(
                self, start_frame, refreshed_end_frame, label="stale-re-fit-after-tempo-edit")
            inferred_before_save = visible_qn_value(
                str(visible_refit_preview["old_time"]), label="tempo-edited stale interval")
            self.record("pre_save_visible_clock_did_not_match_public_map", {
                "expected_qn_from_public_map": expected_old_qn,
                "visible_old_time": visible_refit_preview["old_time"],
                "visible_inferred_qn": inferred_before_save,
                "absolute_interval": before_tempo_edit_interval,
                "tempo_map": tempo_points(project_after_tempo),
            })
        require(abs(inferred_before_save - TARGET_QN) > 0.5,
                f"tempo edit 未使旧片段 QN 与请求 QN 不同："
                f"inferred={inferred_before_save}, requested={TARGET_QN}")
        fit_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".fit")
        require(fit_box.get("visible") is True and fit_box.get("enabled") is True,
                f"stale beat 片段没有可用的显式 Fit 按钮：{fit_box!r}")
        self.record("tempo_edit_marks_stale_without_silent_rebake", {
            "revision_after_tempo_edit": after_tempo_summary.get("revision"),
            "revision_before_tempo_edit": before_tempo_edit_summary.get("revision"),
            "map": tempo_points(project_after_tempo),
            "absolute_interval_preserved": before_tempo_edit_interval,
            "requested_target_qn": recipe.get("target_qn"),
            "expected_old_qn_from_public_map": expected_old_qn,
            "visible_old_qn_matches_map_before_save": pre_save_clock_matches,
            "audioBakeState": stale_state,
        })
        self.close_stretch_dialog()

        # Save the stale recipe on disk and reopen in a clean project. Its
        # requested QN must survive while the old interval stays distinct.
        stale_target = self.private / "home" / "Documents" / "workflow-stale-stretch.divisi"
        stale_roundtrip = self.save_as_and_reopen(stale_target, label="p3-stretch-stale-beats")
        stale_saved_project = stale_roundtrip["saved_project"]
        stale_reopened_project = stale_roundtrip["reopened_project"]
        stale_clip_saved = clip_by_id(stale_saved_project, str(clip.get("id", "")))
        stale_clip_reopened = clip_by_id(stale_reopened_project, str(clip.get("id", "")))
        stale_asset_saved = asset_by_id(stale_saved_project, str(stale_clip_saved.get("asset_id", "")))
        stale_asset_reopened = asset_by_id(stale_reopened_project, str(stale_clip_reopened.get("asset_id", "")))
        stale_source_reopened = asset_by_id(stale_reopened_project, str(source_asset.get("id", "")))
        require(stale_clip_saved is not None and stale_clip_reopened is not None and
                clip_signature(stale_clip_reopened) == clip_signature(stale_clip_saved) and
                clip_interval(stale_reopened_project, stale_clip_reopened) == before_tempo_edit_interval and
                absolute_display_matches_tempo(stale_saved_project, stale_clip_saved) and
                absolute_display_matches_tempo(stale_reopened_project, stale_clip_reopened) and
                stale_asset_saved is not None and stale_asset_reopened is not None and
                stale_asset_reopened.get("content_hash") == stale_asset_saved.get("content_hash") and
                int(stale_asset_reopened.get("frames", 0)) == beat_end_frame - start_frame and
                stale_source_reopened is not None and
                str(stale_source_reopened.get("content_hash", "")).lower() == fixture["sha256"],
                f"stale Save As/Open 改写了片段 / 素材：saved={stale_clip_saved!r}, "
                f"reopened={stale_clip_reopened!r}, asset={stale_asset_reopened!r}")
        stale_uri = str(stale_asset_saved.get("uri", ""))
        stale_wav = (stale_target / stale_uri).resolve()
        require(stale_wav.is_relative_to(stale_target.resolve()) and stale_wav.is_file() and
                hashlib.sha256(stale_wav.read_bytes()).hexdigest() ==
                str(stale_asset_saved.get("content_hash", "")).lower(),
                f"stale Save As baked PCM content hash mismatch：{stale_wav}")
        stale_editor = self.open_audio_editor(stale_reopened_project, stale_clip_reopened)
        require(stale_editor.get("assetId") == stale_clip_reopened.get("asset_id"),
                f"stale clone 的可见 AudioEditor 未选中其 baked clip：{stale_editor!r}")
        self.open_stretch_dialog()
        reopened_stale_state = self.wait_for("重开 stale beat recipe 已恢复", lambda: (
            state if (state := self.stretch_state()).get("clip_id") == clip.get("id") and
            state.get("restore_available") is True and
            isinstance(state.get("recipe"), dict) and state["recipe"].get("stale") is True
            else None
        ), timeout=30)
        reopened_stale_recipe = reopened_stale_state["recipe"]
        reopened_qn_field = self.read(STRETCH_ROOT + ".targetQn", "text")
        require(abs(float(reopened_stale_recipe.get("target_qn", -1)) - TARGET_QN) < 1e-8 and
                int(reopened_stale_recipe.get("source_frames", -1)) == source_project_frames and
                int(reopened_stale_recipe.get("target_frames", -1)) == beat_end_frame - start_frame and
                abs(float(reopened_qn_field.get("text", -1)) - TARGET_QN) < 1e-8,
                f"重开后 stale 配方没有保留原请求 QN {TARGET_QN}："
                f"state={reopened_stale_state!r}, field={reopened_qn_field!r}")
        after_tempo_summary, after_tempo_project, _ = self.snapshot(
            "stretch-reopened-stale-before-refit")
        tempo_clip = clip_by_id(after_tempo_project, str(clip.get("id", "")))
        require(tempo_clip is not None and
                clip_interval(after_tempo_project, tempo_clip) == before_tempo_edit_interval and
                clip_identity_signature(tempo_clip) ==
                clip_identity_signature(map_b_clip) and
                absolute_display_matches_tempo(after_tempo_project, tempo_clip),
                f"Save As/reopen 丢失 stale clip 绝对帧区间：{tempo_clip!r}")
        reopened_reference_qn = (
            qn_at_frame(after_tempo_project, before_tempo_edit_interval[1]) -
            qn_at_frame(after_tempo_project, before_tempo_edit_interval[0])
        )
        require(tempo_points(after_tempo_project) == tempo_points(stale_reopened_project) and
                abs(reopened_reference_qn - expected_old_qn) < 1e-8,
                f"Save As/Open 改变了 TempoMap clock 参考："
                f"before={tempo_points(project_after_tempo)!r}, "
                f"after={tempo_points(stale_reopened_project)!r}, "
                f"QN=({expected_old_qn},{reopened_reference_qn})")

        def reopened_clock_ready() -> dict[str, Any] | None:
            preview = assert_preview_frames(
                self, start_frame, refreshed_end_frame, label="reopened-stale-requested-qn")
            inferred = visible_qn_value(
                str(preview["old_time"]), label="reopened stale interval")
            if abs(inferred - reopened_reference_qn) < 1e-6:
                return {"preview": preview, "inferred_qn": inferred}
            return None

        try:
            reopened_clock = self.wait_for(
                "重开后 visible old-time 与同一 public tempo map 一致",
                reopened_clock_ready, timeout=8)
            reopened_clock_matches = True
            reopened_preview = reopened_clock["preview"]
            inferred_after_reopen = float(reopened_clock["inferred_qn"])
        except TimeoutError:
            reopened_clock_matches = False
            reopened_preview = assert_preview_frames(
                self, start_frame, refreshed_end_frame, label="reopened-stale-requested-qn")
            inferred_after_reopen = visible_qn_value(
                str(reopened_preview["old_time"]), label="reopened stale interval")
            self.record("reopened_visible_clock_did_not_match_public_map", {
                "expected_qn_from_public_map": reopened_reference_qn,
                "visible_old_time": reopened_preview["old_time"],
                "visible_inferred_qn": inferred_after_reopen,
                "absolute_interval": before_tempo_edit_interval,
                "tempo_map": tempo_points(stale_reopened_project),
            })
        require(abs(inferred_after_reopen - TARGET_QN) > 0.5,
                f"重开后当前片段 QN 未与请求 QN 区分："
                f"inferred={inferred_after_reopen}, requested={TARGET_QN}")
        reopened_fit_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".fit")
        require(reopened_fit_box.get("visible") is True and reopened_fit_box.get("enabled") is True,
                f"重开的 stale recipe 没有可用 Fit：{reopened_fit_box!r}")
        self.assert_waveform_refreshed(
            str(clip.get("id")), asset=stale_asset_reopened, label="stale-project-reopened")
        self.record("stale_requested_qn_and_pcm_survive_save_as_reopen", {
            "map": tempo_points(stale_reopened_project),
            "recipe_after_reopen": reopened_stale_recipe,
            "visible_target_qn": reopened_qn_field,
            "visible_old_interval_time": reopened_preview["old_time"],
            "inferred_current_qn": inferred_after_reopen,
            "expected_old_qn_from_public_map": expected_old_qn,
            "visible_clock_matches_map_before_save": pre_save_clock_matches,
            "visible_clock_matches_map_after_reopen": reopened_clock_matches,
            "visible_old_time_before_save": visible_refit_preview["old_time"],
            "clip_interval_after_reopen": clip_interval(stale_reopened_project, stale_clip_reopened),
            "asset": stale_asset_reopened, "asset_file_sha256": stale_asset_saved.get("content_hash"),
            "source_asset": stale_source_reopened,
        })
        self.capture("p3-stretch-stale-re-fit-preview")
        before_refit_project = after_tempo_project
        before_refit_signature = clip_signature(tempo_clip)
        refit_summary_before = after_tempo_summary
        self.click(STRETCH_ROOT + ".fit")
        self.capture("p3-stretch-stale-re-fit-submitted")
        self.wait_for("显式 Fit 产生新的绝对帧 bake", lambda: (
            project_now if (project_now := self.read_project()) and
            (current := clip_by_id(project_now, str(clip.get("id", "")))) is not None and
            current.get("asset_id") != tempo_clip.get("asset_id")
            else None
        ), timeout=120)
        self.wait_for("stale re-fit worker 已完成发布", lambda: (
            state if (state := self.stretch_state()).get("busy") is False else None
        ), timeout=30)
        refit_summary, refit_project, refit_snapshot = self.snapshot("stretch-explicit-refit-committed")
        require(refit_summary.get("revision") != refit_summary_before.get("revision"),
                "显式 stale fit 没有提交新 Session 版本")
        refit_clip = clip_by_id(refit_project, str(clip.get("id", "")))
        require(refit_clip is not None and clip_interval(refit_project, refit_clip) ==
                (start_frame, refreshed_end_frame),
                f"显式 stale fit 的新绝对帧区间错误：{refit_clip!r}")
        refit_asset = asset_by_id(refit_project, str(refit_clip.get("asset_id", "")))
        require(refit_asset is not None and int(refit_asset.get("frames", 0)) ==
                refreshed_end_frame - start_frame,
                f"显式 stale fit 的公开素材帧数错误：{refit_asset!r}")
        state_refit = self.stretch_state()
        recipe_refit = state_refit.get("recipe")
        require(isinstance(recipe_refit, dict) and recipe_refit.get("stale") is False and
                int(recipe_refit.get("source_frames", -1)) == source_project_frames and
                int(recipe_refit.get("target_frames", -1)) == refreshed_end_frame - start_frame and
                abs(float(recipe_refit.get("target_qn", -1)) - TARGET_QN) < 1e-8,
                f"速度变化后的重拟合复用了 bake 后音频或丢失 QN 配方：{state_refit!r}")
        require(asset_by_id(refit_project, str(source_asset.get("id", ""))) is not None,
                "重复重拟合后原始源 asset 不再在项目中")
        self.record("explicit_stale_refit_uses_original_source_not_current_bake", {
            "revision_before": refit_summary_before.get("revision"),
            "revision_after": refit_summary.get("revision"),
            "clip_before_refit": before_refit_signature, "clip_after_refit": refit_clip,
            "target_end_frame": refreshed_end_frame, "expected_original_source_frames": source_project_frames,
            "visible_preview": visible_refit_preview,
            "recipe": recipe_refit, "snapshot": refit_snapshot["snapshot"],
        })
        self.assert_baked_clip(
            clip_id=str(clip.get("id")), source_asset=source_asset,
            expected_start=start_frame, expected_end=refreshed_end_frame,
            expected_mode="beats", expected_qn=TARGET_QN,
            label="explicit-refit-after-tempo-edit",
        )
        self.close_stretch_dialog()

        # One real Undo must revert the whole elastic operation (clip + asset
        # metadata), then one Redo must restore its exact public result.
        refit_content_digest = project_content_digest(refit_project)
        before_content_digest = project_content_digest(before_refit_project)
        require(refit_content_digest != before_content_digest,
                "refit commit made no public project-content change")
        self.click("edit.undo")
        self.wait_for("一次真实 Undo 完整撤销单次 stretch transaction", lambda: (
            current if (current := self.read_project()) and
            project_content_digest(current) == before_content_digest else None
        ), timeout=30)
        undo_summary, undone_project, _ = self.snapshot("stretch-refit-undo")
        undone_clip = clip_by_id(undone_project, str(clip.get("id", "")))
        require(clip_signature(undone_clip) == before_refit_signature and
                clip_interval(undone_project, undone_clip) == before_tempo_edit_interval,
                f"一次 Undo 未完整恢复重拟合之前的 baked clip：{undone_clip!r}")
        redo_box = self.dbg("bounds", objectName="edit.redo")
        require(redo_box.get("visible") is True and redo_box.get("enabled") is True,
                f"Undo 后真实 Redo 控件不可用：{redo_box!r}")
        self.click("edit.redo")
        self.wait_for("一次真实 Redo 精确恢复单次 stretch transaction", lambda: (
            current if (current := self.read_project()) and
            project_content_digest(current) == refit_content_digest else None
        ), timeout=30)
        redo_summary, redone_project, _ = self.snapshot("stretch-refit-redo")
        redone_clip = clip_by_id(redone_project, str(clip.get("id", "")))
        require(clip_signature(redone_clip) == clip_signature(refit_clip) and
                clip_interval(redone_project, redone_clip) == (start_frame, refreshed_end_frame),
                f"一次 Redo 未恢复精确 baked clip：{redone_clip!r}")
        self.record("single_stretch_transaction_undo_redo", {
            "before_content_digest": before_content_digest,
            "after_content_digest": refit_content_digest,
            "undo_revision": undo_summary.get("revision"),
            "redo_revision": redo_summary.get("revision"),
            "before_clip": before_refit_signature, "after_clip": clip_signature(refit_clip),
        })

        # Save/reopen the final edited project through its real UI actions.
        target = self.saved_project_path
        _, current_project, _ = self.snapshot("stretch-before-final-save-as")
        baked_clip = clip_by_id(current_project, str(clip.get("id", "")))
        baked_asset = asset_by_id(current_project, str(baked_clip.get("asset_id", "")))
        require(baked_asset is not None, "最终 Save As 前 public baked asset metadata 缺失")
        self.close_stretch_dialog()
        final_roundtrip = self.save_as_and_reopen(target, label="p3-stretch-final")
        save_summary = final_roundtrip["save_result"]
        saved_summary = final_roundtrip["saved_summary"]
        saved_project = final_roundtrip["saved_project"]
        saved_clip = clip_by_id(saved_project, str(clip.get("id", "")))
        saved_asset = asset_by_id(saved_project, str(saved_clip.get("asset_id", "")))
        saved_source = asset_by_id(saved_project, str(source_asset.get("id", "")))
        require(saved_clip is not None and saved_asset is not None and saved_source is not None and
                int(saved_asset.get("frames", 0)) == refreshed_end_frame - start_frame and
                str(saved_source.get("content_hash", "")).lower() == fixture["sha256"],
                f"Save As 后没有同时保留 baked 输出和原始素材："
                f"{saved_clip!r}, {saved_asset!r}, {saved_source!r}")
        uri = str(saved_asset.get("uri", ""))
        require(uri and not Path(uri).is_absolute(), f"public saved asset URI 不是 project-relative：{uri!r}")
        saved_wav = (target / uri).resolve()
        require(saved_wav.is_relative_to(target.resolve()) and saved_wav.is_file(),
                f"公开 baked asset URI 未落入私有 Save As bundle：{saved_wav}")
        dsp_metrics = read_wav_metrics(saved_wav)
        require(dsp_metrics["sample_rate"] == PROJECT_RATE and
                dsp_metrics["frames"] == refreshed_end_frame - start_frame and
                dsp_metrics["sha256"] == str(saved_asset.get("content_hash", "")).lower(),
                f"受信任 UI 输出 WAV 与公开素材帧数/hash 不匹配："
                f"metadata={saved_asset!r}, metrics={dsp_metrics!r}")
        left_pitch, right_pitch = dsp_metrics["central_zero_crossing_hz"]
        require(abs(left_pitch - 440.0) < 5.0 and abs(right_pitch - 554.365) < 6.0,
                f"stdlib 中段零交叉估计显示 pitch 偏移：{dsp_metrics!r}")
        self.record("save_as_managed_wav_dsp_metrics_no_playback", {
            "saved_revision": saved_summary.get("revision"), "save_as_summary": save_summary,
            "target": str(target), "asset_uri": uri, "metrics": dsp_metrics,
            "source_asset_retained": saved_source,
        })

        reopened_summary = final_roundtrip["reopened_summary"]
        reopened_project = final_roundtrip["reopened_project"]
        reopened_meta = final_roundtrip["reopened_meta"]
        reopened_clip = clip_by_id(reopened_project, str(clip.get("id", "")))
        reopened_source = asset_by_id(reopened_project, str(source_asset.get("id", "")))
        require(reopened_clip is not None and clip_signature(reopened_clip) == clip_signature(saved_clip) and
                reopened_source is not None and
                str(reopened_source.get("content_hash", "")).lower() == fixture["sha256"] and
                int(reopened_source.get("frames", 0)) == FIXTURE_FRAMES,
                f"最终 Save As/Open 没有往返保留 baked clip 与原始源："
                f"clip={reopened_clip!r}, source={reopened_source!r}")
        self.record("save_as_reopen_public_stretch_provenance", {
            "typed_path": final_roundtrip["typed_path"],
            "opened_ui_path": str(final_roundtrip["opened_ui_path"]),
            "saved_project_id": saved_project.get("id"),
            "reopened_project_id": reopened_project.get("id"),
            "saved_revision": saved_summary.get("revision"),
            "clip": reopened_clip, "source_asset": reopened_source,
            "snapshot": reopened_meta["snapshot"],
        })

        reopened_editor = self.open_audio_editor(reopened_project, reopened_clip)
        require(reopened_editor.get("validSource") is True and
                reopened_editor.get("assetId") == reopened_clip.get("asset_id"),
                f"Open 后真实 AudioEditor 没有切到保存的 baked clip：{reopened_editor!r}")
        self.open_stretch_dialog()
        self.wait_for("reopened clip 的 Studio audioBake 恢复状态可见", lambda: (
            state if (state := self.stretch_state()).get("clip_id") == clip.get("id") and
            state.get("restore_available") is True else None
        ), timeout=30)
        restore_state = self.stretch_state()
        final_reopened_recipe = restore_state.get("recipe")
        reopened_qn_field = self.read(STRETCH_ROOT + ".targetQn", "text")
        require(isinstance(final_reopened_recipe, dict) and
                final_reopened_recipe.get("mode") == "beats" and
                final_reopened_recipe.get("stale") is False and
                int(final_reopened_recipe.get("source_frames", -1)) == source_project_frames and
                int(final_reopened_recipe.get("target_frames", -1)) == refreshed_end_frame - start_frame and
                abs(float(final_reopened_recipe.get("target_qn", -1)) - TARGET_QN) < 1e-8 and
                abs(float(reopened_qn_field.get("text", -1)) - TARGET_QN) < 1e-8,
                f"最终 Save As/Open 未保留原始 QN 配方："
                f"recipe={final_reopened_recipe!r}, field={reopened_qn_field!r}")
        require(restore_state.get("available") in (True, False),
                f"restore state 未完整公开或格式错误：{restore_state!r}")
        restore_box = self.dbg("bounds", objectName=STRETCH_ROOT + ".restore")
        require(restore_box.get("visible") is True and restore_box.get("enabled") is True,
                f"重新打开后原始来源恢复按钮不可见/不可用：{restore_box!r}")
        self.record("reopened_restore_available_even_without_processor", {
            "restore_available": restore_state.get("restore_available"),
            "processor_available": restore_state.get("available"),
            "control": restore_box, "recipe": restore_state.get("recipe"),
        })
        before_restore_summary = self.sdk_summary(self.client, branch="main")
        before_restore_project = self.read_project()
        before_restore_clip = clip_by_id(before_restore_project, str(clip.get("id", "")))
        restore_source_id = elastic_restore_source_asset_id(before_restore_clip)
        retained_before_restore = asset_by_id(before_restore_project, restore_source_id)
        require(retained_before_restore is not None and
                str(retained_before_restore.get("content_hash", "")).lower() == fixture["sha256"] and
                int(retained_before_restore.get("sample_rate", 0)) == FIXTURE_RATE and
                int(retained_before_restore.get("frames", 0)) == FIXTURE_FRAMES and
                int(retained_before_restore.get("channels", 0)) == int(source_asset.get("channels", 0)),
                f"baked provenance 指向的 retained source 不可验证："
                f"id={restore_source_id!r}, asset={retained_before_restore!r}")
        self.record("reopened_restore_available_even_without_processor", {
            "restore_available": restore_state.get("restore_available"),
            "processor_available": restore_state.get("available"),
            "control": restore_box, "recipe": restore_state.get("recipe"),
            "retained_source_asset_id": restore_source_id,
            "retained_source_asset": retained_before_restore,
        })
        self.click(STRETCH_ROOT + ".restore")
        self.capture("p3-stretch-restore-submitted")
        self.wait_for("可见 Restore 将 retained 原始素材恢复到片段", lambda: (
            project_now if (project_now := self.read_project()) and
            (current := clip_by_id(project_now, str(clip.get("id", "")))) is not None and
            restored_asset_matches(project_now, current, restore_source_id, source_asset)
            else None
        ), timeout=60)
        self.wait_for("Restore worker 已完成发布", lambda: (
            state if (state := self.stretch_state()).get("busy") is False else None
        ), timeout=30)
        restored_summary, restored_project, restored_meta = self.snapshot("stretch-restored-original")
        restored_clip = clip_by_id(restored_project, str(clip.get("id", "")))
        restored_asset = asset_by_id(restored_project, restore_source_id)
        restored_source = asset_by_id(restored_project, str(source_asset.get("id", "")))
        require(restored_asset_matches(restored_project, restored_clip, restore_source_id, source_asset) and
                restored_clip_matches_original_fields(
                    restored_project, restored_clip, original_clip, restore_source_id),
                f"Restore 未还原原始 clip 属性或 retained asset 内容："
                f"expected_source_id={restore_source_id!r}, clip={restored_clip!r}, asset={restored_asset!r}")
        require(restored_source is not None and
                str(restored_source.get("content_hash", "")).lower() == fixture["sha256"] and
                int(restored_source.get("sample_rate", 0)) == FIXTURE_RATE and
                int(restored_source.get("frames", 0)) == FIXTURE_FRAMES,
                f"Restore 后项目丢失原始 imported asset：{restored_source!r}")
        require(restored_summary.get("revision") != before_restore_summary.get("revision"),
                "可见 Restore 没有提交新的 Session 版本")
        final_state = self.stretch_state()
        require(final_state.get("restore_available") is False,
                f"恢复完成后仍误报有可恢复的 bake：{final_state!r}")
        restore_waveform = self.assert_waveform_refreshed(
            str(clip.get("id")), asset=restored_asset, label="original-restored")
        restored_wav_uri = str(restored_asset.get("uri", ""))
        restored_wav = (target / restored_wav_uri).resolve()
        require(restored_wav.is_relative_to(target.resolve()) and restored_wav.is_file() and
                hashlib.sha256(restored_wav.read_bytes()).hexdigest() == fixture["sha256"],
                f"Save As/Open 后 retained restore asset 丢失或改写：{restored_wav}")
        imported_wav = (target / str(restored_source.get("uri", ""))).resolve()
        require(imported_wav.is_relative_to(target.resolve()) and imported_wav.is_file() and
                hashlib.sha256(imported_wav.read_bytes()).hexdigest() == fixture["sha256"],
                f"Restore 后导入的原始 asset/file 不再可读：{imported_wav}")
        self.record("restore_original_after_save_as_reopen", {
            "revision_before": before_restore_summary.get("revision"),
            "revision_after": restored_summary.get("revision"),
            "expected_restore_asset_id": restore_source_id,
            "before_restore_clip": clip_signature(before_restore_clip),
            "original_clip_restored": clip_signature(restored_clip),
            "retained_restore_asset": restored_asset, "imported_original_asset": restored_source,
            "waveform": restore_waveform, "audioBakeState": final_state,
            "snapshot": restored_meta["snapshot"],
        })
        self.capture("p3-stretch-original-restored")
        require(pre_save_clock_matches and reopened_clock_matches,
                f"同一 TempoMap/绝对帧区间的 visible oldTime 必须在tempo edit与reopen一致："
                f"expected_qn={expected_old_qn}, before={inferred_before_save}, "
                f"after={inferred_after_reopen}, match=({pre_save_clock_matches},"
                f"{reopened_clock_matches})")
        self.evidence["final_summary"] = {
            "status": "passed", "clip_id": clip.get("id"),
            "original_asset_id": source_asset.get("id"), "original_hash": fixture["sha256"],
            "restored_asset_id": restored_asset.get("id"),
            "original_sample_rate": FIXTURE_RATE, "project_rate": PROJECT_RATE,
            "qhd_text_percent": 125, "absolute_frames_after_restore": clip_interval(restored_project, restored_clip),
        }
        self.evidence["status"] = "passed"
        self.flush()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--no-raise", action="store_true",
                        help="write failed evidence and return status without re-raising")
    options = parser.parse_args()
    harness: StretchHarness | None = None
    try:
        harness = StretchHarness()
        harness.run_proof()
        return 0
    except BaseException as error:
        if harness is not None:
            harness.evidence["status"] = "failed"
            harness.evidence["failure"] = {"type": type(error).__name__, "message": str(error)}
            harness.record("workflow_failure", harness.evidence["failure"])
            try:
                harness.capture("p3-stretch-failure")
            except Exception as capture_error:
                harness.evidence.setdefault("evidence_gaps", []).append(
                    {"item": "failure_screenshot", "reason": str(capture_error)})
            harness.flush()
        if options.no_raise:
            return 1
        raise
    finally:
        if harness is not None:
            harness.close()


if __name__ == "__main__":
    raise SystemExit(main())
