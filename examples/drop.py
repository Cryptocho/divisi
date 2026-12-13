#!/usr/bin/env python3
"""Create a private, editable 32-bar Melodic Dubstep Drop from a fresh GUI project.

Sound brief: “底层再厚一点，顶上要有点扎。和弦保持长音，让 Kick 压住滤波器，别把整个和弦的音量抽掉。”

The user first opens GUI New (Master), adds the built-in Drop drum kit in trusted
Studio, and leaves the project with no clips or notes. This example never reads
or writes project files, never imports audio, never writes main, and never listens.

Run from the repository root with `.venv/bin/python examples/drop.py`; add
`--with-ab` to create private A (upper-saw bite) and B (Kick-filter contour)
children from the common private base. Review the printed branch/revision names
in Studio before choosing anything to merge.
"""
from __future__ import annotations

import argparse
import math
import sys
import uuid
from dataclasses import dataclass
from fractions import Fraction
from pathlib import Path
from typing import Any, Mapping, Sequence

_REPOSITORY = Path(__file__).resolve().parents[1]
_PYTHON = _REPOSITORY / "python"
if str(_PYTHON) not in sys.path:
    sys.path.insert(0, str(_PYTHON))

from divisi.sdk import DivisiClient, DivisiError, read_grant_file  # noqa: E402


MAIN_BRANCH = "main"
SAMPLE_RATE = 48_000
TEMPO_BPM = 120.0
BAR_QUARTERS = 4
SONG_BARS = 32
DROP_START_QN = 64  # bar 17, inclusive
DROP_END_QN = 96    # bar 25, exclusive

PAD_NAMES = (
    "drop-kick",
    "layered-snare",
    "closed-metal-hat",
    "open-metal-hat",
    "low-tom",
    "multi-hit-clap",
    "wood-rim",
    "wide-metal-crash",
)


class DropExampleError(RuntimeError):
    """A fail-closed precondition or private-candidate error."""


@dataclass(frozen=True)
class DropContext:
    base_revision: str
    project_id: str
    master_track_id: str
    kit_track_id: str
    kit_device_id: str
    pads: Mapping[str, Mapping[str, Any]]
    ids: Mapping[str, str]
    first_new_order: int


def _time(value: int | Fraction) -> dict[str, int]:
    beat = value if isinstance(value, Fraction) else Fraction(value, 1)
    if beat < 0:
        raise ValueError("音乐位置不能早于小节 1")
    return {"numerator": beat.numerator, "denominator": beat.denominator}


def _quarter(value: int | Fraction) -> Fraction:
    return value if isinstance(value, Fraction) else Fraction(value, 1)


def _checked_object(value: Any, label: str) -> Mapping[str, Any]:
    if not isinstance(value, Mapping):
        raise DropExampleError(f"服务返回的 {label} 不是对象，已安全停止。")
    return value


def _safe_id(prefix: str, token: str, suffix: str) -> str:
    value = f"{prefix}.{token}.{suffix}"
    if not value or "/" in value:
        raise DropExampleError("生成了无效对象 ID，已安全停止。")
    return value


