#!/usr/bin/env python3
"""Independent offline black-box verification for the production divisi-cli.

Requires only Python's standard library and an already-built divisi-cli. Linux
network isolation is mandatory; the test fails closed if a new network namespace
cannot be proven. All project, cache, and evidence paths are private to this run.
"""
from __future__ import annotations

import argparse
import array
import hashlib
import json
import math
import os
import platform
import shutil
import socket
import re
import stat
import struct
import subprocess
import sys
import time
from collections import defaultdict
from fractions import Fraction
from pathlib import Path
from typing import Any, Iterable

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT / "tests" / "workflow") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tests" / "workflow"))

from paths import CLI as DEFAULT_CLI, OUTPUT_DIR  # noqa: E402


SCRIPT_VERSION = 1
SAMPLE_RATE = 48_000
START_FRAME = 1_536_000
END_FRAME = 2_304_000
FRAME_COUNT = END_FRAME - START_FRAME
MIDI_PPQN = 960
REFERENCE_ID = "demo.reference"
PLUCK_ID = "demo.pluck"
CHORD_TRACKS = {"demo.mid_saw", "demo.upper_saw", "demo.sub"}
EXPECTED_TRACK_IDS = {
    "demo.kick", "demo.snare", "demo.hat", "demo.sub", "demo.mid_saw",
    "demo.upper_saw", "demo.pluck", "demo.chord_bus", "demo.reverb_return",
    REFERENCE_ID, "demo.master",
}


class VerificationFailure(RuntimeError):
    pass


def need(condition: bool, message: str) -> None:
    if not condition:
        raise VerificationFailure(message)


def jsonable(value: Any) -> Any:
    if isinstance(value, Path):
        return str(value)
    if isinstance(value, Fraction):
        return {"numerator": value.numerator, "denominator": value.denominator}
    if isinstance(value, dict):
        return {str(key): jsonable(item) for key, item in value.items()}
    if isinstance(value, set):
        return sorted(jsonable(item) for item in value)
    if isinstance(value, (list, tuple)):
        return [jsonable(item) for item in value]
    return value

def content_summary(value: Any) -> dict[str, Any]:
    encoded = json.dumps(jsonable(value), ensure_ascii=False, sort_keys=True,
                         separators=(",", ":")).encode("utf-8")
    return {"sha256": hashlib.sha256(encoded).hexdigest(), "canonical_bytes": len(encoded)}


def midi_summary(events: list[tuple[int, int, int, int, int]]) -> dict[str, Any]:
    return {"event_count": len(events), **content_summary(events)}


def varlen(data: bytes, offset: int, end: int) -> tuple[int, int]:
    value = 0
    for _ in range(4):
        need(offset < end, "truncated MIDI variable-length quantity")
        byte = data[offset]
        offset += 1
        value = (value << 7) | (byte & 0x7F)
        if not byte & 0x80:
            return value, offset
    raise VerificationFailure("MIDI variable-length quantity exceeds four bytes")


def parse_smf(path: Path) -> dict[str, Any]:
    data = path.read_bytes()
    need(len(data) >= 14 and data[:4] == b"MThd", f"{path}: missing SMF header")
    header_size, fmt, track_count, division = struct.unpack_from(">IHHH", data, 4)
    need(header_size == 6, f"{path}: invalid SMF header length {header_size}")
    need(fmt == 1, f"{path}: expected format-1 SMF, got {fmt}")
    need(not division & 0x8000 and division > 0, f"{path}: invalid PPQN division {division}")
    cursor = 14
    tracks = []
    for track_number in range(track_count):
        need(cursor + 8 <= len(data) and data[cursor:cursor + 4] == b"MTrk",
             f"{path}: missing track chunk {track_number}")
        chunk_size = struct.unpack_from(">I", data, cursor + 4)[0]
        cursor += 8
        end = cursor + chunk_size
        need(end <= len(data), f"{path}: truncated track chunk {track_number}")
        tick = 0
        status: int | None = None
        name: str | None = None
        eot_tick: int | None = None
        note_ons: list[dict[str, int]] = []
        note_offs: list[dict[str, int]] = []
        meta: list[dict[str, Any]] = []
        while cursor < end:
            delta, cursor = varlen(data, cursor, end)
            tick += delta
            need(cursor < end, f"{path}: missing event in track {track_number}")
            first = data[cursor]
            if first & 0x80:
                cursor += 1
                event_status = first
                if event_status < 0xF0:
                    status = event_status
                elif event_status not in (0xFF, 0xF0, 0xF7):
                    raise VerificationFailure(f"{path}: unsupported MIDI system status 0x{event_status:02x}")
            else:
                need(status is not None, f"{path}: running status without prior status")
                event_status = status
            if event_status == 0xFF:
                need(cursor < end, f"{path}: truncated MIDI meta event")
                meta_type = data[cursor]
                cursor += 1
                length, cursor = varlen(data, cursor, end)
                need(cursor + length <= end, f"{path}: truncated MIDI meta payload")
                payload = data[cursor:cursor + length]
                cursor += length
                if meta_type == 0x03:
                    name = payload.decode("utf-8", errors="replace")
                if meta_type == 0x2F:
                    need(length == 0, f"{path}: malformed end-of-track event")
                    eot_tick = tick
                    need(cursor == end, f"{path}: data follows end-of-track")
                    break
                meta.append({"type": meta_type, "tick": tick, "data_hex": payload.hex()})
                continue
            if event_status in (0xF0, 0xF7):
                length, cursor = varlen(data, cursor, end)
                need(cursor + length <= end, f"{path}: truncated SysEx payload")
                cursor += length
                continue
            kind = event_status >> 4
            channel = event_status & 0x0F
            size = 1 if kind in (0xC, 0xD) else 2
            if first & 0x80:
                data_start = cursor
            else:
                data_start = cursor
            need(data_start + size <= end, f"{path}: truncated channel event")
            a = data[data_start]
            b = data[data_start + 1] if size == 2 else 0
            cursor = data_start + size
            need(a < 0x80 and (size == 1 or b < 0x80), f"{path}: invalid channel data byte")
            if kind == 0x9 and b > 0:
                note_ons.append({"tick": tick, "channel": channel, "pitch": a, "velocity": b})
            elif kind == 0x8 or (kind == 0x9 and b == 0):
                note_offs.append({"tick": tick, "channel": channel, "pitch": a, "velocity": b})
        need(eot_tick is not None, f"{path}: missing end-of-track on track {track_number}")
        tracks.append({"name": name, "end_tick": eot_tick, "note_ons": note_ons,
                       "note_offs": note_offs, "meta": meta})
        cursor = end
    need(cursor == len(data), f"{path}: trailing bytes after declared SMF tracks")
    return {"format": fmt, "track_count": track_count, "division": division, "tracks": tracks}



def wav_info(path: Path) -> dict[str, Any]:
    size = path.stat().st_size
    with path.open("rb") as source:
        head = source.read(12)
        need(len(head) == 12 and head[:4] == b"RIFF" and head[8:] == b"WAVE",
             f"{path}: not RIFF/WAVE")
        need(struct.unpack_from("<I", head, 4)[0] == size - 8,
             f"{path}: RIFF declared file size does not match actual size")
        cursor = 12
        fmt = None
        data_range = None
        while cursor + 8 <= size:
            source.seek(cursor)
            chunk_header = source.read(8)
            tag, length = chunk_header[:4], struct.unpack_from("<I", chunk_header, 4)[0]
            payload = cursor + 8
            chunk_end = payload + length
            need(chunk_end <= size, f"{path}: truncated WAV chunk {tag!r}")
            if tag == b"fmt ":
                need(length >= 16, f"{path}: short fmt chunk")
                source.seek(payload)
                raw = source.read(min(length, 64))
                code, channels, sample_rate, byte_rate, block_align, bits = struct.unpack_from(
                    "<HHIIHH", raw)
                if code == 0xFFFE and length >= 40:
                    code = struct.unpack_from("<H", raw, 24)[0]
                fmt = (code, channels, sample_rate, byte_rate, block_align, bits)
            elif tag == b"data":
                data_range = (payload, length)
            cursor = chunk_end + (length & 1)
        need(cursor == size and fmt is not None and data_range is not None,
             f"{path}: incomplete WAV chunk table")
    code, channels, sample_rate, byte_rate, block_align, bits = fmt
    offset, data_size = data_range
    need(code == 3 and bits == 32, f"{path}: expected IEEE float32, got format={code}, bits={bits}")
    need(channels == 2 and block_align == channels * 4,
         f"{path}: expected stereo float32, got channels={channels}, block_align={block_align}")
    need(byte_rate == sample_rate * block_align,
         f"{path}: inconsistent byte rate {byte_rate} for {sample_rate} Hz/{block_align}-byte frames")
    need(data_size % block_align == 0, f"{path}: WAV data is not frame-aligned")
    frames = data_size // block_align
    return {"path": str(path), "size_bytes": size, "format": "IEEE-float32", "channels": channels,
            "sample_rate": sample_rate, "byte_rate": byte_rate, "bits_per_sample": bits,
            "block_align": block_align, "frames": frames, "data_offset": offset, "data_bytes": data_size}