def _verify_clean_project(project: Mapping[str, Any], revision: str, token: str) -> DropContext:
    """Accept only the fresh 48 kHz/120 BPM/4-4 Master + built-in Drop-kit state."""
    if not revision or project.get("revision_id") != revision:
        raise DropExampleError("工程快照与检查到的版本不一致，请重试。")
    if int(project.get("sample_rate", 0)) != SAMPLE_RATE:
        raise DropExampleError("起始工程必须为 48 kHz；未创建候选。")
    if project.get("clips"):
        raise DropExampleError("起始工程已有片段；为保护内容，未创建候选。")
    if any(pattern.get("notes") for pattern in project.get("patterns", [])):
        raise DropExampleError("起始工程已有音符；为保护内容，未创建候选。")
    if project.get("automation") or project.get("modulations"):
        raise DropExampleError("起始工程已有自动化或调制；为保护内容，未创建候选。")
    if any(not isinstance(pattern, Mapping) for pattern in project.get("patterns", [])):
        raise DropExampleError("工程包含无法读取的 Pattern，已安全停止。")

    tempo_map = project.get("tempo_map")
    if (not isinstance(tempo_map, list) or len(tempo_map) != 1 or
            tempo_map[0].get("at") != _time(0) or
            float(tempo_map[0].get("bpm", -1.0)) != TEMPO_BPM):
        raise DropExampleError("请先将新工程设为固定 120 BPM；未创建候选。")
    meter = project.get("time_signature_map")
    if (not isinstance(meter, list) or len(meter) != 1 or
            meter[0].get("at") != _time(0) or
            int(meter[0].get("numerator", 0)) != 4 or
            int(meter[0].get("denominator", 0)) != 4):
        raise DropExampleError("起始工程必须是固定 4/4；未创建候选。")

    tracks = project.get("tracks")
    devices = project.get("devices")
    assets = project.get("assets")
    if not isinstance(tracks, list) or not isinstance(devices, list) or not isinstance(assets, list):
        raise DropExampleError("工程快照缺少轨道、设备或素材清单，已安全停止。")
    masters = [track for track in tracks if track.get("kind") == "master"]
    if len(masters) != 1:
        raise DropExampleError("需要且只能有一个 Master 轨道；未创建候选。")
    master_id = str(masters[0].get("id", ""))
    if not master_id:
        raise DropExampleError("Master 轨道缺少稳定 ID，已安全停止。")

    drum_devices = [device for device in devices if device.get("kind") == "drums"]
    if len(drum_devices) != 1:
        raise DropExampleError("请只保留一个由 Studio 添加的内置 Drop 鼓架；未创建候选。")
    drum_device = drum_devices[0]
    kit_id = str(drum_device.get("id", ""))
    pads = drum_device.get("pads")
    if not kit_id or not isinstance(pads, list):
        raise DropExampleError("Drop 鼓架缺少稳定设备 ID 或 Pad 列表，已安全停止。")
    by_name: dict[str, Mapping[str, Any]] = {}
    for pad in pads:
        if not isinstance(pad, Mapping):
            raise DropExampleError("鼓架含有无法识别的 Pad，已安全停止。")
        name = str(pad.get("name", ""))
        if name in PAD_NAMES:
            if name in by_name:
                raise DropExampleError(f"Drop 鼓架的 Pad 名称重复：{name}。")
            if not pad.get("id") or not isinstance(pad.get("key"), int):
                raise DropExampleError(f"Pad {name} 缺少稳定 ID 或 MIDI 键，已安全停止。")
            by_name[name] = pad
    missing = [name for name in PAD_NAMES if name not in by_name]
    if missing:
        raise DropExampleError("鼓架不是当前完整内置 Drop Kit，缺少：" + ", ".join(missing))
    keys = [int(by_name[name]["key"]) for name in PAD_NAMES]
    if any(key < 0 or key > 127 for key in keys) or len(set(keys)) != len(keys):
        raise DropExampleError("Drop 鼓架 MIDI 键无效或重复，已安全停止。")

    kit_tracks = [track for track in tracks if kit_id in track.get("device_ids", [])]
    if len(kit_tracks) != 1 or kit_tracks[0].get("kind") != "instrument":
        raise DropExampleError("无法唯一定位 Drop 鼓架所在乐器轨道，已安全停止。")
    kit_track = kit_tracks[0]
    if set(kit_track.get("device_ids", [])) != {kit_id}:
        raise DropExampleError("鼓架轨道还有其他设备；为保护现有设备链，未创建候选。")
    if set(track.get("id") for track in tracks) != {master_id, str(kit_track.get("id", ""))}:
        raise DropExampleError("工程含有 Master 和鼓架以外的轨道；为保护内容，未创建候选。")
    if set(str(device.get("id", "")) for device in devices) != {kit_id}:
        raise DropExampleError("工程含有 Drop 鼓架以外的设备；为保护设备链，未创建候选。")
    if any(track.get("sends") for track in tracks):
        raise DropExampleError("起始工程已有 Mixer Send；为保护现有路由，未创建候选。")
    if kit_track.get("output_id") not in ("", master_id):
        raise DropExampleError("鼓架轨道已有自定义输出路由；为保护路由，未创建候选。")
    if (not kit_track.get("enabled", True) or kit_track.get("muted", False) or
            kit_track.get("solo", False) or drum_device.get("sidechain_track_id", "")):
        raise DropExampleError("鼓架已有静音、独听或侧链状态；为保护现状，未创建候选。")
    if any(pad.get("output_track_id") for pad in pads):
        raise DropExampleError("Drop Kit Pad 已有自定义总线输出；为保护路由，未创建候选。")

    asset_ids = {str(asset.get("id", "")) for asset in assets}
    pad_asset_ids = {str(by_name[name].get("asset_id", "")) for name in PAD_NAMES}
    device_asset_ids = set(str(asset_id) for asset_id in drum_device.get("asset_ids", []))
    if (not asset_ids or "" in pad_asset_ids or asset_ids != pad_asset_ids or
            device_asset_ids != pad_asset_ids):
        raise DropExampleError("鼓架素材与已导入资产不匹配；未读取或改写素材文件。")

    next_order = max(int(track.get("order", 0)) for track in tracks) + 1
    ids = {
        role: _safe_id("drop", token, role)
        for role in (
            "kick_bus", "snare_bus", "hat_bus", "chord_bus", "reverb_return",
            "sub_track", "mid_saw_track", "upper_saw_track", "pluck_track",
            "reference_track", "sub_synth", "mid_saw_synth", "upper_saw_synth",
            "pluck_synth", "reference_synth", "chord_envelope", "chord_filter",
            "chord_gain", "kick_cutoff_mod", "reverb", "base_drums", "build_drums",
            "drop_drums", "fill_drums", "outro_drums", "upper_hook", "pluck_pattern",
            "reference_pattern", "pluck_turnaround_pattern",
        )
    }
    return DropContext(
        base_revision=revision,
        project_id=str(project.get("id", "")),
        master_track_id=master_id,
        kit_track_id=str(kit_track["id"]),
        kit_device_id=kit_id,
        pads=by_name,
        ids=ids,
        first_new_order=next_order,
    )


def _note(pattern_id: str, index: int, start: int | Fraction, length: int | Fraction,
          pitch: int, velocity: float) -> dict[str, Any]:
    if not 0 <= int(pitch) <= 127 or not 0.0 <= float(velocity) <= 1.0:
        raise ValueError("MIDI 音高或力度超出有效范围")
    return {
        "id": f"{pattern_id}.n{index:03d}",
        "start": _time(start),
        "length": _time(length),
        "pitch": int(pitch),
        "velocity": float(velocity),
        "channel": 0,
    }


def _pattern_op(pattern_id: str, name: str, duration: int,
                note_specs: Sequence[tuple[int | Fraction, int | Fraction, int, float]]) -> dict[str, Any]:
    notes = [_note(pattern_id, i, *spec) for i, spec in enumerate(note_specs)]
    return {"op": "pattern.create", "pattern": {
        "id": pattern_id, "name": name, "loop_duration": _time(duration), "notes": notes,
    }}


def _clip_op(clip_id: str, track_id: str, pattern_id: str,
             start: int, length: int) -> dict[str, Any]:
    return {"op": "clip.create", "clip": {
        "id": clip_id, "track_id": track_id, "start": _time(start),
        "length": _time(length), "pattern_id": pattern_id,
    }}


def _track_op(track_id: str, name: str, kind: str, order: int,
              output_id: str = "", fader_db: float = 0.0, pan: float = 0.0) -> dict[str, Any]:
    track: dict[str, Any] = {
        "id": track_id, "name": name, "kind": kind, "order": order,
        "fader_db": fader_db, "pan": pan,
    }
    if output_id:
        track["output_id"] = output_id
    return {"op": "track.create", "track": track}


def _device_op(device_id: str, kind: str, track_id: str, *, index: int = 0,
               seed: int = 0, parameters: Mapping[str, float] | None = None,
               units: Mapping[str, str] | None = None,
               sidechain_track_id: str | None = None,
               sidechain_pre_fader: bool = True) -> dict[str, Any]:
    device: dict[str, Any] = {
        "id": device_id, "kind": kind, "track_id": track_id,
        "index": index, "seed": seed,
    }
    if parameters:
        device["parameters"] = dict(parameters)
        device["parameter_units"] = dict(units or {})
    if sidechain_track_id:
        device["sidechain_track_id"] = sidechain_track_id
        device["sidechain_pre_fader"] = sidechain_pre_fader
    return {"op": "device.create", "device": device}


_SYNTH_UNITS = {
    "level": "linear", "unison": "voices", "detune_cents": "cents",
    "stereo_width": "normalized", "attack_ms": "ms", "decay_ms": "ms",
    "sustain": "normalized", "release_ms": "ms", "sub_level": "linear",
    "sub_octaves": "octaves", "oscillator2_level": "linear",
    "waveform": "enum", "oscillator2_waveform": "enum",
}


def _synth_patch(*, level: float, unison: int, detune: float, width: float,
                 attack: float, decay: float, sustain: float, release: float,
                 waveform: int = 2, oscillator2_level: float = 0.18,
                 oscillator2_waveform: int = 2) -> dict[str, float]:
    return {
        "level": level, "unison": float(unison), "detune_cents": detune,
        "stereo_width": width, "attack_ms": attack, "decay_ms": decay,
        "sustain": sustain, "release_ms": release, "sub_level": 0.0,
        "sub_octaves": 1.0, "oscillator2_level": oscillator2_level,
        "waveform": float(waveform),
        "oscillator2_waveform": float(oscillator2_waveform),
    }


def _append_drum_pattern(ops: list[dict[str, Any]], context: DropContext, key: str,
                         name: str, duration: int,
                         hits: Sequence[tuple[str, int | Fraction, int | Fraction, float]]) -> str:
    pattern_id = context.ids[key]
    notes = [(at, length, int(context.pads[pad_name]["key"]), velocity)
             for pad_name, at, length, velocity in hits]
    ops.append(_pattern_op(pattern_id, name, duration, notes))
    return pattern_id


def _drum_patterns(context: DropContext) -> tuple[list[dict[str, Any]], list[tuple[str, int, int]]]:
    kick, snare = "drop-kick", "layered-snare"
    closed, opened = "closed-metal-hat", "open-metal-hat"
    tom, clap, rim, crash = "low-tom", "multi-hit-clap", "wood-rim", "wide-metal-crash"
    specs: list[tuple[str, str, int, list[tuple[str, int | Fraction, int | Fraction, float]]]] = []

    intro: list[tuple[str, int | Fraction, int | Fraction, float]] = []
    for bar in range(4):
        base = bar * 4
        intro.append((kick, base, Fraction(1, 2), 0.66 if bar < 2 else 0.72))
        if bar in (1, 3):
            intro.append((snare, base + 2, Fraction(3, 8), 0.60))
        if bar >= 2:
            for eighth in (1, 3, 5, 7):
                intro.append((closed, base + Fraction(eighth, 2), Fraction(1, 8), 0.30))
    specs.append(("base_drums", "序曲 · 留白节拍", 16, intro))

    build: list[tuple[str, int | Fraction, int | Fraction, float]] = []
    for bar in range(4):
        base = bar * 4
        build.append((kick, base, Fraction(1, 2), 0.74))
        if bar in (1, 3):
            build.append((kick, base + Fraction(3, 2), Fraction(3, 8), 0.54))
        build.append((snare, base + 2, Fraction(3, 8), 0.68 + 0.04 * bar))
        for eighth in range(8):
            if bar == 3 and eighth in (0, 1):
                continue
            build.append((closed, base + Fraction(eighth, 2), Fraction(1, 8),
                          0.28 + (0.10 if eighth % 2 == 0 else 0.0)))
    build.extend(((tom, 15, Fraction(1, 8), 0.42),
                  (snare, Fraction(63, 4), Fraction(1, 8), 0.48),
                  (opened, Fraction(31, 2), Fraction(1, 2), 0.42)))
    specs.append(("build_drums", "升温 · 半拍推进", 16, build))

    drop: list[tuple[str, int | Fraction, int | Fraction, float]] = []
    for bar in range(2):
        base = bar * 4
        drop.append((kick, base, Fraction(1, 2), 0.88))
        if bar == 0:
            drop.append((kick, base + Fraction(3, 2), Fraction(3, 8), 0.64))
        else:
            drop.append((kick, base + Fraction(7, 2), Fraction(3, 8), 0.58))
        drop.append((snare, base + 2, Fraction(3, 8), 0.92))
        for eighth in range(8):
            if (bar == 0 and eighth in (0, 1, 4)) or (bar == 1 and eighth in (2, 5)):
                continue
            drop.append((closed, base + Fraction(eighth, 2), Fraction(1, 8),
                         0.40 if eighth % 2 == 0 else 0.30))
        if bar == 1:
            drop.append((opened, base + Fraction(7, 2), Fraction(1, 2), 0.46))
    specs.append(("drop_drums", "主 Drop · 半时重击", 8, drop))

    fill = list(drop)
    fill.extend(((clap, Fraction(27, 4), Fraction(1, 8), 0.34),
                 (snare, Fraction(29, 4), Fraction(1, 8), 0.42),
                 (rim, Fraction(31, 4), Fraction(1, 16), 0.30),
                 (closed, Fraction(15, 2), Fraction(1, 16), 0.32)))
    specs.append(("fill_drums", "主 Drop · 收尾加花", 8, fill))

    outro: list[tuple[str, int | Fraction, int | Fraction, float]] = []
    for bar in range(4):
        base = bar * 4
        if bar in (0, 2):
            outro.append((kick, base, Fraction(1, 2), 0.60))
        if bar in (1, 3):
            outro.append((snare, base + 2, Fraction(3, 8), 0.46))
        for eighth in (1, 3, 5, 7):
            outro.append((closed, base + Fraction(eighth, 2), Fraction(1, 8), 0.24))
    outro.extend(((crash, 0, Fraction(1, 2), 0.38),
                  (tom, 14, Fraction(1, 4), 0.34)))
    specs.append(("outro_drums", "尾声 · 收束", 16, outro))

    ops: list[dict[str, Any]] = []
    for key, name, duration, hits in specs:
        _append_drum_pattern(ops, context, key, name, duration, hits)
    pattern_clips = [
        (context.ids["base_drums"], 0, 16),
        (context.ids["base_drums"], 16, 16),
        (context.ids["build_drums"], 32, 16),
        (context.ids["build_drums"], 48, 16),
        (context.ids["drop_drums"], 64, 8),
        (context.ids["drop_drums"], 72, 8),
        (context.ids["drop_drums"], 80, 8),
        (context.ids["fill_drums"], 88, 8),
        (context.ids["outro_drums"], 96, 16),
        (context.ids["outro_drums"], 112, 16),
    ]
    return ops, pattern_clips