def wav_metrics(path: Path) -> dict[str, Any]:
    info = wav_info(path)
    square_sum = 0.0
    samples = 0
    peak = 0.0
    with path.open("rb") as source:
        source.seek(info["data_offset"])
        remaining = info["data_bytes"]
        while remaining:
            block = source.read(min(remaining, 256 * 1024))
            need(bool(block) and len(block) % 4 == 0, f"{path}: short or unaligned float data")
            values = array.array("f")
            values.frombytes(block)
            if sys.byteorder != "little":
                values.byteswap()
            for value in values:
                need(math.isfinite(value), f"{path}: non-finite WAV sample")
                absolute = abs(value)
                if absolute > peak:
                    peak = absolute
                square_sum += value * value
            samples += len(values)
            remaining -= len(block)
    need(samples == info["frames"] * info["channels"], f"{path}: sample count does not match frame count")
    rms = math.sqrt(square_sum / samples) if samples else 0.0
    return {**info, "rms": rms, "peak": peak, "rms_dbfs": dbfs(rms), "peak_dbfs": dbfs(peak)}


def dbfs(level: float) -> float | None:
    return 20.0 * math.log10(level) if level > 0.0 else None


def compare_wav(left: Path, right: Path, *, left_start_frame: int = 0) -> dict[str, Any]:
    a = wav_info(left)
    b = wav_info(right)
    for key in ("format", "channels", "sample_rate", "bits_per_sample", "block_align"):
        need(a[key] == b[key], f"WAV format mismatch {key}: {left}={a[key]}, {right}={b[key]}")
    need(a["frames"] - left_start_frame == b["frames"],
         f"WAV frame mismatch: {left} cropped at {left_start_frame} versus {right}")
    square_sum = 0.0
    samples = 0
    peak = 0.0
    with left.open("rb") as lsrc, right.open("rb") as rsrc:
        lsrc.seek(a["data_offset"] + left_start_frame * a["block_align"])
        rsrc.seek(b["data_offset"])
        remaining = b["data_bytes"]
        while remaining:
            amount = min(remaining, 256 * 1024)
            lb, rb = lsrc.read(amount), rsrc.read(amount)
            need(len(lb) == amount and len(rb) == amount and amount % 4 == 0,
                 "short WAV block while comparing rendered audio")
            lv, rv = array.array("f"), array.array("f")
            lv.frombytes(lb)
            rv.frombytes(rb)
            if sys.byteorder != "little":
                lv.byteswap()
                rv.byteswap()
            need(len(lv) == len(rv), "unequal sample counts while comparing audio")
            for x, y in zip(lv, rv):
                need(math.isfinite(x) and math.isfinite(y), "non-finite sample in audio comparison")
                diff = x - y
                square_sum += diff * diff
                samples += 1
                peak = max(peak, abs(diff))
            remaining -= amount
    rms = math.sqrt(square_sum / samples) if samples else 0.0
    return {"left": str(left), "right": str(right), "left_start_frame": left_start_frame,
            "frames": b["frames"], "residual_rms": rms, "residual_dbfs": dbfs(rms),
            "residual_peak": peak, "compared_samples": samples}


def parse_time(value: dict[str, int]) -> Fraction:
    return Fraction(int(value["numerator"]), int(value["denominator"]))


def round_half_up(value: Fraction) -> int:
    need(value >= 0, f"round_half_up requires a non-negative value: {value}")
    return (2 * value.numerator + value.denominator) // (2 * value.denominator)


def tempo_frame(project: dict[str, Any], beat: Fraction) -> int:
    points = sorted(project["tempo_map"], key=lambda point: parse_time(point["at"]))
    need(bool(points), "project has no tempo map")
    current_beat = parse_time(points[0]["at"])
    need(current_beat == 0, "independent MIDI verifier expects tempo map to start at beat zero")
    bpm = Fraction(str(points[0]["bpm"]))
    seconds = Fraction(0)
    for point in points[1:]:
        next_beat = parse_time(point["at"])
        if next_beat >= beat:
            break
        seconds += (next_beat - current_beat) * 60 / bpm
        current_beat = next_beat
        bpm = Fraction(str(point["bpm"]))
    seconds += (beat - current_beat) * 60 / bpm
    return round_half_up(seconds * int(project["sample_rate"]))


def tempo_beat_at_frame(project: dict[str, Any], frame: int) -> Fraction:
    points = sorted(project["tempo_map"], key=lambda point: parse_time(point["at"]))
    remaining_seconds = Fraction(frame, int(project["sample_rate"]))
    beat = parse_time(points[0]["at"])
    bpm = Fraction(str(points[0]["bpm"]))
    for point in points[1:]:
        next_beat = parse_time(point["at"])
        span_seconds = (next_beat - beat) * 60 / bpm
        if remaining_seconds < span_seconds:
            return beat + remaining_seconds * bpm / 60
        remaining_seconds -= span_seconds
        beat = next_beat
        bpm = Fraction(str(point["bpm"]))
    return beat + remaining_seconds * bpm / 60


def tick_at(project: dict[str, Any], beat: Fraction, origin: Fraction) -> int:
    return round_half_up((beat - origin) * MIDI_PPQN)