_CHORDS: dict[str, dict[str, Any]] = {
    "fsharp_minor": {"mid": (54, 57, 61, 66), "upper": (78, 85), "sub": 30},
    "d_major": {"mid": (50, 54, 57, 62), "upper": (74, 81), "sub": 26},
    "a_major": {"mid": (57, 61, 64, 69), "upper": (76, 85), "sub": 33},
    "e_major": {"mid": (52, 56, 59, 64), "upper": (76, 83), "sub": 28},
}


def _chord_note_specs(role: str, chord_name: str, duration: int,
                      prefix: str) -> list[tuple[int | Fraction, int | Fraction, int, float]]:
    chord = _CHORDS[chord_name]
    if role == "mid":
        return [(0, duration, pitch, 0.66) for pitch in chord["mid"]]
    if role == "upper":
        return [(0, duration, pitch, 0.34) for pitch in chord["upper"]]
    return [(0, duration, int(chord["sub"]), 0.86)]


def _harmony_operations(context: DropContext) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    ops: list[dict[str, Any]] = []
    clip_ops: list[dict[str, Any]] = []
    roles = {
        "mid": (context.ids["mid_saw_track"], "中层长和弦"),
        "upper": (context.ids["upper_saw_track"], "上层宽和弦"),
        "sub": (context.ids["sub_track"], "居中 Sub 根音"),
    }
    pattern_ids: dict[tuple[str, str], str] = {}
    durations = {"fsharp_minor": 8, "d_major": 8, "a_major": 8,
                 "e_major": 8, "e_short": 4, "e_outro": 12}
    chord_names = {
        "fsharp_minor": "fsharp_minor", "d_major": "d_major",
        "a_major": "a_major", "e_major": "e_major",
        "e_short": "e_major", "e_outro": "e_major",
    }
    for role, (_, display) in roles.items():
        for key, chord_name in chord_names.items():
            pattern_id = _safe_id("drop", context.ids["sub_track"].split(".")[1],
                                  f"{role}.{key}")
            duration = durations[key]
            specs = _chord_note_specs(role, chord_name, duration, pattern_id)
            if role == "mid" and key == "fsharp_minor":
                specs[0] = (0, 8, 54, 0.68)  # the same long voice crosses bar 16 into 17
            ops.append(_pattern_op(pattern_id, f"{display} · {_CHORDS[chord_name]['sub']}",
                                   duration, specs))
            pattern_ids[(role, key)] = pattern_id

    events = [
        (0, "fsharp_minor", 8), (8, "d_major", 8),
        (16, "a_major", 8), (24, "e_major", 8),
        (32, "fsharp_minor", 8), (40, "d_major", 8),
        (48, "a_major", 8), (56, "e_short", 4),
        (60, "fsharp_minor", 8), (68, "d_major", 8),
        (76, "a_major", 8), (84, "e_major", 8),
        (92, "fsharp_minor", 8), (100, "d_major", 8),
        (108, "a_major", 8), (116, "e_outro", 12),
    ]
    clip_serial = 0
    for role, (track_id, _) in roles.items():
        for start, chord_key, length in events:
            pattern_id = pattern_ids[(role, chord_key)]
            clip_ops.append(_clip_op(
                _safe_id("drop", context.ids["sub_track"].split(".")[1], f"chordclip.{clip_serial}"),
                track_id, pattern_id, start, length))
            clip_serial += 1
    return ops, clip_ops


def _upper_hook_operations(context: DropContext) -> list[dict[str, Any]]:
    pattern_id = context.ids["upper_hook"]
    notes: list[tuple[int | Fraction, int | Fraction, int, float]] = []
    hook = ((78, 81, 85), (81, 85, 88), (74, 78, 81), (78, 81, 86),
            (76, 81, 85), (81, 85, 88), (76, 80, 83), (80, 83, 88))
    for bar in range(2):
        for note_index, (offset, pitch_index, length, velocity) in enumerate(
                ((Fraction(1, 2), 0, Fraction(1, 2), 0.44),
                 (Fraction(7, 4), 1, Fraction(1, 2), 0.40),
                 (Fraction(3, 1), 2, Fraction(3, 4), 0.46))):
            notes.append((bar * 4 + offset, length,
                          hook[bar][pitch_index], velocity))
    return [_pattern_op(pattern_id, "上层主题 · 熔光回句", 8, notes)]


def _pluck_operations(context: DropContext) -> list[dict[str, Any]]:
    # Pentatonic answering figures land just after the half-time snare, with
    # syncopation and rests rather than a metronomic quarter-note stream.
    answer = [
        (Fraction(3, 4), Fraction(1, 4), 78, 0.36),
        (Fraction(7, 4), Fraction(1, 4), 81, 0.32),
        (Fraction(5, 2), Fraction(3, 8), 85, 0.42),
        (Fraction(13, 4), Fraction(1, 4), 88, 0.30),
        (Fraction(19, 4), Fraction(1, 4), 83, 0.34),
        (Fraction(13, 2), Fraction(3, 8), 81, 0.40),
    ]
    turnaround = [
        (Fraction(1, 2), Fraction(1, 4), 88, 0.34),
        (Fraction(3, 2), Fraction(1, 4), 85, 0.36),
        (Fraction(11, 4), Fraction(3, 8), 83, 0.42),
        (Fraction(9, 2), Fraction(1, 4), 81, 0.34),
        (Fraction(11, 2), Fraction(1, 4), 85, 0.38),
        (Fraction(27, 4), Fraction(3, 4), 78, 0.44),
    ]
    return [
        _pattern_op(context.ids["pluck_pattern"], "Pluck · 熔光应答（可静音）", 8, answer),
        _pattern_op(context.ids["pluck_turnaround_pattern"], "Pluck · Drop 收尾转句", 8, turnaround),
    ]


def _reference_operations(context: DropContext) -> list[dict[str, Any]]:
    notes = [
        (0, 16, 69, 0.35),
        (24, 4, 81, 0.30),
    ]
    return [_pattern_op(context.ids["reference_pattern"], "参考音 · 默认不进主混音", 32, notes)]