def expected_midi(project: dict[str, Any], start_frame: int, end_frame: int) -> dict[str, list[tuple[int, int, int, int, int]]]:
    """Expand the file-format model independently into sorted note events.

    Event tuples are (tick, on/off, channel, pitch, velocity); off has on/off=0
    and velocity 0. Frame conversion and tick quantization mirror the public
    format's documented fixed precision, without consulting production code.
    """
    tracks = {track["id"]: track for track in project["tracks"]}
    patterns = {pattern["id"]: pattern for pattern in project["patterns"]}
    origin = tempo_beat_at_frame(project, start_frame)
    finish = tempo_beat_at_frame(project, end_frame)
    expected: dict[str, list[tuple[int, int, int, int, int]]] = defaultdict(list)
    for clip in project["clips"]:
        track_id = clip["track_id"]
        if track_id not in tracks or tracks[track_id]["kind"] in ("reference", "master"):
            continue
        pattern_id = clip.get("pattern_id")
        if not pattern_id:
            continue
        pattern = patterns[pattern_id]
        clip_start = parse_time(clip["start"])
        clip_length = parse_time(clip["length"])
        source_offset = parse_time(clip.get("source_offset", {"numerator": 0, "denominator": 1}))
        period = parse_time(pattern.get("loop_duration", {"numerator": 0, "denominator": 1}))
        if period <= 0:
            period = max((parse_time(n["start"]) + parse_time(n["length"]) for n in pattern["notes"]),
                         default=Fraction(4))
            if period <= 0:
                period = Fraction(4)
        repetitions: list[tuple[dict[str, Any], int, Fraction, Fraction]] = []
        for note in pattern["notes"]:
            note_start = parse_time(note["start"])
            note_length = parse_time(note["length"])
            note_end = note_start + note_length
            first = max(0, (source_offset - note_end) // period + 1) if clip.get("loop") and note_end <= source_offset else 0
            repetition = first
            while True:
                raw_start = repetition * period + note_start - source_offset
                if raw_start >= clip_length:
                    break
                raw_end = raw_start + note_length
                local_start = max(Fraction(0), raw_start)
                local_end = min(clip_length, raw_end)
                if local_end > local_start:
                    repetitions.append((note, repetition, local_start, local_end))
                if not clip.get("loop"):
                    break
                repetition += 1
        for note, _, local_start, local_end in repetitions:
            start_beat = clip_start + local_start
            end_beat = clip_start + local_end
            note_start_frame = max(tempo_frame(project, start_beat), tempo_frame(project, clip_start))
            note_end_frame = min(tempo_frame(project, end_beat), tempo_frame(project, clip_start + clip_length))
            if note_end_frame <= start_frame or note_start_frame >= end_frame:
                continue
            clipped_start = max(note_start_frame, start_frame)
            clipped_end = min(note_end_frame, end_frame)
            if clipped_end <= clipped_start:
                continue
            on_beat = origin if note_start_frame <= start_frame else start_beat
            off_beat = finish if note_end_frame >= end_frame else end_beat
            on_tick = tick_at(project, on_beat, origin)
            off_tick = tick_at(project, off_beat, origin)
            if off_tick <= on_tick:
                continue
            pitch = min(127, max(0, int(note["pitch"]) + int(clip.get("transpose", 0))))
            velocity_value = min(1.0, max(0.0, float(note["velocity"]) * float(clip.get("gain", 1.0))))
            velocity = min(127, max(1, math.floor(velocity_value * 127.0 + 0.5)))
            channel = int(note.get("channel", 0))
            expected[track_id].append((on_tick, 1, channel, pitch, velocity))
            expected[track_id].append((off_tick, 0, channel, pitch, 0))
    return {track_id: sorted(events) for track_id, events in expected.items()}


def actual_midi_by_name(parsed: dict[str, Any], project: dict[str, Any]) -> tuple[dict[str, list[tuple[int, int, int, int, int]]], dict[str, int]]:
    track_by_name = {track["name"]: track["id"] for track in project["tracks"]}
    events: dict[str, list[tuple[int, int, int, int, int]]] = defaultdict(list)
    endings: dict[str, int] = {}
    for item in parsed["tracks"]:
        if item["name"] is None:
            continue
        need(item["name"] in track_by_name,
             f"MIDI contains unknown arrangement track {item['name']!r}")
        track_id = track_by_name[item["name"]]
        need(track_id not in endings, f"MIDI repeats track name {item['name']!r}")
        events[track_id]  # Preserve empty arrangement tracks.
        endings[track_id] = item["end_tick"]
        for note in item["note_ons"]:
            events[track_id].append((note["tick"], 1, note["channel"], note["pitch"], note["velocity"]))
        for note in item["note_offs"]:
            events[track_id].append((note["tick"], 0, note["channel"], note["pitch"], 0))
    return {track_id: sorted(items) for track_id, items in events.items()}, endings


class CliRunner:
    def __init__(self, cli: Path, environment: dict[str, str], wrapper: list[str],
                 evidence: dict[str, Any], cwd: Path):
        self.cli = cli
        self.environment = environment
        self.wrapper = wrapper
        self.evidence = evidence
        self.cwd = cwd

    def run(self, label: str, arguments: Iterable[str], *, expected_status: int = 0,
            stdout_path: Path | None = None, timeout: int = 600) -> subprocess.CompletedProcess[str]:
        argv = [*self.wrapper, str(self.cli), *map(str, arguments)]
        output_file = None
        try:
            if stdout_path is not None:
                stdout_path.parent.mkdir(parents=True, exist_ok=True)
                output_file = stdout_path.open("wb")
            result = subprocess.run(argv, env=self.environment, cwd=self.cwd,
                                    stdout=output_file or subprocess.PIPE,
                                    stderr=subprocess.PIPE, timeout=timeout, check=False)
            stdout_bytes = b"" if output_file is not None else result.stdout
            stderr = result.stderr.decode("utf-8", errors="replace")
            stdout = stdout_bytes.decode("utf-8", errors="replace")
            step = {"name": label, "command": argv, "expected_status": expected_status,
                    "actual_status": result.returncode, "stdout_path": str(stdout_path) if stdout_path else None,
                    "stdout_bytes": stdout_path.stat().st_size if stdout_path and stdout_path.exists() else len(stdout_bytes),
                    "stdout_excerpt": stdout[-800:] if stdout else "",
                    "stderr_excerpt": stderr[-1200:] if stderr else ""}
            self.evidence["steps"].append(step)
            if result.returncode != expected_status:
                raise VerificationFailure(
                    f"{label}: expected exit {expected_status}, got {result.returncode}; "
                    f"stderr={stderr[-1000:]!r} stdout={stdout[-500:]!r}")
            return subprocess.CompletedProcess(argv, result.returncode, stdout, stderr)
        except (OSError, subprocess.TimeoutExpired) as exc:
            self.evidence["steps"].append({"name": label, "command": argv,
                                           "expected_status": expected_status, "error": str(exc)})
            raise VerificationFailure(f"{label}: failed to execute divisi-cli: {exc}") from exc
        finally:
            if output_file is not None:
                output_file.close()


def probe_script() -> str:
    return """import json,os,socket
routes={}
for family,address in ((socket.AF_INET,'198.51.100.1'),(socket.AF_INET6,'2001:db8::1')):
    sock=socket.socket(family,socket.SOCK_DGRAM)
    try:
        sock.connect((address,9))
        routes[str(family)]='routable'
    except OSError as error:
        routes[str(family)]=error.errno
    finally:
        sock.close()
print(json.dumps({'netns':os.stat('/proc/self/ns/net').st_ino,
                  'interfaces':[name for _,name in socket.if_nameindex()],
                  'external_route_probes':routes}))
"""


def network_wrapper(scratch: Path, py: Path) -> tuple[list[str], dict[str, Any]]:
    host_ns = os.stat("/proc/self/ns/net").st_ino
    candidates: list[tuple[str, list[str]]] = []
    unshare = shutil.which("unshare")
    if unshare:
        candidates.append(("unshare-user-net", [unshare, "--user", "--map-root-user", "--net", "--"]))
    bwrap = shutil.which("bwrap")
    if bwrap:
        candidates.append(("bubblewrap-net", [bwrap, "--die-with-parent", "--unshare-net",
                                               "--ro-bind", "/", "/", "--dev", "/dev",
                                               "--proc", "/proc", "--bind", str(scratch), str(scratch), "--"]))
    failures = []
    for name, wrapper in candidates:
        command = [*wrapper, str(py), "-c", probe_script()]
        try:
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, timeout=15, check=False)
            if result.returncode != 0:
                failures.append({"method": name, "return_code": result.returncode,
                                 "stderr": result.stderr.strip()[-500:]})
                continue
            detail = json.loads(result.stdout)
            names = detail.get("interfaces", [])
            routes = detail.get("external_route_probes", {})
            isolated = (detail.get("netns") != host_ns and all(item == "lo" for item in names)
                        and routes.get(str(socket.AF_INET)) not in (None, "routable")
                        and routes.get(str(socket.AF_INET6)) not in (None, "routable"))
            if not isolated:
                failures.append({"method": name, "observed": detail,
                                 "reason": "namespace unchanged, external interface visible, or AF_INET/6 route present"})
                continue
            return wrapper, {"method": name, "host_network_namespace_inode": host_ns,
                             "isolated_network_namespace_inode": detail["netns"],
                             "visible_interfaces": names, "external_route_probes": routes,
                             "proof": "new network namespace; no non-loopback interface; AF_INET/AF_INET6 route probes fail"}
        except (OSError, subprocess.TimeoutExpired, ValueError) as exc:
            failures.append({"method": name, "error": str(exc)})
    raise VerificationFailure("could not prove AF_INET/AF_INET6 isolation using Linux unshare/bwrap; "
                              f"attempts={failures!r}")


def private_environment(root: Path) -> tuple[dict[str, str], dict[str, Path]]:
    dirs = {key: root / name for key, name in {
        "home": "home", "config": "xdg-config", "cache": "xdg-cache",
        "data": "xdg-data", "state": "xdg-state", "runtime": "xdg-runtime",
        "tmp": "tmp", "work": "work",
    }.items()}
    for path in dirs.values():
        path.mkdir(parents=True, exist_ok=True)
    dirs["runtime"].chmod(0o700)
    env = {"PATH": os.defpath, "HOME": str(dirs["home"]),
           "XDG_CONFIG_HOME": str(dirs["config"]), "XDG_CACHE_HOME": str(dirs["cache"]),
           "XDG_DATA_HOME": str(dirs["data"]), "XDG_STATE_HOME": str(dirs["state"]),
           "XDG_RUNTIME_DIR": str(dirs["runtime"]), "TMPDIR": str(dirs["tmp"]),
           "LANG": "C.UTF-8", "LC_ALL": "C.UTF-8", "TZ": "UTC"}
    return env, dirs