def build_base_operations(project: Mapping[str, Any], revision: str,
                          token: str) -> tuple[DropContext, list[dict[str, Any]]]:
    """Pure planner for the one common arrangement branch; it never contacts Session."""
    context = _verify_clean_project(project, revision, token)
    master_track = next(track for track in project["tracks"]
                        if track.get("id") == context.master_track_id)
    current_master_fader = master_track.get("fader_db", 0.0)
    if (isinstance(current_master_fader, bool) or
            not isinstance(current_master_fader, (int, float)) or
            not math.isfinite(current_master_fader)):
        raise DropExampleError("Master 推子值无效；未创建候选。")
    master_fader_db = min(float(current_master_fader), -3.0)
    ops: list[dict[str, Any]] = [
        {"op": "project.update", "fields": {"name": "雾港 · 熔光 Drop"}},
        {"op": "tempo.set", "bpm": TEMPO_BPM, "at": _time(0)},
        {"op": "track.update", "track_id": context.master_track_id,
         "fields": {"fader_db": master_fader_db}},
    ]
    order = context.first_new_order
    tracks = (
        ("kick_bus", "Kick Bus · 侧链仅取 Kick", "bus", context.master_track_id, -7.0, 0.0),
        ("snare_bus", "Snare Bus · 独立鼓声", "bus", context.master_track_id, -3.0, 0.0),
        ("hat_bus", "Hat Bus · 金属帽", "bus", context.master_track_id, -9.0, 0.0),
        ("chord_bus", "和弦 Bus · Kick 控制低通", "bus", context.master_track_id, -2.0, 0.0),
        ("reverb_return", "Reverb Return · 长音尾韵", "bus", context.master_track_id, 0.0, 0.0),
        ("sub_track", "Sub · 居中根音", "instrument", context.master_track_id, -2.0, 0.0),
        ("mid_saw_track", "中层 Saw · 长和弦", "instrument", context.ids["chord_bus"], -3.0, 0.0),
        ("upper_saw_track", "上层 Saw · 宽度与咬合", "instrument", context.ids["chord_bus"], -4.0, 0.0),
        ("pluck_track", "Pluck · 可独立静音", "instrument", context.ids["chord_bus"], -4.5, 0.0),
        ("reference_track", "参考音 · 默认排除", "reference", "", 0.0, 0.0),
    )
    for offset, (role, name, kind, output_id, fader, pan) in enumerate(tracks):
        ops.append(_track_op(context.ids[role], name, kind, order + offset,
                             output_id, fader, pan))

    # Only the observed Drop Kick pad leaves the rack for this bus. Snare and
    # both hats have separate buses; neither can enter the cutoff detector.
    pad_routes = (
        ("drop-kick", context.ids["kick_bus"]),
        ("layered-snare", context.ids["snare_bus"]),
        ("closed-metal-hat", context.ids["hat_bus"]),
        ("open-metal-hat", context.ids["hat_bus"]),
    )
    for pad_name, target_bus in pad_routes:
        pad_id = str(context.pads[pad_name]["id"])
        ops.append({"op": "pad.update", "device_id": context.kit_device_id,
                    "pad_id": pad_id,
                    "fields": {"output_track_id": target_bus}})

    # The follower stays on the chord bus and reads the pre-fader Kick Bus.
    # Its named /out port is the only cutoff modulation source; the filter's
    # internal detector depth stays zero so there is no double attenuation.
    ops.append(_device_op(
        context.ids["chord_envelope"], "envelope", context.ids["chord_bus"], index=0,
        seed=0xD1A1510,
        parameters={"attack_ms": 2.0, "release_ms": 150.0},
        units={"attack_ms": "ms", "release_ms": "ms"},
        sidechain_track_id=context.ids["kick_bus"], sidechain_pre_fader=True))
    ops.append(_device_op(
        context.ids["chord_filter"], "filter", context.ids["chord_bus"], index=1,
        seed=0xD1A151E,
        parameters={"cutoff": 12_000.0, "resonance": 0.70710678, "mode": 4.0,
                    "depth_octaves": 0.0, "attack_ms": 2.0, "release_ms": 150.0},
        units={"cutoff": "Hz", "resonance": "Q", "mode": "enum",
               "depth_octaves": "octave", "attack_ms": "ms", "release_ms": "ms"}))
    ops.append(_device_op(
        context.ids["chord_gain"], "gain", context.ids["chord_bus"], index=2,
        seed=0xD1A1520,
        parameters={"gain_db": 0.0}, units={"gain_db": "dB"}))
    ops.append({
        "op": "modulation.connect",
        "id": context.ids["kick_cutoff_mod"],
        "source": f"{context.ids['chord_envelope']}/out",
        "target": f"{context.ids['chord_filter']}/cutoff",
        "depth": -3.0,
        "unit": "octave",
        "bipolar": False,
    })
    ops.append(_device_op(
        context.ids["reverb"], "reverb", context.ids["reverb_return"], index=0,
        seed=0xD1A1530,
        parameters={"room_size": 0.80, "damping": 0.32, "wet": 1.0},
        units={"room_size": "linear", "damping": "linear", "wet": "%"}))

    synth_specs = (
        ("sub_synth", context.ids["sub_track"], 0xD1A1540,
         _synth_patch(level=0.78, unison=1, detune=0.0, width=0.0,
                      attack=18.0, decay=90.0, sustain=0.90, release=180.0,
                      waveform=0, oscillator2_level=0.0, oscillator2_waveform=0)),
        ("mid_saw_synth", context.ids["mid_saw_track"], 0xD1A1550,
         _synth_patch(level=0.48, unison=4, detune=10.0, width=0.32,
                      attack=28.0, decay=150.0, sustain=0.76, release=360.0,
                      waveform=2, oscillator2_level=0.18, oscillator2_waveform=2)),
        ("upper_saw_synth", context.ids["upper_saw_track"], 0xD1A1560,
         _synth_patch(level=0.46, unison=8, detune=18.0, width=0.82,
                      attack=24.0, decay=130.0, sustain=0.62, release=300.0,
                      waveform=2, oscillator2_level=0.22, oscillator2_waveform=2)),
        ("pluck_synth", context.ids["pluck_track"], 0xD1A1570,
         # Sine fundamental with a restrained triangle partial for a round glass tone.
         _synth_patch(level=0.60, unison=1, detune=0.0, width=0.0,
                      attack=4.0, decay=280.0, sustain=0.08, release=220.0,
                      waveform=0, oscillator2_level=0.38, oscillator2_waveform=1)),
        ("reference_synth", context.ids["reference_track"], 0xD1A1580,
         _synth_patch(level=0.18, unison=1, detune=0.0, width=0.0,
                      attack=2.0, decay=0.0, sustain=1.0, release=20.0,
                      waveform=0, oscillator2_level=0.0, oscillator2_waveform=0)),
    )
    for key, track_id, seed, parameters in synth_specs:
        ops.append(_device_op(context.ids[key], "synth", track_id, seed=seed,
                              parameters=parameters, units=_SYNTH_UNITS))

    ops.append({"op": "routing.send.add", "track_id": context.ids["chord_bus"],
                "id": _safe_id("drop", token, "chords.to.reverb"),
                "target_track_id": context.ids["reverb_return"],
                "gain": 0.18, "pre_fader": False, "sidechain": False})

    drum_ops, drum_clips = _drum_patterns(context)
    ops.extend(drum_ops)
    for index, (pattern_id, start, length) in enumerate(drum_clips):
        ops.append(_clip_op(_safe_id("drop", token, f"drumclip.{index}"),
                            context.kit_track_id, pattern_id, start, length))

    harmony_ops, harmony_clips = _harmony_operations(context)
    ops.extend(harmony_ops)
    ops.extend(harmony_clips)

    ops.extend(_upper_hook_operations(context))
    for index, start in enumerate((64, 72, 80)):
        ops.append(_clip_op(_safe_id("drop", token, f"upperhook.{index}"),
                            context.ids["upper_saw_track"], context.ids["upper_hook"],
                            start, 8))
    ops.extend(_pluck_operations(context))
    for index, start in enumerate((64, 72, 80)):
        ops.append(_clip_op(_safe_id("drop", token, f"pluckclip.{index}"),
                            context.ids["pluck_track"], context.ids["pluck_pattern"],
                            start, 8))
    ops.append(_clip_op(_safe_id("drop", token, "pluckclip.turnaround"),
                        context.ids["pluck_track"], context.ids["pluck_turnaround_pattern"],
                        88, 8))
    ops.extend(_reference_operations(context))
    ops.append(_clip_op(_safe_id("drop", token, "reference.clip"),
                        context.ids["reference_track"], context.ids["reference_pattern"],
                        64, 32))
    return context, ops