def record_check(evidence: dict[str, Any], name: str, expected: Any, actual: Any, passed: bool,
                 detail: str | None = None) -> None:
    row = {"name": name, "expected": jsonable(expected), "actual": jsonable(actual),
           "status": "passed" if passed else "failed"}
    if detail:
        row["detail"] = detail
    evidence["checks"].append(row)
    if not passed:
        raise VerificationFailure(f"{name}: expected {expected!r}, actual {actual!r}")


def check_eq(evidence: dict[str, Any], name: str, expected: Any, actual: Any) -> None:
    record_check(evidence, name, expected, actual, expected == actual)


def check_true(evidence: dict[str, Any], name: str, actual: Any, detail: str | None = None) -> None:
    record_check(evidence, name, True, bool(actual), bool(actual), detail)


def check_residual(evidence: dict[str, Any], name: str, result: dict[str, Any], max_dbfs: float) -> None:
    level = result["residual_dbfs"]
    passed = level is None or level <= max_dbfs
    record_check(evidence, name, f"residual <= {max_dbfs} dBFS", result, passed)


def check_audible_difference(evidence: dict[str, Any], name: str, result: dict[str, Any], min_dbfs: float) -> None:
    level = result["residual_dbfs"]
    passed = level is not None and level >= min_dbfs
    record_check(evidence, name, f"residual >= {min_dbfs} dBFS", result, passed)


def change_reference(project: dict[str, Any]) -> dict[str, Any]:
    changed = json.loads(json.dumps(project))
    ref = next(track for track in changed["tracks"] if track["id"] == REFERENCE_ID)
    ref["fader_db"] = 18.0
    devices = {device["id"]: device for device in changed["devices"]}
    for device_id in ref["device_ids"]:
        device = devices[device_id]
        if device["kind"] == "synth":
            device["parameters"]["level"] = 2.0
    pattern_ids = {clip["pattern_id"] for clip in changed["clips"] if clip["track_id"] == REFERENCE_ID}
    for pattern in changed["patterns"]:
        if pattern["id"] in pattern_ids:
            for index, note in enumerate(pattern["notes"]):
                note["pitch"] = 21 + index * 17
                note["velocity"] = 1.0
    return changed


def check_fixture(project: dict[str, Any], evidence: dict[str, Any]) -> None:
    check_eq(evidence, "fixture.sample_rate", SAMPLE_RATE, project["sample_rate"])
    check_eq(evidence, "fixture.tempo_bpm", 120.0, project["tempo_map"][0]["bpm"])
    check_eq(evidence, "fixture.time_signature", {"numerator": 4, "denominator": 4},
             {"numerator": project["time_signature_map"][0]["numerator"],
              "denominator": project["time_signature_map"][0]["denominator"]})
    track_ids = {track["id"] for track in project["tracks"]}
    check_eq(evidence, "fixture.track_ids", EXPECTED_TRACK_IDS, track_ids)
    need(all(track.get("kind") == "reference" for track in project["tracks"]
             if track["id"] == REFERENCE_ID), "fixture reference track has wrong kind")
    reference_pattern_ids = {clip["pattern_id"] for clip in project["clips"]
                             if clip["track_id"] == REFERENCE_ID}
    reference_pitches = {note["pitch"] for pattern in project["patterns"]
                         if pattern["id"] in reference_pattern_ids for note in pattern["notes"]}
    check_eq(evidence, "fixture.reference_test_tones", {69, 81}, reference_pitches)
    check_true(evidence, "fixture.standard_audition", any(
        clip["track_id"] == "demo.mid_saw" and parse_time(clip["length"]) >= Fraction(128)
        for clip in project["clips"]), "standard 32-bar clip is present")
    check_true(evidence, "fixture.pattern_layers", all(
        any(clip["track_id"] == track_id and clip.get("pattern_id") for clip in project["clips"])
        for track_id in EXPECTED_TRACK_IDS - {"demo.chord_bus", "demo.reverb_return", REFERENCE_ID, "demo.master"}),
        "kick, snare, hat, sub, both saws, and Pluck are arranged as editable MIDI patterns")


def validate_export(project: dict[str, Any], export_dir: Path, evidence: dict[str, Any]) -> tuple[dict[str, Any], dict[str, dict[str, Any]]]:
    manifest_path = export_dir / "manifest.json"
    need(manifest_path.is_file(), f"export manifest missing: {manifest_path}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    check_eq(evidence, "export.frame_interval", [START_FRAME, END_FRAME],
             [manifest["start_frame"], manifest["end_frame"]])
    check_eq(evidence, "export.sample_rate", SAMPLE_RATE, manifest["sample_rate"])
    check_eq(evidence, "export.tail_frames", 0, manifest["tail_frames"])
    check_eq(evidence, "export.wav_encoding", "float32", manifest["wav_encoding"])
    check_eq(evidence, "export.manifest_format_version", 1, manifest["format_version"])
    check_eq(evidence, "export.delivery_algorithm_version", 1, manifest["delivery_algorithm_version"])
    check_eq(evidence, "export.project_schema_version", project["schema_version"],
             manifest["project_schema_version"])
    check_eq(evidence, "export.midi_ppqn", MIDI_PPQN, manifest["midi_ppqn"])
    evidence["versions"] = {"cli_sha256": evidence["cli"]["sha256"],
                            "project_schema": manifest["project_schema_version"],
                            "export_manifest": manifest["format_version"],
                            "delivery_algorithm": manifest["delivery_algorithm_version"],
                            "midi_ppqn": manifest["midi_ppqn"]}
    check_true(evidence, "export.reference_excluded", not manifest["reference_tracks_included"],
               "manifest explicitly declares reference_tracks_included=false")
    check_eq(evidence, "export.revision", project["revision_id"], manifest["revision_id"])
    tracks = {track["id"]: track for track in project["tracks"]}
    eligible = {key for key, track in tracks.items() if track["kind"] not in ("reference", "master")}
    sources = {key for key, track in tracks.items() if track["kind"] in ("instrument", "audio")}
    buses = {key for key, track in tracks.items() if track["kind"] == "bus"}
    input_sends = {send["target_track_id"] for track in project["tracks"]
                   for send in track.get("sends", []) if not send.get("sidechain", False)}
    devices = {device["id"]: device for device in project["devices"]}
    returns = {track_id for track_id in buses & input_sends if any(
        devices[device_id]["kind"] not in ("synth", "sampler", "drums")
        for device_id in tracks[track_id].get("device_ids", []) if device_id in devices)}
    ordinary_buses = buses - returns
    artifacts = manifest["artifacts"]
    check_eq(evidence, "export.single_stereo_mix", 1,
             sum(1 for item in artifacts if item["kind"] == "stereo_mix"))
    check_eq(evidence, "export.single_midi_arrangement", 1,
             sum(1 for item in artifacts if item["kind"] == "midi"))
    kinds: dict[str, set[str]] = defaultdict(set)
    metrics: dict[str, dict[str, Any]] = {}
    midi_path = None
    for item in artifacts:
        filename = item["file_name"]
        need(Path(filename).name == filename and filename not in (".", ".."),
             f"unsafe artifact filename from manifest: {filename!r}")
        path = export_dir / filename
        need(path.is_file(), f"manifest artifact missing on disk: {path}")
        if item["kind"] == "midi":
            check_true(evidence, "export.midi_frame_range",
                       item["start_frame"] == START_FRAME and item["frames"] == FRAME_COUNT
                       and item["sample_rate"] == SAMPLE_RATE,
                       f"manifest start/count/rate={item['start_frame']}/{item['frames']}/{item['sample_rate']}")
            midi_path = path
            continue
        check_true(evidence, f"export.artifact_frame_range.{filename}",
                   item["start_frame"] == START_FRAME and item["frames"] == FRAME_COUNT
                   and item["sample_rate"] == SAMPLE_RATE,
                   f"manifest start/count/rate={item['start_frame']}/{item['frames']}/{item['sample_rate']}")
        info = wav_metrics(path)
        check_eq(evidence, f"export.wav_frame_count.{filename}", FRAME_COUNT, info["frames"])
        check_eq(evidence, f"export.wav_rate_channels.{filename}", [SAMPLE_RATE, 2],
                 [info["sample_rate"], info["channels"]])
        check_true(evidence, f"export.wav_manifest_stats.{filename}",
                   abs(info["rms"] - float(item["rms"])) < 1e-6
                   and abs(info["peak"] - float(item["peak"])) < 1e-6,
                   f"independent RMS/peak={info['rms']}/{info['peak']}; manifest={item['rms']}/{item['peak']}")
        metrics[filename] = {"kind": item["kind"], "track_id": item["track_id"],
                             "manifest_rms": item["rms"], "manifest_peak": item["peak"], **info}
        if item["kind"] != "stereo_mix":
            kinds[item["track_id"]].add(item["kind"])
        if item["kind"] == "stereo_mix":
            check_eq(evidence, "export.stereo_mix_frame_count", FRAME_COUNT, info["frames"])
            evidence["paths"]["mix"] = str(path)
    need(midi_path is not None, "export did not produce arrangement.mid")
    evidence["paths"]["midi"] = str(midi_path)
    check_true(evidence, "export.dry_stems_all_tracks", all("dry_stem" in kinds[key] for key in eligible),
               f"eligible={sorted(eligible)}, observed={ {key: sorted(value) for key, value in kinds.items()} }")
    check_true(evidence, "export.wet_stems_all_sources", all("wet_stem" in kinds[key] for key in sources),
               f"source track IDs={sorted(sources)}")
    check_true(evidence, "export.bus_stems", all("bus" in kinds[key] for key in ordinary_buses),
               f"bus IDs={sorted(ordinary_buses)}")
    check_true(evidence, "export.effect_returns", all("effect_return" in kinds[key] for key in returns),
               f"effect-return IDs={sorted(returns)}")
    check_true(evidence, "export.all_source_layers_audible", all(
        any(metrics[name]["rms_dbfs"] is not None and metrics[name]["rms_dbfs"] > -100.0
            for name in metrics if metrics[name]["track_id"] == track_id
            and metrics[name]["kind"] in ("dry_stem", "wet_stem")) for track_id in sources),
        "each source track has independently measured nonzero dry or wet audio above -100 dBFS")
    check_true(evidence, "export.bus_layers_audible", all(
        any(metrics[name]["rms_dbfs"] is not None and metrics[name]["rms_dbfs"] > -100.0
            for name in metrics if metrics[name]["track_id"] == track_id
            and metrics[name]["kind"] in ("bus", "effect_return")) for track_id in ordinary_buses | returns),
        "each chord bus and effect return has independently measured audio above -100 dBFS")
    need("mix.wav" in metrics, "export did not produce a stereo mix WAV")
    evidence["audio_artifacts"] = metrics
    return manifest, {"midi_path": midi_path, "mix_path": export_dir / "mix.wav", "metrics": metrics}