def build_saw_candidate_ops(context: DropContext) -> list[dict[str, Any]]:
    """Candidate A changes only the upper-saw voice/color, never notes or low end."""
    return [
        {"op": "parameter.set", "target": f"{context.ids['upper_saw_synth']}/unison",
         "value": 10, "unit": "voices"},
        {"op": "parameter.set", "target": f"{context.ids['upper_saw_synth']}/detune_cents",
         "value": 32.0, "unit": "cents"},
        {"op": "parameter.set", "target": f"{context.ids['upper_saw_synth']}/stereo_width",
         "value": 0.98, "unit": "normalized"},
        _device_op(
            _safe_id("drop", context.ids["sub_track"].split(".")[1], "upper.saturation"),
            "saturation", context.ids["upper_saw_track"], index=1, seed=0xD1A1590,
            parameters={"drive_db": 5.5, "mix": 0.34, "oversample": 0.0},
            units={"drive_db": "dB", "mix": "%", "oversample": "bool"}),
    ]


def build_filter_candidate_ops(context: DropContext) -> list[dict[str, Any]]:
    """Candidate B shapes Kick-envelope recovery while preserving manual cutoff."""
    # Short downbeat releases let each main Kick bite then recover; syncopated
    # Kicks get a longer tail. The final point restores the shared base release
    # at the exclusive end of the Drop so B does not hold its response afterward.
    release_profile = (
        (0, 75.0), (Fraction(3, 2), 210.0),
        (4, 90.0), (Fraction(15, 2), 220.0),
    )
    points = [
        {"at": _time(DROP_START_QN + block + offset), "value": value}
        for block in (0, 8, 16, 24)
        for offset, value in release_profile
    ]
    points.append({"at": _time(DROP_END_QN), "value": 150.0})
    return [{
        "op": "automation.create",
        "automation": {
            "id": _safe_id("drop", context.ids["sub_track"].split(".")[1], "kick.recovery"),
            "target": f"{context.ids['chord_envelope']}/release_ms",
            "unit": "ms",
            "interpolation": "step",
            "points": points,
        },
    }]


def _require_private_branch(branch: str) -> None:
    if not branch or branch == MAIN_BRANCH:
        raise DropExampleError("安全保护：候选分支必须是私有分支，绝不写入 main。")


def _create_private_branch(client: DivisiClient, name: str, from_revision: str) -> str:
    _require_private_branch(name)
    created = client.branch(name, from_revision=from_revision, private=True)
    if created.get("branch") != name or created.get("private") is not True:
        raise DropExampleError("服务未确认私有候选分支；停止后续编辑。")
    head = created.get("head_revision")
    if not isinstance(head, str) or not head:
        raise DropExampleError("候选分支缺少实际 head revision，已停止。")
    return head


def _edit_and_commit(client: DivisiClient, branch: str, expected_head: str,
                     operations: Sequence[Mapping[str, Any]], label: str) -> str:
    _require_private_branch(branch)
    if not operations:
        raise DropExampleError("拒绝提交空候选。")
    staged = client.edit(branch, expected_head, operations, label=label)
    if staged.get("branch") != branch or staged.get("base_revision") != expected_head:
        raise DropExampleError("服务返回的暂存基线与请求不一致，未提交。")
    transaction_id = staged.get("transaction_id")
    if not isinstance(transaction_id, str) or not transaction_id:
        raise DropExampleError("服务未返回暂存事务 ID，未提交。")
    committed = client.commit(branch, transaction_id, expected_head)
    if committed.get("branch") != branch:
        raise DropExampleError("服务提交到了非预期分支，立即停止。")
    revision = committed.get("revision")
    if not isinstance(revision, str) or not revision:
        raise DropExampleError("服务未返回实际提交 revision。")
    return revision


def _inspect_start(client: DivisiClient, token: str) -> tuple[DropContext, Mapping[str, Any]]:
    summary = _checked_object(client.inspect(branch=MAIN_BRANCH, object="summary", limit=100),
                              "工程摘要")
    if summary.get("branch") != MAIN_BRANCH:
        raise DropExampleError("只能从 main 的当前 Master 工程建立候选。")
    revision = str(summary.get("revision", ""))
    if not revision:
        raise DropExampleError("服务未返回 main 的实际 revision，已安全停止。")
    full = _checked_object(client.inspect(branch=MAIN_BRANCH, revision=revision,
                                          object="project", limit=100), "工程快照")
    if full.get("branch") != MAIN_BRANCH or full.get("revision") != revision:
        raise DropExampleError("工程快照不是刚才检查的 main revision，已安全停止。")
    project = _checked_object(full.get("data"), "工程数据")
    return _verify_clean_project(project, revision, token), project


def _client_auth(client_identity: str | None, grant_file: str | None) -> tuple[str, str]:
    if client_identity is None and grant_file is None:
        # Legacy socket mode is intentionally ungranted; this identity is
        # random and independent of the recipe's --prefix branch names.
        return f"production-drop-{uuid.uuid4().hex[:12]}", ""
    if client_identity is None or grant_file is None:
        raise DropExampleError("--client-identity 与 --grant-file 必须同时提供，或同时省略。")
    if not client_identity.strip():
        raise DropExampleError("--client-identity 不能为空。")
    try:
        grant = read_grant_file(grant_file)
    except (OSError, ValueError):
        raise DropExampleError("授权文件不可读或不符合 owner-only 权限要求；未连接 Gateway。") from None
    return client_identity, grant