def verify_midi(project: dict[str, Any], midi_path: Path, evidence: dict[str, Any], pluck_muted_project: dict[str, Any]) -> dict[str, Any]:
    parsed = parse_smf(midi_path)
    expected = expected_midi(project, START_FRAME, END_FRAME)
    expected_muted = expected_midi(pluck_muted_project, START_FRAME, END_FRAME)
    check_eq(evidence, "midi.format", 1, parsed["format"])
    check_eq(evidence, "midi.ppqn", MIDI_PPQN, parsed["division"])
    actual, endings = actual_midi_by_name(parsed, project)
    expected_track_ids = {track["id"] for track in project["tracks"]
                          if track["kind"] not in ("reference", "master")}
    check_eq(evidence, "midi.arrangement_tracks", expected_track_ids, set(actual))
    check_eq(evidence, "midi.track_count", len(expected_track_ids) + 1, parsed["track_count"])
    check_eq(evidence, "midi.end_tick_by_track", {key: MIDI_PPQN * 32 for key in expected_track_ids},
             {key: endings.get(key) for key in expected_track_ids})
    check_true(evidence, "midi.no_reference_track", REFERENCE_ID not in actual,
               "reference track is absent from exported MIDI arrangement")
    for track_id in expected_track_ids:
        expected_events = expected.get(track_id, [])
        actual_events = actual.get(track_id, [])
        record_check(evidence, f"midi.notes_match_patterns.{track_id}",
                     midi_summary(expected_events), midi_summary(actual_events),
                     expected_events == actual_events,
                     "independent SMF note-on/off ticks, channel, pitch, velocity, rests, and clipping")
    expected_chords = {key: expected.get(key, []) for key in sorted(CHORD_TRACKS)}
    muted_chords = {key: expected_muted.get(key, []) for key in sorted(CHORD_TRACKS)}
    record_check(evidence, "midi.pluck_mute_does_not_edit_chord_arrangement",
                 content_summary(expected_chords), content_summary(muted_chords),
                 expected_chords == muted_chords)
    record_check(evidence, "midi.pluck_mute_preserves_full_pattern_expansion",
                 content_summary(expected), content_summary(expected_muted),
                 expected == expected_muted)
    conductor = parsed["tracks"][0]
    tempo_meta = [event for event in conductor["meta"] if event["type"] == 0x51]
    signature_meta = [event for event in conductor["meta"] if event["type"] == 0x58]
    need(bool(tempo_meta) and bool(signature_meta), "MIDI conductor track lacks tempo or time signature metadata")
    evidence["midi"] = {"path": str(midi_path), "format": parsed["format"],
                        "track_count": parsed["track_count"], "division_ppqn": parsed["division"],
                        "note_event_count": sum(len(items) for items in actual.values()),
                        "expected_note_event_count": sum(len(items) for items in expected.values()),
                        "tempo_meta": tempo_meta, "time_signature_meta": signature_meta,
                        "track_note_event_counts": {key: len(value) for key, value in actual.items()},
                        "track_end_ticks": endings}
    return parsed


def clear_private_cache(dirs: dict[str, Path]) -> dict[str, Any]:
    emptied = []
    for path in (dirs["cache"], dirs["home"] / ".cache"):
        path.mkdir(parents=True, exist_ok=True)
        for child in path.iterdir():
            if child.is_dir() and not child.is_symlink():
                shutil.rmtree(child)
            else:
                child.unlink()
        emptied.append({"path": str(path), "remaining_entries": list(path.iterdir())})
    return jsonable(emptied)


def run_suite(cli: Path, artifacts_root: Path) -> dict[str, Any]:
    run_id = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + f"-{os.getpid()}"
    run_root = artifacts_root / "runs" / run_id
    run_root.mkdir(parents=True, exist_ok=False)
    env, dirs = private_environment(run_root / "private")
    evidence: dict[str, Any] = {"script_version": SCRIPT_VERSION, "status": "running",
                                "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                                "system": {"platform": platform.platform(), "python": sys.version,
                                           "kernel": platform.release()},
                                "cli": {"path": str(cli), "size_bytes": cli.stat().st_size,
                                        "sha256": hashlib.sha256(cli.read_bytes()).hexdigest()},
                                "environment": {"HOME": env["HOME"], "XDG_CONFIG_HOME": env["XDG_CONFIG_HOME"],
                                                "XDG_CACHE_HOME": env["XDG_CACHE_HOME"],
                                                "XDG_DATA_HOME": env["XDG_DATA_HOME"],
                                                "XDG_STATE_HOME": env["XDG_STATE_HOME"],
                                                "XDG_RUNTIME_DIR": env["XDG_RUNTIME_DIR"],
                                                "TMPDIR": env["TMPDIR"], "display_variables_removed": True,
                                                "plugin_path_variables_removed": True},
                                "paths": {"run_root": str(run_root), "evidence": str(artifacts_root / "offline-evidence.json")},
                                "steps": [], "checks": [], "audio_comparisons": {}}
    wrapper: list[str] = []
    try:
        wrapper, network = network_wrapper(run_root, Path(sys.executable))
        evidence["network_isolation"] = network
        runner = CliRunner(cli, env, wrapper, evidence, dirs["work"])
        display_keys = {"DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS"}
        plugin_keys = {"QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "LV2_PATH", "LADSPA_PATH",
                       "VST_PATH", "VST3_PATH", "CLAP_PATH", "AU_PLUGIN_PATH"}
        check_true(evidence, "environment.no_display_session", not (display_keys & env.keys()),
                   "display server environment variables are absent from the CLI environment")
        check_true(evidence, "environment.no_plugin_search_paths", not (plugin_keys & env.keys()),
                   "Qt, LV2, LADSPA, VST, VST3, CLAP and Audio Unit plugin paths are absent")
        evidence["environment"]["child_environment_keys"] = sorted(env)
        runner.run("cli_help", ["--help"])
        project_dir = dirs["work"]
        source = project_dir / "standard.divisi"
        original_json = project_dir / "snapshot-original.json"
        source_snapshot = project_dir / "snapshot-from-divisi.json"
        runner.run("create_standard_fixture", ["fixture", "--variant", "filter", "--out", source], timeout=120)
        runner.run("snapshot_reopened_repository", ["snapshot", "--project", source],
                   stdout_path=source_snapshot, timeout=120)
        project = json.loads(source_snapshot.read_text(encoding="utf-8"))
        need(project["revision_id"], "fixture snapshot has no committed revision ID")
        # The test JSON begins with the CLI's own file-format writer output.
        runner.run("write_cli_fixture_json", ["fixture", "--variant", "filter", "--out", original_json], timeout=120)
        # Compare the committed snapshot against fixture JSON from the same public writer.
        fixture_file_project = json.loads(original_json.read_text(encoding="utf-8"))
        fixture_roundtrip_path = project_dir / "snapshot-of-cli-fixture.json"
        runner.run("reopen_cli_fixture_json", ["snapshot", "--project", original_json],
                   stdout_path=fixture_roundtrip_path, timeout=120)
        fixture_roundtrip = json.loads(fixture_roundtrip_path.read_text(encoding="utf-8"))
        record_check(evidence, "fixture.cli_json_roundtrip",
                     content_summary(fixture_file_project), content_summary(fixture_roundtrip),
                     fixture_file_project == fixture_roundtrip)
        project_canonical = json.loads(json.dumps(project))
        fixture_canonical = json.loads(json.dumps(fixture_file_project))
        for canonical in (project_canonical, fixture_canonical):
            canonical.pop("revision_id", None)
            canonical.pop("parent_revision_id", None)
        record_check(evidence, "fixture.repository_and_cli_json_match",
                     content_summary(project_canonical), content_summary(fixture_canonical),
                     project_canonical == fixture_canonical)
        check_fixture(project, evidence)
        evidence["project"] = {"id": project["id"], "revision_id": project["revision_id"],
                               "schema_version": project["schema_version"], "sample_rate": project["sample_rate"],
                               "tempo_bpm": project["tempo_map"][0]["bpm"], "tracks": len(project["tracks"]),
                               "patterns": len(project["patterns"]), "clips": len(project["clips"]),
                               "managed_assets": len(project.get("assets", []))}
        evidence["paths"].update({"source_divisi": str(source), "source_snapshot": str(source_snapshot),
                                  "cli_fixture_json": str(original_json),
                                  "cli_fixture_roundtrip": str(fixture_roundtrip_path)})

        # The complete A12 committed selection is also the standard eight-bar audition.
        export_dir = project_dir / "delivered"
        runner.run("export_committed_selection", ["export", "--project", source, "--revision", project["revision_id"],
                   "--out", export_dir, "--start-frame", START_FRAME, "--frames", FRAME_COUNT,
                   "--stems", "both", "--buses", "--returns", "--midi"], timeout=600)
        evidence["paths"]["export_directory"] = str(export_dir)
        manifest, exported = validate_export(project, export_dir, evidence)
        midi_muted_variant = json.loads(json.dumps(project))
        next(track for track in midi_muted_variant["tracks"] if track["id"] == PLUCK_ID)["muted"] = True
        verify_midi(project, exported["midi_path"], evidence, midi_muted_variant)
        check_eq(evidence, "export.frame_count_768000", FRAME_COUNT, manifest["end_frame"] - manifest["start_frame"])
        mix_path = exported["mix_path"]
        runner.run("render_selection_from_divisi", ["render", "--project", source, "--start-frame", START_FRAME,
                   "--frames", FRAME_COUNT, "--out", project_dir / "from-divisi.wav"], timeout=600)
        repo_render = project_dir / "from-divisi.wav"
        evidence["paths"]["divisi_render"] = str(repo_render)
        repo_metrics = wav_metrics(repo_render)
        check_eq(evidence, "render.reopened_divisi_frames", FRAME_COUNT, repo_metrics["frames"])
        evidence["audio_artifacts"]["from-divisi.wav"] = {"kind": "render", "track_id": "", **repo_metrics}
        comparison = compare_wav(mix_path, repo_render)
        evidence["audio_comparisons"]["delivered_mix_vs_divisi_render"] = comparison
        check_residual(evidence, "render.export_matches_independent_cli_render", comparison, -90.0)

        # Render the immutable committed snapshot JSON emitted by the public snapshot command.
        runner.run("render_committed_snapshot_json", ["render", "--project", source_snapshot,
                   "--start-frame", START_FRAME, "--frames", FRAME_COUNT,
                   "--out", project_dir / "from-json.wav"], timeout=600)
        json_render = project_dir / "from-json.wav"
        evidence["paths"]["snapshot_json_render"] = str(json_render)
        json_comparison = compare_wav(mix_path, json_render)
        evidence["audio_comparisons"]["delivered_mix_vs_committed_snapshot_json"] = json_comparison
        check_residual(evidence, "render.export_matches_committed_snapshot_json", json_comparison, -90.0)

        # A private JSON project gives the reference track a missing managed asset
        # without changing the repository under test. The render should still use
        # every eligible asset and ignore only this excluded reference dependency.
        reference_audio_track = next((track for track in project["tracks"]
                                      if track["id"] == REFERENCE_ID), None)
        need(reference_audio_track is not None, "offline fixture has no reference track")
        source_clip = next((clip for clip in project["clips"]
                            if clip["track_id"] == REFERENCE_ID), None)
        need(source_clip is not None, "offline fixture has no reference clip for media render")
        reference_render_root = project_dir / "reference-only-render"
        reference_asset_root = reference_render_root / "assets"
        reference_asset_root.mkdir(parents=True, exist_ok=False)
        reference_render_project = json.loads(json.dumps(project))
        existing_hashes = {asset.get("content_hash", "") for asset in project.get("assets", [])}
        missing_hash = hashlib.sha256(b"offline missing reference-only media").hexdigest()
        while missing_hash in existing_hashes:
            missing_hash = hashlib.sha256(missing_hash.encode("ascii")).hexdigest()
        for asset in reference_render_project.get("assets", []):
            asset_hash = asset["content_hash"]
            original_uri = Path(asset["uri"])
            original_asset = original_uri if original_uri.is_absolute() else source / original_uri
            if not original_asset.is_file():
                original_asset = source / "assets" / asset_hash
            need(original_asset.is_file(), f"fixture source asset is missing: {original_asset}")
            shutil.copyfile(original_asset, reference_asset_root / asset_hash)
            asset["uri"] = f"assets/{asset_hash}"
        missing_asset = {
            "id": "offline.reference.missing-asset", "content_hash": missing_hash,
            "media_type": "audio/wav", "uri": f"assets/{missing_hash}",
            "sample_rate": project["sample_rate"], "channels": 2, "frames": 8192,
        }
        reference_render_project.setdefault("assets", []).append(missing_asset)
        missing_clip = dict(source_clip)
        missing_clip.update({"id": "offline.reference.missing-clip", "track_id": REFERENCE_ID,
                             "pattern_id": "", "asset_id": missing_asset["id"],
                             "source_start_frame": 0, "source_end_frame": 8192})
        reference_render_project["clips"].append(missing_clip)
        reference_project_path = reference_render_root / "reference-render.json"
        reference_project_path.write_text(json.dumps(reference_render_project, ensure_ascii=False) + "\n",
                                          encoding="utf-8")
        missing_ref_render = reference_render_root / "missing-reference.wav"
        runner.run("render_with_missing_reference_only_asset",
                   ["render", "--project", reference_project_path, "--start-frame", 0,
                    "--frames", 2_048, "--out", missing_ref_render], timeout=120)
        missing_ref_metrics = wav_metrics(missing_ref_render)
        check_true(evidence, "render.missing_reference_only_asset_is_ignored",
                   missing_ref_metrics["frames"] == 2_048 and missing_ref_metrics["peak"] > 0.0,
                   str(missing_ref_metrics))
        corrupt_ref_path = reference_asset_root / missing_hash
        corrupt_ref_path.write_bytes(b"corrupt reference-only audio")
        corrupt_ref_render = reference_render_root / "corrupt-reference.wav"
        runner.run("render_with_corrupt_reference_only_asset",
                   ["render", "--project", reference_project_path, "--start-frame", 0,
                    "--frames", 2_048, "--out", corrupt_ref_render], timeout=120)
        corrupt_ref_metrics = wav_metrics(corrupt_ref_render)
        check_true(evidence, "render.corrupt_reference_only_asset_is_ignored",
                   corrupt_ref_metrics["frames"] == 2_048 and corrupt_ref_metrics["peak"] > 0.0,
                   str(corrupt_ref_metrics))

        altered_reference = change_reference(project)
        ref_path = project_dir / "reference-altered.json"
        ref_path.write_text(json.dumps(altered_reference, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        runner.run("reopen_altered_reference_snapshot", ["snapshot", "--project", ref_path],
                   stdout_path=project_dir / "reference-altered-reopened.json", timeout=120)
        reread_reference = json.loads((project_dir / "reference-altered-reopened.json").read_text(encoding="utf-8"))
        check_true(evidence, "reference.variant_independently_changed", reread_reference != project,
                   "reference fader/device level/note pitches are materially changed in a separately reopened JSON snapshot")
        runner.run("render_reference_altered_json", ["render", "--project", ref_path, "--start-frame", START_FRAME,
                   "--frames", FRAME_COUNT, "--out", project_dir / "reference-altered.wav"], timeout=600)
        reference_render = project_dir / "reference-altered.wav"
        reference_comparison = compare_wav(json_render, reference_render)
        evidence["audio_comparisons"]["original_vs_reference_altered"] = reference_comparison
        check_residual(evidence, "reference.alteration_cannot_leak_into_delivery", reference_comparison, -90.0)
        reference_export_comparison = compare_wav(mix_path, reference_render)
        evidence["audio_comparisons"]["delivery_vs_reference_altered"] = reference_export_comparison
        check_residual(evidence, "reference.altered_fixture_vs_delivery", reference_export_comparison, -90.0)

        # Pluck is a separate editable layer; mutate only its mute state and prove audible impact.
        muted = json.loads(json.dumps(project))
        pluck = next(track for track in muted["tracks"] if track["id"] == PLUCK_ID)
        pluck["muted"] = True
        original_chord_snapshot = {"tracks": [track for track in project["tracks"] if track["id"] in CHORD_TRACKS],
                                   "clips": [clip for clip in project["clips"] if clip["track_id"] in CHORD_TRACKS],
                                   "patterns": [pattern for pattern in project["patterns"]
                                                if any(clip["pattern_id"] == pattern["id"] for clip in project["clips"]
                                                       if clip["track_id"] in CHORD_TRACKS)]}
        muted_path = project_dir / "pluck-muted.json"
        muted_path.write_text(json.dumps(muted, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        runner.run("reopen_pluck_muted_snapshot", ["snapshot", "--project", muted_path],
                   stdout_path=project_dir / "pluck-muted-reopened.json", timeout=120)
        muted_reopened = json.loads((project_dir / "pluck-muted-reopened.json").read_text(encoding="utf-8"))
        check_true(evidence, "pluck.mute_editable_and_persisted",
                   next(track for track in muted_reopened["tracks"] if track["id"] == PLUCK_ID)["muted"],
                   "snapshot command successfully decodes and re-encodes the user edit")
        reopened_chord_snapshot = {
            "tracks": [track for track in muted_reopened["tracks"] if track["id"] in CHORD_TRACKS],
            "clips": [clip for clip in muted_reopened["clips"] if clip["track_id"] in CHORD_TRACKS],
            "patterns": [pattern for pattern in muted_reopened["patterns"]
                         if any(clip["pattern_id"] == pattern["id"] for clip in muted_reopened["clips"]
                                if clip["track_id"] in CHORD_TRACKS)]}
        record_check(evidence, "pluck.mute_leaves_chord_tracks_clips_patterns_unchanged",
                     content_summary(original_chord_snapshot), content_summary(reopened_chord_snapshot),
                     original_chord_snapshot == reopened_chord_snapshot)
        runner.run("render_pluck_muted_snapshot", ["render", "--project",
                   project_dir / "pluck-muted-reopened.json", "--start-frame", START_FRAME,
                   "--frames", FRAME_COUNT, "--out", project_dir / "pluck-muted.wav"], timeout=600)
        muted_render = project_dir / "pluck-muted.wav"
        pluck_comparison = compare_wav(json_render, muted_render)
        evidence["audio_comparisons"]["original_vs_pluck_muted"] = pluck_comparison
        check_audible_difference(evidence, "pluck.mute_changes_audible_mix", pluck_comparison, -80.0)

        # A parameter/preset edit plus a real route change must survive JSON round-trip and be audible.
        edited = json.loads(json.dumps(muted))
        edited_pluck = next(track for track in edited["tracks"] if track["id"] == PLUCK_ID)
        edited_pluck["muted"] = False
        edited_pluck["output_id"] = "demo.master"
        pluck_device = next(device for device in edited["devices"] if device["id"] in edited_pluck["device_ids"])
        old_level = pluck_device["parameters"]["level"]
        pluck_device["parameters"]["level"] = max(1.25, old_level * 5.0)
        edited_path = project_dir / "pluck-edited-preset-route.json"
        edited_path.write_text(json.dumps(edited, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        runner.run("reopen_edited_preset_and_route", ["snapshot", "--project", edited_path],
                   stdout_path=project_dir / "pluck-edited-reopened.json", timeout=120)
        edited_reopened = json.loads((project_dir / "pluck-edited-reopened.json").read_text(encoding="utf-8"))
        reopened_track = next(track for track in edited_reopened["tracks"] if track["id"] == PLUCK_ID)
        reopened_device = next(device for device in edited_reopened["devices"] if device["id"] == pluck_device["id"])
        check_eq(evidence, "pluck.route_edit_persists", "demo.master", reopened_track["output_id"])
        check_eq(evidence, "pluck.preset_parameter_edit_persists", pluck_device["parameters"]["level"],
                 reopened_device["parameters"]["level"])
        check_true(evidence, "pluck.preset_parameter_changed", old_level != reopened_device["parameters"]["level"],
                   f"synth level changed from {old_level} to {reopened_device['parameters']['level']}")
        runner.run("render_edited_preset_and_route", ["render", "--project",
                   project_dir / "pluck-edited-reopened.json", "--start-frame", START_FRAME,
                   "--frames", FRAME_COUNT, "--out", project_dir / "pluck-edited.wav"], timeout=600)
        edited_render = project_dir / "pluck-edited.wav"
        edit_comparison = compare_wav(json_render, edited_render)
        evidence["audio_comparisons"]["original_vs_edited_preset_route"] = edit_comparison
        check_audible_difference(evidence, "pluck.edited_preset_and_route_audible", edit_comparison, -50.0)

        # Local pre-roll against a from-zero render cropped by an independent WAV reader.
        runner.run("render_full_from_zero", ["render", "--project", source, "--start-frame", 0,
                   "--frames", END_FRAME, "--out", project_dir / "full-from-zero.wav"], timeout=900)
        full_render = project_dir / "full-from-zero.wav"
        full_local = compare_wav(full_render, repo_render, left_start_frame=START_FRAME)
        evidence["audio_comparisons"]["full_render_crop_vs_local_preroll"] = full_local
        check_residual(evidence, "A11.full_vs_local_residual_at_most_minus90dBFS", full_local, -90.0)

        # A13: package only after committed export, then remove this run's source and cache before restore.
        pack_path = project_dir / "standard.divisipack"
        runner.run("pack_committed_project_with_history", ["pack", "--project", source, "--revision",
                   project["revision_id"], "--with-history", "--out", pack_path], timeout=300)
        pack_stdout = evidence["steps"][-1].get("stdout_excerpt", "")
        check_true(evidence, "pack.report_portable",
                   "; portable" in pack_stdout and "; not portable" not in pack_stdout,
                   "CLI pack reports a portable archive without unbundled assets")
        source_asset_count = len(project.get("assets", []))
        asset_hashes = {asset.get("content_hash", "").lower() for asset in project.get("assets", [])
                        if re.fullmatch(r"[0-9a-fA-F]{64}", asset.get("content_hash", ""))}
        match = re.search(r"\b(\d+) bundled assets?\b", pack_stdout)
        record_check(evidence, "pack.bundled_asset_count", len(asset_hashes),
                     int(match.group(1)) if match else None,
                     match is not None and int(match.group(1)) == len(asset_hashes),
                     "pack report's bundled assets are distinct managed SHA-256 objects")
        shutil.rmtree(source)
        check_true(evidence, "pack.source_removed_before_restore", not source.exists(), str(source))
        cache_state = clear_private_cache(dirs)
        check_true(evidence, "pack.private_cache_cleared", all(not entry["remaining_entries"] for entry in cache_state),
                   "private XDG cache and HOME/.cache are empty after original project removal")
        evidence["cache_clear"] = cache_state
        restored = project_dir / "restored.divisi"
        runner.run("unpack_without_source_or_cache", ["unpack", "--pack", pack_path, "--out", restored], timeout=300)
        restored_snapshot = project_dir / "snapshot-restored.json"
        runner.run("snapshot_restored_package", ["snapshot", "--project", restored],
                   stdout_path=restored_snapshot, timeout=120)
        restored_project = json.loads(restored_snapshot.read_text(encoding="utf-8"))
        record_check(evidence, "pack.snapshot_reopens_identically",
                     content_summary(project), content_summary(restored_project),
                     project == restored_project)
        check_eq(evidence, "pack.restored_assets", source_asset_count, len(restored_project.get("assets", [])))
        runner.run("render_restored_package", ["render", "--project", restored, "--start-frame", START_FRAME,
                   "--frames", FRAME_COUNT, "--out", project_dir / "restored.wav"], timeout=600)
        restored_wav = project_dir / "restored.wav"
        restored_comparison = compare_wav(json_render, restored_wav)
        evidence["audio_comparisons"]["original_vs_unpacked_render"] = restored_comparison
        check_residual(evidence, "pack.unpacked_project_renders_after_cache_clear", restored_comparison, -90.0)
        evidence["paths"].update({"pack": str(pack_path), "restored_divisi": str(restored),
                                  "restored_snapshot": str(restored_snapshot), "restored_render": str(restored_wav)})
        evidence["status"] = "passed"
    except Exception as exc:
        evidence["status"] = "failed"
        evidence["failure"] = {"type": type(exc).__name__, "message": str(exc)}
    evidence["finished_utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    evidence["run_root"] = str(run_root)
    return evidence


def make_test_smf() -> bytes:
    def vlq(value: int) -> bytes:
        out = [value & 0x7F]
        value >>= 7
        while value:
            out.append((value & 0x7F) | 0x80)
            value >>= 7
        return bytes(reversed(out))
    conductor = b"\x00\xff\x51\x03\x07\xa1\x20" + b"\x00\xff\x2f\x00"
    name = b"Chord"
    notes = b"\x00\xff\x03" + vlq(len(name)) + name
    notes += b"\x00\x92\x3c\x64" + vlq(96) + b"\x82\x3c\x00"
    notes += vlq(144) + b"\xff\x2f\x00"
    chunks = [conductor, notes]
    return b"MThd" + struct.pack(">IHHH", 6, 1, len(chunks), 960) + b"".join(
        b"MTrk" + struct.pack(">I", len(chunk)) + chunk for chunk in chunks)


def self_test() -> None:
    import tempfile
    with tempfile.TemporaryDirectory(prefix="divisi-offline-selftest-") as tmp:
        root = Path(tmp)
        samples = struct.pack("<ff", 0.25, -0.25)
        fmt = struct.pack("<HHIIHH", 3, 2, SAMPLE_RATE, SAMPLE_RATE * 8, 8, 32)
        wav_body = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(samples)) + samples
        wav_data = b"RIFF" + struct.pack("<I", len(wav_body)) + wav_body
        wav_path = root / "float.wav"
        wav_path.write_bytes(wav_data)
        info = wav_metrics(wav_path)
        need(info["frames"] == 1 and abs(info["rms"] - 0.25) < 1e-9,
             "independent IEEE-float WAV parser self-test failed")
        midi_path = root / "fixture.mid"
        midi_path.write_bytes(make_test_smf())
        midi = parse_smf(midi_path)
        need(midi["format"] == 1 and midi["division"] == 960 and midi["track_count"] == 2,
             "independent SMF header parser self-test failed")
        note_track = midi["tracks"][1]
        need(note_track["name"] == "Chord" and note_track["note_ons"] == [
            {"tick": 0, "channel": 2, "pitch": 60, "velocity": 100}],
             "independent SMF note-on parser self-test failed")
        need(note_track["note_offs"] == [{"tick": 96, "channel": 2, "pitch": 60, "velocity": 0}]
             and note_track["end_tick"] == 240, "independent SMF note-off/rest parser self-test failed")
        rational = lambda numerator, denominator=1: {"numerator": numerator, "denominator": denominator}
        mini_project = {
            "sample_rate": SAMPLE_RATE,
            "tempo_map": [{"at": rational(0), "bpm": 120.0}],
            "tracks": [{"id": "test.track", "kind": "instrument"}],
            "patterns": [{"id": "test.pattern", "loop_duration": rational(4), "notes": [
                {"id": "a", "start": rational(0), "length": rational(1), "pitch": 60,
                 "velocity": 0.5, "channel": 3},
                {"id": "b", "start": rational(3, 2), "length": rational(1), "pitch": 62,
                 "velocity": 0.25},
            ]}],
            "clips": [{"id": "test.clip", "track_id": "test.track", "pattern_id": "test.pattern",
                       "start": rational(0), "length": rational(4), "source_offset": rational(0),
                       "loop": False, "transpose": 0, "gain": 1.0}],
        }
        expected = {"test.track": [(0, 1, 3, 60, 64), (960, 0, 3, 60, 0),
                                   (1440, 1, 0, 62, 32), (1920, 0, 0, 62, 0)]}
        need(expected_midi(mini_project, 0, 48_000) == expected,
             "independent Pattern/Clip expansion, frame clipping, or MIDI rounding self-test failed")
    print("offline.py parser self-tests passed (WAV IEEE-float32, SMF format-1/PPQN/channel/ticks/rest).")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", nargs="?", default=str(DEFAULT_CLI),
                        help="path to divisi-cli (default: sibling of the configured desktop binary)")
    parser.add_argument("--artifacts-dir", type=Path, default=None,
                        help="evidence/artifact root (default: the configured test output directory)")
    parser.add_argument("--self-test", action="store_true", help="run only parser self-tests; do not launch divisi-cli")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    try:
        cli = Path(args.cli).expanduser().resolve(strict=True)
    except OSError as error:
        parser.error(f"divisi-cli is unavailable: {args.cli}: {error}")
    need(cli.is_file() and os.access(cli, os.X_OK), f"CLI is not an executable file: {cli}")
    artifacts_root = args.artifacts_dir.expanduser() if args.artifacts_dir else OUTPUT_DIR / "OfflineProof"
    if not artifacts_root.is_absolute():
        artifacts_root = Path.cwd() / artifacts_root
    artifacts_root = Path(os.path.abspath(artifacts_root))
    need(artifacts_root.resolve() == artifacts_root,
         f"refusing redirected offline artifacts path: {artifacts_root}")
    artifacts_root.mkdir(mode=0o700, parents=True, exist_ok=True)
    root_info = artifacts_root.lstat()
    need(stat.S_ISDIR(root_info.st_mode) and root_info.st_uid == os.getuid(),
         f"offline artifacts directory must be an owned real directory: {artifacts_root}")
    runs_root = artifacts_root / "runs"
    need(not runs_root.is_symlink(), f"refusing symlink in offline run path: {runs_root}")
    if not runs_root.exists():
        runs_root.mkdir(mode=0o700)
    else:
        need(runs_root.is_dir() and runs_root.lstat().st_uid == os.getuid(),
             f"offline run directory must be an owned real directory: {runs_root}")
    evidence_path = artifacts_root / "offline-evidence.json"
    if evidence_path.exists() or evidence_path.is_symlink():
        info = evidence_path.lstat()
        need(not stat.S_ISLNK(info.st_mode) and stat.S_ISREG(info.st_mode)
             and info.st_uid == os.getuid(),
             f"refusing unsafe existing offline evidence file: {evidence_path}")
    evidence = run_suite(cli, artifacts_root)
    evidence_path.write_text(json.dumps(jsonable(evidence), ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"status": evidence["status"], "evidence": str(evidence_path),
                      "run_root": evidence.get("run_root"),
                      "failure": evidence.get("failure")}, ensure_ascii=False, indent=2))
    return 0 if evidence["status"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