def run(*, socket_path: str | None, with_ab: bool, prefix: str | None = None,
        client_identity: str | None = None, grant_file: str | None = None) -> int:
    token = prefix or uuid.uuid4().hex[:10]
    if not token.replace("-", "").isalnum():
        raise DropExampleError("--prefix 只允许字母、数字与连字符。")
    identity, grant = _client_auth(client_identity, grant_file)
    # Explicit empty grant is deliberate when the paired opt-in flags are absent.
    # This recipe never requests audio/image or reads hidden credential sources.
    with DivisiClient(
        socket_path=socket_path,
        client_identity=identity,
        grant=grant,
        capabilities={"audio": False, "image": False,
                      "structured_data": True, "local_file_refs": False},
        timeout=30.0,
    ) as client:
        context, project = _inspect_start(client, token)
        pad_summary = ", ".join(
            f"{name}={context.pads[name]['id']} (MIDI {context.pads[name]['key']})"
            for name in PAD_NAMES
        )
        print(f"已从 inspect 读取 Drop Kit {context.kit_device_id} 与 Pad：{pad_summary}")
        print(f"工程锚定 revision：{context.base_revision}；32 小节，试听区间 [17,25) / [64,96) 四分音符。")
        context, base_ops = build_base_operations(project, context.base_revision, token)
        base_name = f"drop-{token}-base"
        base_head = _create_private_branch(client, base_name, context.base_revision)
        print(f"已创建私有基线分支：{base_name}（from {base_head}）；不会修改 main。")
        base_revision = _edit_and_commit(
            client, base_name, base_head, base_ops, "制作 32 小节熔光 Drop 基线")
        print(f"基线候选已提交：{base_name} · revision {base_revision}")
        if with_ab:
            candidates = (
                ("A", build_saw_candidate_ops, "上层 Saw 咬合与宽度"),
                ("B", build_filter_candidate_ops, "Kick 驱动的 Cutoff 开合"),
            )
            for label, make_ops, description in candidates:
                name = f"drop-{token}-{label}"
                head = _create_private_branch(client, name, base_revision)
                revision = _edit_and_commit(
                    client, name, head, make_ops(context),
                    f"候选 {label}：{description}（共享基线 MIDI）")
                print(f"私有候选 {label}：{name} · revision {revision}（from {base_revision}）")
        else:
            print("本次只创建了基线，不能事后给它追加 A/B。需要一组对照时，请在首次运行时加 --with-ab。")
            print("也可以从仍只含内置鼓组的 main 另建一组：保留连接和授权参数，使用 --with-ab --prefix <未用过的新前缀>。新组不会改动本次基线。")
        print("完成：所有写入都位于私有候选分支。请在 Studio 人工检查并决定是否接管/合并。")
    return 0


class _SafeArgumentParser(argparse.ArgumentParser):
    def error(self, message: str) -> None:
        raise DropExampleError("命令行参数无效；为保护凭据，不显示原始参数。")


def _parser() -> argparse.ArgumentParser:
    help_text = """Studio setup and least privilege:
  In Studio, create a fresh 48 kHz / 120 BPM / 4/4 project and add only the
  built-in Drop drum kit. Leave the project empty (no clips or notes).
  Issue the host grant to the exact --client-identity name. Allow only reading
  main and creating private branches; do not allow main writes, merges, media,
  or execution. This example reads main and writes only private base/A/B branches.
  It never imports media, requests audio/images, executes project code, or merges.
  Supply --client-identity and an owner-only --grant-file together; inline grants
  are not accepted. Without both, an independent random identity and explicit
  empty grant are used for intentional legacy --socket mode. --prefix affects
  only project/branch names, never the client identity."""
    parser = _SafeArgumentParser(
        description="从 Studio 新建且仅装入内置 Drop 鼓架的工程，生成私有可编辑 Drop 候选。",
        epilog=help_text,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--socket", help="本机 Divisi Gateway 绝对 Unix socket；默认读取 DIVISI_SOCKET。")
    parser.add_argument("--client-identity", metavar="NAME",
                        help="与 Studio 发放的 grant 绑定的身份名；必须与 --grant-file 配对。")
    parser.add_argument("--grant-file", metavar="PATH",
                        help="owner-only UTF-8 grant 文件；由 SDK 安全读取，不接受内联 token。")
    parser.add_argument("--with-ab", action="store_true",
                        help="在共同基线之外创建私有 A（上层 Saw）与 B（Filter）子候选。")
    parser.add_argument("--prefix", help="项目/分支复现用 ID 前缀；只能含字母、数字、连字符，与身份无关。")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    try:
        args = _parser().parse_args(argv)
        return run(socket_path=args.socket, with_ab=args.with_ab, prefix=args.prefix,
                   client_identity=args.client_identity, grant_file=args.grant_file)
    except DropExampleError as exc:
        print(f"安全中止：{exc}", file=sys.stderr)
        return 2
    except DivisiError:
        print("Gateway 请求失败；为避免回显敏感信息，原始错误已隐藏。", file=sys.stderr)
        print("未向 main 写入；如已创建私有分支，请在 Studio 中人工检查。", file=sys.stderr)
        return 3
    except (OSError, ValueError):
        print("本地授权文件、连接或请求参数无效；原始错误已隐藏。", file=sys.stderr)
        print("请确认 GUI 工程服务正在运行，并检查 DIVISI_SOCKET / --socket。", file=sys.stderr)
        return 4


if __name__ == "__main__":
    raise SystemExit(main())