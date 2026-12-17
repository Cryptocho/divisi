#!/usr/bin/env python3
"""P4 Studio workflow on the existing private real-UI Xvfb/PipeWire harness.

Every project write in this workflow comes from an actual DebugBridge QtTest
mouse/key action. The Python client is restricted to branch/revision-scoped
inspect and offline listen readback. ``--self-test`` is pure Python and never
starts a desktop.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import random
import re
import stat
import struct
import sys
import time
import traceback
from pathlib import Path
from typing import Any, Iterable

# Do not pass repository credentials to the isolated Studio or its child tools.
os.environ.pop("GIT_PAT", None)

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = Path(__file__).resolve().parent
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(WORKFLOW) not in sys.path:
    sys.path.insert(0, str(WORKFLOW))

from acceptance import Harness, clean, require  # noqa: E402
from divisi.sdk import DivisiClient, read_grant_file  # noqa: E402

QHD = "2560x1440x24"
SAMPLE_RATE = 48_000
REFERENCE_FRAMES = SAMPLE_RATE * 3 // 2
FAUST_FRAMES = 96_000
FAUST_SOURCE = (
    'gain = hslider("gain", 0.8, 0, 2, 0.01); '
    'crossfeed = hslider("crossfeed", 0.15, 0, 0.5, 0.01); '
    'process = _ * gain + _ * crossfeed, _ * crossfeed + _ * gain;'
)
SLICES = ("all", "modular", "mastering", "reference", "faust")
MAX_SCREENSHOTS = 6


def _digest(value: Any) -> str:
    payload = json.dumps(clean(value), ensure_ascii=False, sort_keys=True,
                         separators=(",", ":"), allow_nan=False).encode("utf-8")
    return hashlib.sha256(payload).hexdigest()


def _content_digest(project: dict[str, Any]) -> str:
    """Hash project content while ignoring revision/project identity metadata."""
    value = clean(project)
    for key in ("id", "revision_id", "parent_revision_id", "schema_version"):
        value.pop(key, None)
    return _digest(value)


def _qn(value: Any) -> float:
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return float(value)
    if isinstance(value, dict):
        try:
            denominator = float(value.get("denominator", 1))
            return float(value.get("numerator", 0)) / denominator if denominator else 0.0
        except (TypeError, ValueError):
            return 0.0
    return 0.0


def _one_pole(values: list[float], cutoff_hz: float, sample_rate: int) -> list[float]:
    coefficient = 1.0 - math.exp(-2.0 * math.pi * cutoff_hz / sample_rate)
    previous = 0.0
    output: list[float] = []
    for sample in values:
        previous += coefficient * (sample - previous)
        output.append(previous)
    return output


def _synthetic_wav(frames: int, *, sample_rate: int, seed: int,
                   profile: str) -> bytes:
    """Create deterministic, stereo-compatible broadband one-shot PCM16 input."""
    if frames <= 0 or frames > SAMPLE_RATE * 2 or sample_rate != SAMPLE_RATE:
        raise ValueError("synthetic audio bounds/rate are invalid")
    random_source = random.Random(seed)
    noise = [random_source.uniform(-1.0, 1.0) for _ in range(frames)]
    low = _one_pole(noise, 180.0, sample_rate)
    mid_low = _one_pole(noise, 2_800.0, sample_rate)
    if profile == "reference":
        gains = (0.78, 0.52, 0.34)
    elif profile == "candidate":
        gains = (0.38, 0.82, 0.11)
    elif profile == "faust":
        gains = (0.58, 0.68, 0.28)
    else:
        raise ValueError(f"unknown synthetic profile: {profile}")

    shaped: list[float] = []
    peak = 0.0
    for index, sample in enumerate(noise):
        t = index / sample_rate
        # One asymmetric, non-repeating envelope preserves a unique alignment.
        envelope = min(1.0, t / 0.012) * math.exp(-0.82 * t) * (0.82 + 0.18 * math.exp(-7.0 * t))
        band_low = low[index]
        band_mid = mid_low[index] - band_low
        band_high = sample - mid_low[index]
        value = envelope * (gains[0] * band_low + gains[1] * band_mid + gains[2] * band_high)
        shaped.append(value)
        peak = max(peak, abs(value))
    scale = 0.72 / peak if peak > 0.0 else 1.0

    pcm = bytearray(frames * 4)
    for index, sample in enumerate(shaped):
        quantized = max(-32767, min(32767, round(sample * scale * 32767.0)))
        struct.pack_into("<hh", pcm, index * 4, quantized, quantized)
    fmt = struct.pack("<HHIIHH", 1, 2, sample_rate, sample_rate * 4, 4, 16)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + \
        b"data" + struct.pack("<I", len(pcm)) + bytes(pcm)
    return b"RIFF" + struct.pack("<I", len(body)) + body


def _decode_wav(data: bytes) -> tuple[dict[str, int], list[tuple[float, float]]]:
    """Decode bounded PCM/float stereo WAV bytes for local render comparison."""
    require(len(data) >= 44 and data[:4] == b"RIFF" and data[8:12] == b"WAVE",
            "media is not a RIFF/WAVE artifact")
    fmt: tuple[int, int, int, int, int, int] | None = None
    pcm: memoryview | None = None
    offset = 12
    while offset + 8 <= len(data):
        chunk = data[offset:offset + 4]
        size = struct.unpack_from("<I", data, offset + 4)[0]
        start, end = offset + 8, offset + 8 + size
        require(end <= len(data), f"WAV chunk {chunk!r} exceeds file bounds")
        if chunk == b"fmt ":
            require(size >= 16, "WAV fmt chunk is truncated")
            fmt = struct.unpack_from("<HHIIHH", data, start)
        elif chunk == b"data":
            pcm = memoryview(data)[start:end]
        offset = end + (size & 1)
    require(fmt is not None and pcm is not None, "WAV is missing fmt/data")
    encoding, channels, rate, _byte_rate, block_align, bits = fmt
    require(channels == 2 and rate > 0 and bits in (16, 24, 32),
            f"unsupported WAV format: {fmt!r}")
    bytes_per_sample = bits // 8
    require(block_align == channels * bytes_per_sample and len(pcm) % block_align == 0,
            f"invalid WAV block alignment: {fmt!r}")
    require(encoding == 1 or (encoding == 3 and bits == 32),
            f"unsupported WAV encoding: {fmt!r}")
    frames = len(pcm) // block_align
    samples: list[tuple[float, float]] = []
    peak = 0.0
    power = 0.0
    for frame in range(frames):
        values: list[float] = []
        for channel in range(2):
            position = frame * block_align + channel * bytes_per_sample
            if encoding == 3:
                value = float(struct.unpack_from("<f", pcm, position)[0])
            elif bits == 16:
                value = struct.unpack_from("<h", pcm, position)[0] / 32768.0
            elif bits == 24:
                integer = int.from_bytes(pcm[position:position + 3], "little", signed=False)
                if integer & 0x800000:
                    integer -= 1 << 24
                value = integer / 8_388_608.0
            else:
                value = struct.unpack_from("<i", pcm, position)[0] / 2_147_483_648.0
            require(math.isfinite(value), "WAV contains a non-finite sample")
            values.append(value)
            peak = max(peak, abs(value))
            power += value * value
        samples.append((values[0], values[1]))
    require(frames > 0, "WAV contains no audio frames")
    return ({"sample_rate": rate, "channels": channels, "frames": frames,
             "bits_per_sample": bits, "peak": peak,
             "rms": math.sqrt(power / (frames * channels))}, samples)


def _difference_rms(left: list[tuple[float, float]],
                    right: list[tuple[float, float]]) -> float:
    require(len(left) == len(right) and bool(left), "render lengths do not match")
    total = 0.0
    for a, b in zip(left, right):
        total += (a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2
    return math.sqrt(total / (2 * len(left)))

def _tree_path_visible(node: Any, name: str,
                       path: list[dict[str, Any]] | None = None) -> list[dict[str, Any]] | None:
    """Resolve the first visible duplicate objectName, not a hidden sibling delegate."""
    if not isinstance(node, dict):
        return None
    current = [*(path or []), node]
    if node.get("objectName") == name and node.get("visible") is True:
        return current
    children = node.get("children", [])
    if isinstance(children, list):
        for child in children:
            found = _tree_path_visible(child, name, current)
            if found is not None:
                return found
    return None


def _pure_self_test() -> None:
    a = {"right": [3, 4], "left": {"x": 1}}
    b = {"left": {"x": 1}, "right": [3, 4]}
    require(_digest(a) == _digest(b), "canonical JSON digest is not stable")

    duplicate_tree = {"children": [
        {"objectName": "modular.value", "visible": False, "bounds": {"y": 99}},
        {"objectName": "modular.value", "visible": True, "bounds": {"y": 7}},
    ]}
    visible_path = _tree_path_visible(duplicate_tree, "modular.value")
    require(visible_path is not None and visible_path[-1]["bounds"]["y"] == 7,
            "visible duplicate QML objectName did not supersede its hidden delegate")
    reference = _synthetic_wav(12_000, sample_rate=SAMPLE_RATE, seed=17, profile="reference")
    target = _synthetic_wav(12_000, sample_rate=SAMPLE_RATE, seed=17, profile="candidate")
    short = _synthetic_wav(FAUST_FRAMES, sample_rate=SAMPLE_RATE, seed=23, profile="faust")
    ref_meta, ref_samples = _decode_wav(reference)
    target_meta, target_samples = _decode_wav(target)
    short_meta, short_samples = _decode_wav(short)
    require(ref_meta["frames"] == target_meta["frames"] == 12_000,
            "reference fixture frame count changed")
    require(ref_meta["sample_rate"] == target_meta["sample_rate"] == SAMPLE_RATE,
            "reference fixture rate changed")
    require(ref_meta["peak"] > 0 and target_meta["peak"] > 0,
            "reference fixture is silent")
    require(all(abs(l - r) < 1e-12 for l, r in ref_samples),
            "reference fixture is not mono-compatible stereo")
    require(_difference_rms(ref_samples, target_samples) > 1e-3,
            "reference and shaped target fixtures are not measurably different")
    require(short_meta["frames"] == FAUST_FRAMES and len(short_samples) == FAUST_FRAMES,
            f"Faust input fixture must contain exactly {FAUST_FRAMES} frames")
    require(short_meta["sample_rate"] == SAMPLE_RATE and short_meta["peak"] > 0,
            "Faust fixture must be non-silent project-rate audio")


def _walk(node: Any) -> Iterable[dict[str, Any]]:
    if not isinstance(node, dict):
        return
    yield node
    children = node.get("children", [])
    if isinstance(children, list):
        for child in children:
            yield from _walk(child)


def _tree_path(node: Any, name: str, path: list[dict[str, Any]] | None = None) -> list[dict[str, Any]] | None:
    if not isinstance(node, dict):
        return None
    current = [*(path or []), node]
    if node.get("objectName") == name:
        return current
    children = node.get("children", [])
    if isinstance(children, list):
        for child in children:
            found = _tree_path(child, name, current)
            if found is not None:
                return found
    return None


def _project_device(project: dict[str, Any], device_id: str) -> dict[str, Any] | None:
    return next((item for item in project.get("devices", [])
                 if isinstance(item, dict) and item.get("id") == device_id), None)


def _modular_patch(device: dict[str, Any]) -> dict[str, Any]:
    patch = device.get("modular_patch")
    if not isinstance(patch, dict):
        extensions = device.get("extensions", {})
        raw = extensions.get("modular_patch") if isinstance(extensions, dict) else None
        if isinstance(raw, str):
            patch = json.loads(raw)
        else:
            patch = raw
    require(isinstance(patch, dict) and isinstance(patch.get("nodes"), list) and
            isinstance(patch.get("connections"), list),
            f"SDK project omitted structured modular_patch: {device!r}")
    return patch


def _connections(patch: dict[str, Any]) -> set[tuple[int, int, int, int]]:
    return {
        (int(item.get("source", 0)), int(item.get("source_port", 0)),
         int(item.get("destination", 0)), int(item.get("destination_port", 0)))
        for item in patch.get("connections", []) if isinstance(item, dict)
    }


def _owner_track(project: dict[str, Any], device_id: str) -> dict[str, Any] | None:
    return next((track for track in project.get("tracks", [])
                 if isinstance(track, dict) and device_id in track.get("device_ids", [])), None)

def _devices_on_track(project: dict[str, Any], track_id: str, kind: str) -> list[dict[str, Any]]:
    track = next((item for item in project.get("tracks", [])
                  if isinstance(item, dict) and item.get("id") == track_id), None)
    if not track:
        return []
    chain_ids = {str(item) for item in track.get("device_ids", [])}
    return [item for item in project.get("devices", [])
            if isinstance(item, dict) and item.get("kind") == kind and str(item.get("id", "")) in chain_ids]




def _number(value: Any) -> float:
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return float(value)
    text = str(value).replace(",", "")
    match = re.search(r"[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?", text)
    require(match is not None, f"no numeric value in {value!r}")
    return float(match.group(0))


class P4StudioHarness(Harness):
    """P4 end-to-end wrapper around the existing private Studio driver."""

    def __init__(self, slice_name: str) -> None:
        super().__init__()
        self.out.chmod(0o700)
        self.log_path.chmod(0o600)
        self.evidence["harness"] = "tests/workflow/p4_studio.py"
        self.evidence["suite"] = "P4 trial-only modular/mastering/reference/Faust Studio UI"
        self.evidence["requested_slice"] = slice_name
        self.evidence["evidence_policy"] = {
            "screenshots_max": MAX_SCREENSHOTS,
            "project_snapshots": "read-only in-memory summaries only; no duplicate evidence dumps",
            "audio": "short private listen artifacts inspected in place; no copies",
        }
        self.xvfb_screen = os.environ.get("DIVISI_WORKFLOW_XVFB_SCREEN", QHD)
        self.trial_branch = "p4-trial-" + str(os.getpid()) + "-" + self.run_id[-6:]
        self.main_before: dict[str, Any] = {}
        self.main_digest = ""
        self.main_content_digest = ""
        self.original_project_id = ""
        self.snapshot_path: Path | None = None
        self.fixtures: dict[str, dict[str, Any]] = {}
        self.modular_device_id = ""
        self.modular_track_id = ""
        self.modular_clip_id = ""
        self.mastering_device_id = ""
        self.mastering_track_id = "demo.chord_bus"
        self.reference_clip: dict[str, Any] = {}
        self.candidate_clip: dict[str, Any] = {}
        self.faust_clip: dict[str, Any] = {}
        self.faust_run_count = 0
        self.faust_gain_value: float | None = None
        self.faust_crossfeed_value: float | None = None
        self.faust_input_render_meta: dict[str, Any] = {}
        self.faust_print_render_meta: dict[str, Any] = {}
        self.faust_input_to_print_delta_rms: float | None = None
        self.capture_names: list[str] = []
        self._grant_path: Path | None = None

    def flush(self) -> None:
        super().flush()
        if self.evidence_path.exists():
            self.evidence_path.chmod(0o600)

    def close(self) -> None:
        grant_path = self._grant_path
        super().close()
        self._grant_path = None
        if grant_path is None:
            return
        try:
            info = grant_path.lstat()
        except FileNotFoundError:
            return
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid():
            self.evidence.setdefault("cleanup_errors", []).append(
                "refused to remove unexpected private trial-readback grant path")
            self.evidence["status"] = "failed_cleanup"
        else:
            try:
                grant_path.unlink()
            except OSError:
                self.evidence.setdefault("cleanup_errors", []).append(
                    "could not remove private trial-readback grant")
                self.evidence["status"] = "failed_cleanup"
        self.flush()


    def capture(self, name: str) -> dict[str, Any]:
        require(len(self.capture_names) < MAX_SCREENSHOTS,
                f"refusing excess screenshot evidence: {name}")
        result = super().capture(name)
        Path(result["file"]).chmod(0o600)
        self.capture_names.append(name)
        return result

    def start_desktop(self) -> None:
        require(self.xvfb_screen == QHD,
                f"P4 Studio defaults to QHD 2560x1440x24; got {self.xvfb_screen!r}")
        super().start_desktop()

    def _read(self, name: str, *properties: str) -> dict[str, Any]:
        return self.dbg("read", objectName=name, properties=list(properties)).get("values", {})

    def _bounds(self, name: str) -> dict[str, Any]:
        return self.dbg("bounds", objectName=name)

    def _safe_bounds(self, name: str) -> dict[str, Any] | None:
        try:
            return self._bounds(name)
        except RuntimeError:
            return None

    def _click(self, name: str, *, timeout: float = 15.0,
               local: dict[str, float] | None = None) -> dict[str, Any]:
        def visible_target() -> dict[str, Any] | None:
            direct = self._safe_bounds(name)
            if direct is not None and direct.get("visible") is True and direct.get("enabled") is True:
                return {"mode": "objectName", "bounds": direct}
            path = _tree_path_visible(self._tree(), name)
            if path is None:
                return None
            item = path[-1]
            if item.get("enabled") is not True:
                return None
            return {"mode": "scene", "bounds": item.get("bounds", {})}

        try:
            target = self.wait_for(f"visible/enabled QML control {name}", visible_target, timeout=timeout)
        except TimeoutError:
            diagnostic: dict[str, Any] = {"direct_bounds": self._safe_bounds(name)}
            try:
                path = _tree_path_visible(self._tree(), name)
                if path:
                    node = path[-1]
                    diagnostic["visible_tree_target"] = {
                        key: node.get(key) for key in
                        ("objectName", "type", "visible", "enabled", "opacity", "bounds")
                    }
            except Exception as error:
                diagnostic["tree_error"] = type(error).__name__
            try:
                safe_name = re.sub(r"[^A-Za-z0-9._-]+", "-", name).strip("-")[:48]
                image = self.capture("p4-click-timeout-" + (safe_name or "target"))
                diagnostic["screenshot"] = {
                    "file": image.get("file"), "bytes": image.get("bytes"),
                    "width": image.get("width"), "height": image.get("height"),
                }
            except Exception as error:
                diagnostic["screenshot_error"] = type(error).__name__
            self.record("visible_click_timeout:" + name, diagnostic)
            raise
        if target["mode"] == "objectName":
            return self.dbg("click", objectName=name, **(local or {}))
        bounds = target["bounds"]
        x = float(bounds.get("x", 0)) + float((local or {}).get("x", bounds.get("width", 0) / 2))
        y = float(bounds.get("y", 0)) + float((local or {}).get("y", bounds.get("height", 0) / 2))
        result = self.dbg("click", windowX=x, windowY=y)
        self.record("visible_scene_click:" + name, {
            "windowX": x, "windowY": y, "bounds": bounds, "click": result,
        })
        return result

    def _replace_text(self, name: str, text: str, *, commit: bool = True) -> None:
        if name == "source.path":
            bounds = self._bounds(name)
            require(bounds.get("visible") is True and bounds.get("enabled") is True,
                    "SourceActions path field is not visible/enabled")
            self._ensure_visible(name)
            self.dbg("key", objectName=name, key="A", modifiers=["ctrl"])
            self.dbg("key", objectName=name, text=text)
            if commit:
                self.dbg("key", objectName=name, key="Enter")
            return

        input_name = name + ".input"
        child = self._safe_bounds(input_name)
        if child is not None and child.get("visible") is True and child.get("enabled") is True:
            self._ensure_visible(input_name)
            try:
                single_click = self._read(name, "singleClick").get("singleClick")
            except Exception:
                single_click = None
            if single_click is False:
                self.dbg("key", objectName=name, key="Enter")
            else:
                self._click(name)
        else:
            input_name = name
            self._ensure_visible(name)
            self._click(name)
        self.dbg("key", objectName=input_name, key="A", modifiers=["ctrl"])
        self.dbg("key", objectName=input_name, text=text)
        if commit:
            self.dbg("key", objectName=input_name, key="Enter")

    def _state(self, name: str, property_name: str = "stateCode") -> Any:
        return self._read(name, property_name).get(property_name)

    def _tree(self) -> dict[str, Any]:
        response = self.dbg("tree", maxDepth=28)
        tree = response.get("tree", {})
        require(isinstance(tree, dict), "DebugBridge tree returned no QML tree")
        return tree

    def _ensure_visible(self, name: str, *, attempts: int = 12) -> None:
        """Reveal clipped controls through a measured vertical ScrollBar or real UI drag."""
        attempt_log: list[dict[str, Any]] = []
        track_samples: list[tuple[float, float]] = []

        def vertical_bars(node: dict[str, Any]) -> list[dict[str, Any]]:
            return [
                child for child in _walk(node)
                if "scrollbar" in str(child.get("type", "")).lower()
                and child.get("visible") is True
                and child.get("enabled") is True
                and float(child.get("bounds", {}).get("height", 0)) >
                    float(child.get("bounds", {}).get("width", 0))
            ]

        def target_item() -> dict[str, Any]:
            current_path = _tree_path_visible(self._tree(), name)
            return current_path[-1] if current_path else {}

        for _ in range(attempts):
            tree = self._tree()
            path = _tree_path_visible(tree, name)
            if path is None:
                if _tree_path(tree, name) is not None:
                    # Hidden controls can be intentionally staged until a later state transition.
                    return
                self.wait_for(f"visible QML item {name} created",
                              lambda: _tree_path_visible(self._tree(), name), timeout=5)
                continue
            item = path[-1]
            rect = item.get("bounds", {})
            flickables = [
                node for node in reversed(path[:-1])
                if "flickable" in str(node.get("type", "")).lower()
            ]
            if not flickables:
                return
            flickable = None
            bars: list[dict[str, Any]] = []
            for candidate in flickables:
                candidate_bars = vertical_bars(candidate)
                if candidate_bars:
                    flickable, bars = candidate, candidate_bars
                    break
            if flickable is None:
                raise AssertionError(f"{name} is clipped but has no visible, enabled vertical ScrollBar ancestor")
            viewport = flickable.get("bounds", {})
            top = float(viewport.get("y", 0))
            bottom = top + float(viewport.get("height", 0))
            item_top = float(rect.get("y", 0))
            item_bottom = item_top + float(rect.get("height", 0))
            if item_top >= top - 1 and item_bottom <= bottom + 1:
                return

            scrollbar = bars[0]
            bar = scrollbar.get("bounds", {})
            x = float(bar.get("x", 0)) + float(bar.get("width", 0)) / 2
            height = max(1.0, bottom - top)
            item_height = item_bottom - item_top
            desired_item_top = top + max(8.0, (height - item_height) / 2.0)
            default_fraction = 0.05 if item_top < top + 1 else 0.95
            track_fraction = default_fraction
            if len(track_samples) >= 2:
                (previous_fraction, previous_y), (last_fraction, last_y) = track_samples[-2:]
                fraction_delta = last_fraction - previous_fraction
                y_delta = last_y - previous_y
                if abs(fraction_delta) > 1e-6 and abs(y_delta) > 1.0:
                    slope = y_delta / fraction_delta
                    track_fraction = last_fraction + (desired_item_top - last_y) / slope
                elif abs(fraction_delta) > 1e-6:
                    track_fraction = (previous_fraction + last_fraction) / 2.0
                else:
                    track_fraction = 0.5
            elif not track_samples:
                # The clipped item is at one edge of the current scroll range.
                track_samples.append((0.95 if item_top < top + 1 else 0.05, item_top))
            track_fraction = min(0.95, max(0.05, track_fraction))
            y = float(bar.get("y", 0)) + float(bar.get("height", 0)) * track_fraction
            before = (item_top, item_bottom)

            def item_moved() -> bool:
                current = target_item().get("bounds", {})
                now = (float(current.get("y", 0)),
                       float(current.get("y", 0)) + float(current.get("height", 0)))
                return now != before

            click = self.dbg("click", windowX=x, windowY=y)
            click_moved = False
            try:
                self.wait_for(f"scroll {name} into view by measured track click", item_moved, timeout=1)
                click_moved = True
            except TimeoutError:
                pass

            after_click = target_item().get("bounds", {})
            after_click_top = float(after_click.get("y", 0))
            after_click_bottom = after_click_top + float(after_click.get("height", 0))
            track_samples.append((track_fraction, after_click_top))
            if len(track_samples) > 8:
                del track_samples[:-8]
            needs_drag = after_click_top < top - 1 or after_click_bottom > bottom + 1
            drag = None
            drag_start_y = None
            drag_end_y = None
            drag_moved = False
            after_drag = after_click
            if needs_drag:
                # A page click can move the row to the opposite clipped edge; drag from that new position.
                current_top, current_bottom = after_click_top, after_click_bottom
                direction = 1.0 if current_top < top + 1 else -1.0
                needed = (top + 1 - current_top if direction > 0
                          else current_bottom - (bottom - 1))
                distance = min(height * 0.35, max(22.0, needed + 8.0))
                drag_x = float(viewport.get("x", 0)) + min(8.0, float(viewport.get("width", 0)) / 4)
                drag_start_y = top + height * 0.75
                drag_end_y = max(top + 8.0, min(
                    bottom - 8.0, drag_start_y + direction * distance))
                if abs(drag_end_y - drag_start_y) < 4.0:
                    drag_start_y = top + height * 0.5
                    drag_end_y = max(top + 8.0, min(
                        bottom - 8.0, drag_start_y + direction * distance))
                drag_before = (after_click_top, after_click_bottom)

                def moved_after_click() -> bool:
                    current = target_item().get("bounds", {})
                    now = (float(current.get("y", 0)),
                           float(current.get("y", 0)) + float(current.get("height", 0)))
                    return now != drag_before

                drag = self.dbg("drag", **{
                    "from": {"windowX": drag_x, "windowY": drag_start_y},
                    "to": {"windowX": drag_x, "windowY": drag_end_y},
                    "steps": 8,
                })
                try:
                    self.wait_for(f"scroll {name} into view by real Flickable drag",
                                  moved_after_click, timeout=3)
                    drag_moved = True
                except TimeoutError:
                    pass
                after_drag = target_item().get("bounds", {})
                if drag_moved and len(track_samples) >= 2:
                    (fraction0, y0), (fraction1, y1) = track_samples[-2:]
                    if abs(y1 - y0) > 1.0 and abs(fraction1 - fraction0) > 1e-6:
                        estimated_fraction = fraction1 + (
                            float(after_drag.get("y", 0)) - y1
                        ) * (fraction1 - fraction0) / (y1 - y0)
                        track_samples.append((min(0.95, max(0.05, estimated_fraction)),
                                              float(after_drag.get("y", 0))))
                        if len(track_samples) > 8:
                            del track_samples[:-8]

            attempt_log.append({
                "before": list(before), "after_click": after_click, "after_drag": after_drag,
                "viewport": viewport, "scrollbar": bar, "track_click": click,
                "track_fraction": track_fraction, "track_click_y": y,
                "drag": drag, "drag_from_y": drag_start_y, "drag_to_y": drag_end_y,
                "moved_by_click": click_moved, "moved_by_drag": drag_moved,
            })
            final_top = float(after_drag.get("y", 0))
            final_bottom = final_top + float(after_drag.get("height", 0))
            if final_top >= top - 1 and final_bottom <= bottom + 1:
                return

        final_tree = self._tree()
        final_path = _tree_path_visible(final_tree, name) or _tree_path(final_tree, name) or []
        final_item = final_path[-1] if final_path else {}
        final_flickable = next((
            node for node in reversed(final_path[:-1])
            if "flickable" in str(node.get("type", "")).lower()
        ), {})
        final_diagnostics = {
            "target": {key: final_item.get(key) for key in
                       ("objectName", "type", "visible", "enabled", "opacity", "bounds")},
            "ancestors": [{
                key: node.get(key) for key in
                ("objectName", "type", "visible", "enabled", "opacity", "bounds")
            } for node in final_path[:-1]],
            "flickable": {key: final_flickable.get(key) for key in
                          ("objectName", "type", "visible", "enabled", "opacity", "bounds")},
            "vertical_scrollbars": [{
                key: node.get(key) for key in
                ("objectName", "type", "visible", "enabled", "opacity", "bounds")
            } for node in vertical_bars(final_flickable)] if final_flickable else [],
            "track_samples": [{"fraction": fraction, "item_y": item_y}
                              for fraction, item_y in track_samples],
            "attempts": attempt_log,
        }
        screenshot = None
        try:
            safe_name = re.sub(r"[^A-Za-z0-9._-]+", "-", name).strip("-")[:64]
            screenshot = self.capture("p4-scroll-failure-" + (safe_name or "target"))
        except Exception:
            pass
        if screenshot is not None:
            final_diagnostics["screenshot"] = {
                "file": screenshot.get("file"), "bytes": screenshot.get("bytes"),
                "width": screenshot.get("width"), "height": screenshot.get("height"),
            }
        self.record("scroll_helper_failure:" + name, final_diagnostics)
        raise TimeoutError(
            f"could not scroll QML item into the visible viewport: {name}; "
            f"target={final_diagnostics['target']!r}; flickable={final_diagnostics['flickable']!r}; "
            f"scrollbars={final_diagnostics['vertical_scrollbars']!r}"
        )

    def _project(self, branch: str | None = None) -> dict[str, Any]:
        require(self.client is not None, "private SDK client is not connected")
        return self.sdk_project(self.client, branch=branch or self.trial_branch)

    def _summary(self, branch: str | None = None) -> dict[str, Any]:
        require(self.client is not None, "private SDK client is not connected")
        return self.sdk_summary(self.client, branch=branch or self.trial_branch)

    def _revision(self, branch: str | None = None) -> str:
        value = self._summary(branch).get("revision", "")
        require(isinstance(value, str) and value, f"no branch revision for {branch or self.trial_branch}")
        return value

    def _current_branch(self) -> str:
        project = self.stats().get("project", {})
        return str(project.get("branchName", ""))

    def _wait_revision_change(self, branch: str, old_revision: str,
                              label: str, timeout: float = 30.0) -> str:
        result = ""
        def changed() -> bool:
            nonlocal result
            summary = self._summary(branch)
            result = str(summary.get("revision", ""))
            return bool(result and result != old_revision)
        self.wait_for(label, changed, timeout=timeout)
        return result

    def _main_unchanged(self, label: str) -> None:
        current = self._project("main")
        current_digest = _digest(current)
        require(current_digest == self.main_digest,
                f"source Main changed during trial workflow ({label}): "
                f"{self.main_digest} != {current_digest}")
        self.record("main_branch_unchanged:" + label, {
            "project_id": current.get("id"),
            "revision": self._summary("main").get("revision"),
            "sha256": current_digest,
        })

    def _set_display_profile(self) -> None:
        surface = self._read("surface", "textScale", "densityScale")
        if float(surface.get("textScale", 0)) != 1.25 or float(surface.get("densityScale", 0)) != 0.84:
            settings = self._read("display.settings", "checked").get("checked")
            if settings is not True:
                self._click("display.settings")
            self._replace_text("display.scale", "125", commit=True)
            self._click("display.compact")
        def ready() -> dict[str, float] | None:
            values = self._read("surface", "textScale", "densityScale")
            text_scale, density = float(values.get("textScale", 0)), float(values.get("densityScale", 0))
            if abs(text_scale - 1.25) < 1e-9 and abs(density - 0.84) < 1e-9:
                return {"textScale": text_scale, "densityScale": density}
            return None
        layout = self.wait_for("real QHD 125% compact Studio layout", ready)
        self.record("qhd_125_compact_layout", {"display": self.xvfb_screen, **layout})
        if self._read("display.settings", "checked").get("checked") is True:
            self._click("display.settings")

    def _scope_click(self, name: str) -> dict[str, Any]:
        self._ensure_visible(name)
        return self._click(name)

    def _open_access_scope_form(self) -> None:
        panel = self._safe_bounds("access.panel")
        if panel is None or panel.get("visible") is not True:
            workspace = self._safe_bounds("workspace.studio")
            require(workspace is not None and workspace.get("visible") is True,
                    "trusted Studio workspace control is unavailable")
            self._click("workspace.studio")
            self.wait_for("Studio access dock control", lambda: (
                item if (item := self._safe_bounds("dock.access")) and
                item.get("visible") is True and item.get("enabled") is True else None))
            self._click("dock.access")
        if self._read("access.help", "checked").get("checked") is True:
            self._click("access.help")
        scope_tab = self._safe_bounds("access.scopeTab")
        if scope_tab is not None and scope_tab.get("visible") is True and \
                self._read("access.scopeTab", "checked").get("checked") is not True:
            self._click("access.scopeTab")
        self.wait_for("trusted Access branch-scope form visible", lambda: (
            item if (item := self._safe_bounds("access.clear")) and
            item.get("visible") is True else None))

    def _grant_trial_readback(self, *, record_name: str = "trial_scoped_sdk_readback") -> None:
        """Grant the SDK client read/observe/audio scope via the real Access UI."""
        require(self.client is not None, "scoped SDK readback requires the initial client")
        self._open_access_scope_form()
        grant_directory = self.private / "grant-files"
        grant_directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        grant_directory.chmod(0o700)
        grant_path = grant_directory / "p4-trial-readback.grant"
        require(not grant_path.exists(), "private readback grant destination must be new")
        self._grant_path = grant_path

        self._scope_click("access.clear")
        identity = "workflow-p4-readback-" + self.run_id[-12:]
        self._replace_text("access.identity", identity)
        branches = ("main", self.trial_branch)
        for branch in branches:
            selector = "access.read:" + branch
            self.wait_for(f"Access read selector for {branch}", lambda name=selector: (
                item if (item := self._bounds(name)).get("visible") is True and
                item.get("enabled") is True else None))
            self._scope_click(selector)
            require(self._read(selector, "checked").get("checked") is True,
                    f"Access UI did not select the {branch} read scope")
        write_selector = "access.write:" + self.trial_branch
        self.wait_for("trial write selector", lambda: (
            item if (item := self._bounds(write_selector)).get("visible") is True else None))
        require(self._read(write_selector, "checked").get("checked") is False,
                "readback grant must not include trial-branch writes")

        self._scope_click("access.observe")
        self._scope_click("access.audio")
        self.wait_for("explicit local-reference audio delivery control", lambda: (
            item if (item := self._bounds("access.refs")).get("visible") is True and
            item.get("enabled") is True else None))
        self._scope_click("access.refs")
        for name in ("access.create", "access.rewind", "access.monitor",
                     "access.image", "access.inline"):
            require(self._read(name, "checked").get("checked") is False,
                    f"readback grant unexpectedly enables {name}")
        self._replace_text("access.file", str(grant_path))
        self._scope_click("access.review")
        self._scope_click("access.issue")
        self.wait_for("owner-only UI-issued scoped readback grant", lambda: (
            True if grant_path.is_file() else None), timeout=20)
        info = grant_path.lstat()
        require(stat.S_ISREG(info.st_mode) and info.st_uid == os.geteuid() and
                stat.S_IMODE(info.st_mode) == 0o600,
                "Access UI did not create an owner-only 0600 SDK grant")

        old_client = self.client
        old_client.close()
        client = DivisiClient(
            str(self.gateway_socket), client_identity=identity,
            grant=read_grant_file(grant_path),
            capabilities={"audio": True, "image": False, "structured_data": True,
                          "local_file_refs": True, "inline_media": False},
            timeout=90,
        )
        client.connect()
        self.client = client
        scope = client.scope
        readable = sorted(str(name) for name in scope.get("readable_branches", []))
        writable = scope.get("writable_branches", [])
        permissions = set(scope.get("permissions", []))
        capabilities = client.negotiated_capabilities
        require(set(branches).issubset(readable),
                "SDK readback grant is missing the source or trial branch")
        require(not writable and not permissions.intersection(
            {"createBranch", "writeBranch", "writeMain", "rewind", "execute"}),
            "SDK readback grant unexpectedly includes branch or script writes")
        require("observe" in permissions and capabilities.get("audio") is True and
                capabilities.get("structured_data") is True and
                capabilities.get("local_file_refs") is True and
                scope.get("audio_media_allowed") is True and
                scope.get("local_file_refs_allowed") is True,
                "SDK readback grant is missing explicit observe/audio delivery")
        grant_path.unlink()
        self._grant_path = None
        self.record(record_name, {
            "client_identity": identity,
            "readable_branches": readable,
            "writable_branch_count": len(writable),
            "write_permissions": False,
            "observe": True,
            "audio_and_local_reference_delivery": True,
            "authorization_path": "visible Access scope form and owner-only grant file",
            "grant_file_removed_after_handshake": True,
        })

    def _create_trial_branch(self) -> None:
        require(self.client is not None, "branch creation requires the scoped private SDK client")
        self.main_before = self._project("main")
        self.main_digest = _digest(self.main_before)
        self.main_content_digest = _content_digest(self.main_before)
        self.original_project_id = str(self.main_before.get("id", ""))
        require(self.original_project_id, "main project identity is empty")
        self._click("sidebar.collaboration")
        self._click("branch.create")
        self._replace_text("branch.name", self.trial_branch, commit=False)
        self._click("branch.create.confirm")
        switch_name = "branch.switch:" + self.trial_branch
        self.wait_for("UI-created trial branch is listed", lambda: (
            item if (item := self._bounds(switch_name)).get("visible") is True and
            item.get("enabled") is True else None), timeout=30)
        self._click(switch_name)
        self.wait_for("Studio switched into the explicit trial branch",
                      lambda: self._current_branch() == self.trial_branch, timeout=30)
        if self._read("sidebar.collaboration", "checked").get("checked") is True:
            self._click("sidebar.collaboration")
        self._grant_trial_readback()
        trial = self._project(self.trial_branch)
        require(_digest(trial) == self.main_digest,
                "UI-created trial branch does not start at the unchanged main snapshot")
        self.record("ui_created_private_trial_branch", {
            "project_id": trial.get("id"), "branch": self.trial_branch,
            "base_revision": self._summary("main").get("revision"),
            "main_sha256": self.main_digest,
            "trial_sha256": _digest(trial),
            "mutation_path": "branch.create and branch.switch through visible Collaboration UI",
        })

    def _open_trial_lab(self) -> None:
        self._click("dock.analysis")
        if self._read("trial.open", "checked").get("checked") is not True:
            self._click("trial.open")
        identity = self.wait_for("TrialLab shows the current non-main branch", lambda: (
            values if (values := self._read("trial.identity", "text")).get("text") and
            self.trial_branch in str(values["text"]) else None), timeout=20)
        del identity

    def _create_fixtures(self) -> None:
        documents = self.private / "home" / "Documents" / "p4-studio-inputs"
        documents.mkdir(mode=0o700, parents=True, exist_ok=False)
        documents.chmod(0o700)
        specifications = {
            "reference": (REFERENCE_FRAMES, 0x51A7, "reference", "reference-one-shot.wav"),
            "candidate": (REFERENCE_FRAMES, 0x51A7, "candidate", "candidate-eq-one-shot.wav"),
            "faust": (FAUST_FRAMES, 0xF415, "faust", "faust-96000-frame-two-second-one-shot.wav"),
        }
        for key, (frames, seed, profile, filename) in specifications.items():
            payload = _synthetic_wav(frames, sample_rate=SAMPLE_RATE, seed=seed, profile=profile)
            path = documents / filename
            path.write_bytes(payload)
            path.chmod(0o600)
            metadata, _samples = _decode_wav(payload)
            self.fixtures[key] = {
                "path": path, "sha256": hashlib.sha256(payload).hexdigest(),
                "frames": metadata["frames"], "sample_rate": metadata["sample_rate"],
                "bytes": len(payload),
            }
        self.record("bounded_synthetic_private_inputs", {
            key: {field: value for field, value in fixture.items() if field != "path"}
            for key, fixture in self.fixtures.items()
        })

    def _import_audio(self, selector: str, fixture_key: str,
                      expected_track_kind: str) -> dict[str, Any]:
        fixture = self.fixtures[fixture_key]
        before = self._project()
        before_track_ids = {str(item.get("id", "")) for item in before.get("tracks", [])}
        before_clip_ids = {str(item.get("id", "")) for item in before.get("clips", [])}
        before_revision = self._revision()
        position_before = self._read("transport.position", "value").get("value")
        def at_bar_one() -> Any:
            value = self._read("transport.position", "value").get("value")
            try:
                return value if abs(_number(value) - 1.0) < 1e-6 else None
            except Exception:
                return None
        self._ensure_visible("transport.stop")
        self._click("transport.stop")
        self.wait_for("transport stopped before synthetic import", lambda: (
            True if self._read("transport.play", "checked").get("checked") is False else None))
        position_after_stop = self._read("transport.position", "value").get("value")
        if at_bar_one() is None:
            self._replace_text("transport.position", "1")
        self.wait_for("transport playhead at bar one before synthetic import", at_bar_one, timeout=10)
        self.record("synthetic_import_timeline_position", {
            "fixture": fixture_key,
            "before_bar": position_before,
            "after_stop_bar": position_after_stop,
            "after_bar": self._read("transport.position", "value").get("value"),
        })
        self._ensure_visible(selector)
        self._click(selector)
        self.wait_for("Studio-owned audio import path field", lambda: (
            item if (item := self._bounds("source.path")).get("visible") is True and
            item.get("enabled") is True else None), timeout=15)
        self._replace_text("source.path", str(fixture["path"]), commit=False)
        self._click("source.submit")
        result: dict[str, Any] = {}
        def imported() -> bool:
            nonlocal result
            project = self._project()
            new_tracks = [item for item in project.get("tracks", [])
                          if str(item.get("id", "")) not in before_track_ids and
                          item.get("kind") == expected_track_kind]
            new_clips = [item for item in project.get("clips", [])
                         if str(item.get("id", "")) not in before_clip_ids]
            for track in new_tracks:
                clip = next((item for item in new_clips if item.get("track_id") == track.get("id")), None)
                if not clip:
                    continue
                asset = next((item for item in project.get("assets", [])
                              if item.get("id") == clip.get("asset_id")), None)
                if asset:
                    result = {"project": project, "track": track, "clip": clip, "asset": asset}
                    return True
            return False
        self.wait_for(f"managed {fixture_key} clip imported by Studio UI", imported, timeout=60)
        require(str(result["asset"].get("content_hash", "")).lower() == fixture["sha256"],
                f"Studio import hash differs from synthetic {fixture_key} source")
        require(int(result["asset"].get("frames", 0)) == fixture["frames"] and
                int(result["asset"].get("sample_rate", 0)) == SAMPLE_RATE,
                f"Studio import changed synthetic {fixture_key} frame/rate metadata")
        self.record("ui_imported_managed_" + fixture_key, {
            "track_id": result["track"].get("id"), "track_kind": result["track"].get("kind"),
            "clip_id": result["clip"].get("id"), "asset_id": result["asset"].get("id"),
            "content_hash": fixture["sha256"], "frames": fixture["frames"],
            "sample_rate": SAMPLE_RATE, "bytes": fixture["bytes"],
            "revision_before": before_revision, "revision_after": self._revision(),
        })
        return result

    def _listen(self, branch: str, revision: str, *, signal: str,
                object_id: str, label: str, duration_seconds: float = 0.75
                ) -> tuple[dict[str, Any], list[tuple[float, float]]]:
        require(self.client is not None, "offline listen needs the existing scoped SDK connection")
        require(0.0 < duration_seconds <= 20.0,
                f"{label} listen duration exceeds the bounded local workflow limit: {duration_seconds}")
        options: dict[str, Any] = {
            "branch": branch, "revision": revision, "signal": signal,
            "duration_seconds": float(duration_seconds), "start_seconds": 0.0,
            "sample_rate": SAMPLE_RATE, "format": "float32",
        }
        if signal == "bus":
            options["bus_id"] = object_id
        elif signal == "track":
            options["track_id"] = object_id
        else:
            raise AssertionError(f"unsupported scoped listen signal: {signal}")
        submission = self.client.listen(**options)
        result = self.observe_job(self.client, submission, label, branch, timeout=120)
        media = result.get("media", {})
        require(isinstance(media, dict), f"{label} returned no media metadata")
        media_path = str(media.get("path", ""))
        require(media_path, f"{label} did not return an authorized local media reference")
        path = Path(media_path)
        private_root = self.private.resolve()
        require(path.is_absolute() and path.resolve().is_relative_to(private_root),
                f"{label} audio path escaped the isolated private workflow root")
        require(path.is_file() and path.stat().st_size <= 2 * 1024 * 1024,
                f"{label} audio artifact is missing or unbounded")
        metrics, samples = _decode_wav(path.read_bytes())
        require(metrics["sample_rate"] == SAMPLE_RATE and metrics["channels"] == 2,
                f"{label} is not project-rate stereo audio: {metrics!r}")
        reported_size = media.get("bytes")
        if isinstance(reported_size, int):
            require(reported_size == path.stat().st_size, f"{label} media byte count disagrees")
        return metrics, samples

    def _screenshot(self, name: str) -> None:
        self.capture(name)

    def _modular_workflow(self) -> None:
        active_branch = self._current_branch()
        require(active_branch == self.trial_branch,
                f"modular UI workflow requires active trial branch, got {active_branch!r}")
        def edit_modular_entry(name: str, text: str) -> float:
            """Edit the uniquely named, visible modular Entry through its UI helper."""
            input_name = name + ".input"
            self._ensure_visible(name)
            settled = wait_for_stable_modular_controls([name, input_name])
            bounds = settled["bounds"][name]
            require(bounds.get("visible") is True and bounds.get("enabled") is True,
                    f"modular Entry is not visible/enabled before editing: {name} {bounds!r}")
            self._replace_text(name, text, commit=True)
            value = self._read(name, "value").get("value")
            require(abs(_number(value) - float(text)) < 1e-6,
                    f"visible modular Entry did not retain its edited value: {name} {value!r}")
            return _number(value)
        def wait_for_stable_modular_controls(names: list[str], *, samples: int = 4,
                                             timeout: float = 15.0,
                                             require_enabled: bool = True) -> dict[str, Any]:
            """Wait for the real ModularEditor Flickable to stop and targets to settle cross-frame."""
            previous: tuple[tuple[str, float, float, float, float], ...] | None = None
            stable_samples = 0

            def settled() -> dict[str, Any] | None:
                nonlocal previous, stable_samples
                viewport = self._read("modular.viewport", "moving", "flicking")
                if viewport.get("moving") is not False or viewport.get("flicking") is not False:
                    previous, stable_samples = None, 0
                    return None
                bounds = {name: self._bounds(name) for name in names}
                if any(item.get("visible") is not True or
                       (require_enabled and item.get("enabled") is not True)
                       for item in bounds.values()):
                    previous, stable_samples = None, 0
                    return None
                geometry = tuple(
                    (name,
                     round(float(item.get("bounds", {}).get("x", 0)), 3),
                     round(float(item.get("bounds", {}).get("y", 0)), 3),
                     round(float(item.get("bounds", {}).get("width", 0)), 3),
                     round(float(item.get("bounds", {}).get("height", 0)), 3))
                    for name, item in bounds.items()
                )
                stable_samples = stable_samples + 1 if geometry == previous else 1
                previous = geometry
                return {"bounds": bounds, "stable_samples": stable_samples} \
                    if stable_samples >= samples else None

            return self.wait_for(
                f"ModularEditor viewport stopped and target bounds stabilized: {names}",
                settled, timeout=timeout)
        def modular_viewport_for_port(item_bounds: dict[str, Any]) -> dict[str, Any] | None:
            rect = item_bounds.get("bounds", item_bounds)
            x, y = float(rect.get("x", 0)), float(rect.get("y", 0))
            width, height = float(rect.get("width", 0)), float(rect.get("height", 0))
            matches = []
            for viewport in _walk(self._tree()):
                if (viewport.get("objectName") != "modular.viewport" or
                        viewport.get("visible") is not True or
                        "flickable" not in str(viewport.get("type", "")).lower()):
                    continue
                view = viewport.get("bounds", {})
                vx, vy = float(view.get("x", 0)), float(view.get("y", 0))
                vw, vh = float(view.get("width", 0)), float(view.get("height", 0))
                if (width > 0 and height > 0 and x >= vx and y >= vy and
                        x + width <= vx + vw + 0.5 and
                        y + height <= vy + vh + 0.5):
                    matches.append(viewport)
            return matches[0] if len(matches) == 1 else None

        def modular_viewport_contains(item_bounds: dict[str, Any]) -> bool:
            return modular_viewport_for_port(item_bounds) is not None

        def wait_for_stable_modular_ports(names: list[str], *, samples: int = 4,
                                          timeout: float = 15.0) -> dict[str, dict[str, Any]]:
            """Measure each visible port under modular.viewport after scroll/flicking fully stops."""
            previous: tuple[tuple[str, float, float, float, float], ...] | None = None
            stable_samples = 0

            def settled() -> dict[str, dict[str, Any]] | None:
                nonlocal previous, stable_samples
                state = self._read("modular.viewport", "moving", "flicking")
                if state.get("moving") is not False or state.get("flicking") is not False:
                    previous, stable_samples = None, 0
                    return None
                nodes = list(_walk(self._tree()))
                viewports = [
                    node for node in nodes
                    if node.get("objectName") == "modular.viewport" and
                    node.get("visible") is True and
                    "flickable" in str(node.get("type", "")).lower()
                ]
                if not viewports:
                    previous, stable_samples = None, 0
                    return None
                targets: dict[str, dict[str, Any]] = {}
                for name in names:
                    candidates: list[dict[str, Any]] = []
                    for node in nodes:
                        if (node.get("objectName") != name or node.get("visible") is not True or
                                node.get("enabled") is not True):
                            continue
                        rect = node.get("bounds", {})
                        x, y = float(rect.get("x", 0)), float(rect.get("y", 0))
                        width, height = float(rect.get("width", 0)), float(rect.get("height", 0))
                        for viewport in viewports:
                            view = viewport.get("bounds", {})
                            vx, vy = float(view.get("x", 0)), float(view.get("y", 0))
                            vw, vh = float(view.get("width", 0)), float(view.get("height", 0))
                            if (width > 0 and height > 0 and x >= vx + 1 and y >= vy + 1 and
                                    x + width <= vx + vw - 1 and y + height <= vy + vh - 1):
                                candidates.append(node)
                                break
                    if len(candidates) != 1:
                        previous, stable_samples = None, 0
                        return None
                    targets[name] = candidates[0]
                geometry = tuple(
                    (name,
                     round(float(targets[name].get("bounds", {}).get("x", 0)), 3),
                     round(float(targets[name].get("bounds", {}).get("y", 0)), 3),
                     round(float(targets[name].get("bounds", {}).get("width", 0)), 3),
                     round(float(targets[name].get("bounds", {}).get("height", 0)), 3))
                    for name in names
                )
                stable_samples = stable_samples + 1 if geometry == previous else 1
                previous = geometry
                return targets if stable_samples >= samples else None

            return self.wait_for(
                f"modular.viewport stopped with stable visible ports {names}",
                settled, timeout=timeout)

        def settle_modular_ports(names: list[str]) -> dict[str, dict[str, Any]]:
            """Scroll the real inner Flickable thumb, then wait for stable visible port bounds."""
            last_sample: dict[str, Any] = {}

            def node_summary(node: dict[str, Any]) -> dict[str, Any]:
                return {key: node.get(key) for key in
                        ("objectName", "type", "visible", "enabled", "opacity", "bounds")}

            def wait_for_viewport_idle() -> dict[str, Any]:
                previous_y: float | None = None
                stable_samples = 0

                def idle() -> dict[str, Any] | None:
                    nonlocal previous_y, stable_samples
                    state = self._read("modular.viewport", "moving", "flicking", "contentY")
                    if state.get("moving") is not False or state.get("flicking") is not False:
                        previous_y, stable_samples = None, 0
                        return None
                    current_y = float(state.get("contentY", 0))
                    stable_samples = stable_samples + 1 if current_y == previous_y else 1
                    previous_y = current_y
                    return state if stable_samples >= 4 else None

                return self.wait_for("modular viewport idle after scrollbar drag", idle, timeout=12)

            try:
                for attempt in range(10):
                    state = self._read(
                        "modular.viewport", "moving", "flicking",
                        "contentY", "contentHeight", "height")
                    if state.get("moving") is not False or state.get("flicking") is not False:
                        wait_for_viewport_idle()
                        state = self._read(
                            "modular.viewport", "moving", "flicking",
                            "contentY", "contentHeight", "height")

                    nodes = list(_walk(self._tree()))
                    viewports = [
                        node for node in nodes
                        if node.get("objectName") == "modular.viewport" and
                        node.get("visible") is True and
                        "flickable" in str(node.get("type", "")).lower()
                    ]
                    matches: dict[str, list[tuple[dict[str, Any], dict[str, Any]]]] = {
                        name: [] for name in names
                    }
                    for viewport in viewports:
                        descendants = list(_walk(viewport))
                        for name in names:
                            targets = [
                                node for node in descendants
                                if node.get("objectName") == name and
                                node.get("visible") is True and node.get("enabled") is True
                            ]
                            matches[name].extend((viewport, target) for target in targets)
                    last_sample = {
                        "attempt": attempt + 1,
                        "viewport_state": state,
                        "viewports": [node_summary(node) for node in viewports],
                        "target_matches_under_viewport": {
                            name: [
                                {"viewport": node_summary(viewport), "target": node_summary(target)}
                                for viewport, target in matches[name]
                            ] for name in names
                        },
                    }
                    require(all(len(matches[name]) == 1 for name in names),
                            f"expected one visible match for each port in {names}, found "
                            f"{ {name: len(matches[name]) for name in names} }")
                    viewport = matches[names[0]][0][0]
                    require(all(matches[name][0][0] is viewport for name in names),
                            f"modular ports are in different viewport objects: {names!r}")
                    targets = {name: matches[name][0][1] for name in names}
                    view = viewport.get("bounds", {})
                    top = float(view.get("y", 0))
                    bottom = top + float(view.get("height", 0))
                    target_rects = {name: target.get("bounds", {}) for name, target in targets.items()}
                    target_top = min(float(rect.get("y", 0)) for rect in target_rects.values())
                    target_bottom = max(
                        float(rect.get("y", 0)) + float(rect.get("height", 0))
                        for rect in target_rects.values())
                    if target_top >= top + 1 and target_bottom <= bottom - 1:
                        return wait_for_stable_modular_ports(names)

                    viewport_height_from_tree = float(view.get("height", 0))
                    require(target_bottom - target_top <= viewport_height_from_tree - 2,
                            f"modular ports cannot fit simultaneously inside viewport: "
                            f"{names!r} target_union=({target_top}, {target_bottom}), "
                            f"viewport={view!r}")

                    content_y = float(state.get("contentY", 0))
                    content_height = float(state.get("contentHeight", 0))
                    viewport_height = float(state.get("height", view.get("height", 0)))
                    require(content_height > viewport_height > 0,
                            f"modular.viewport has no scrollable vertical range: {state!r}")
                    delta = (target_top - (top + 1) if target_top < top + 1
                             else target_bottom - (bottom - 1))
                    scroll_range = content_height - viewport_height
                    desired_content_y = min(scroll_range, max(0.0, content_y + delta))
                    actual_delta = desired_content_y - content_y
                    require(abs(actual_delta) > 0.5,
                            f"modular ports remain clipped at scroll limit: "
                            f"ports={names!r}, contentY={content_y}, "
                            f"contentHeight={content_height}, viewportHeight={viewport_height}, "
                            f"targets={target_rects!r}, viewport={view!r}")

                    view_right = float(view.get("x", 0)) + float(view.get("width", 0))
                    bars = [
                        node for node in _walk(viewport)
                        if "scrollbar" in str(node.get("type", "")).lower() and
                        node.get("visible") is True and node.get("enabled") is True and
                        float(node.get("bounds", {}).get("height", 0)) >
                        float(node.get("bounds", {}).get("width", 0))
                    ]
                    bar = min(
                        bars,
                        key=lambda node: abs(
                            float(node.get("bounds", {}).get("x", 0)) +
                            float(node.get("bounds", {}).get("width", 0)) - view_right),
                        default=None)
                    require(bar is not None,
                            f"modular.viewport has no visible enabled vertical ScrollBar: "
                            f"{[node_summary(node) for node in bars]!r}")
                    track = bar.get("bounds", {})
                    track_x = float(track.get("x", 0))
                    track_y = float(track.get("y", 0))
                    track_width = float(track.get("width", 0))
                    track_height = float(track.get("height", 0))
                    require(track_width > 0 and track_height > 0 and
                            abs(track_x + track_width - view_right) <= max(24.0, track_width * 2),
                            f"vertical ScrollBar is not on modular.viewport's right edge: "
                            f"bar={track!r}, viewport={view!r}")

                    thumb_candidates = [
                        node for node in _walk(bar)
                        if node is not bar and node.get("visible") is True and
                        float(node.get("bounds", {}).get("height", 0)) > 0 and
                        float(node.get("bounds", {}).get("height", 0)) < track_height - 2 and
                        float(node.get("bounds", {}).get("width", 0)) >= track_width * 0.5
                    ]
                    thumb = max(
                        thumb_candidates,
                        key=lambda node: float(node.get("bounds", {}).get("height", 0)),
                        default=None)
                    current_formula = track_y + (
                        (content_y + viewport_height / 2) / content_height * track_height)
                    desired_formula = track_y + (
                        (desired_content_y + viewport_height / 2) /
                        content_height * track_height)
                    thumb_y = (
                        float(thumb.get("bounds", {}).get("y", 0)) +
                        float(thumb.get("bounds", {}).get("height", 0)) / 2
                        if thumb is not None else current_formula)
                    destination_y = thumb_y + desired_formula - current_formula
                    if thumb is not None:
                        half_thumb = float(thumb.get("bounds", {}).get("height", 0)) / 2
                        destination_y = min(track_y + track_height - half_thumb,
                                            max(track_y + half_thumb, destination_y))
                    bar_center_x = track_x + track_width / 2
                    last_sample.update({
                        "scrollbar": node_summary(bar),
                        "thumb": node_summary(thumb) if thumb is not None else None,
                        "scroll_content": {
                            "before": content_y,
                            "desired": desired_content_y,
                            "contentHeight": content_height,
                            "viewportHeight": viewport_height,
                        },
                        "thumb_drag": {
                            "from": [bar_center_x, thumb_y],
                            "to": [bar_center_x, destination_y],
                        },
                    })
                    drag = self.dbg("drag", **{
                        "from": {"windowX": bar_center_x, "windowY": thumb_y},
                        "to": {"windowX": bar_center_x, "windowY": destination_y},
                        "steps": 12,
                    })
                    require(drag.get("sent") == "drag",
                            f"modular.viewport ScrollBar thumb drag was not sent: {drag!r}")
                    settled = wait_for_viewport_idle()
                    after_content_y = float(settled.get("contentY", content_y))
                    last_sample["scrollbar_drag_result"] = drag
                    last_sample["contentY_after_drag"] = after_content_y
                    require(abs(after_content_y - content_y) > 0.5,
                            f"visible modular.viewport thumb drag did not move contentY: "
                            f"{last_sample!r}")
                raise TimeoutError(
                    f"unable to bring all ports {names!r} inside modular.viewport after scrollbar drags")
            except Exception as error:
                screenshot = None
                screenshot_error = None
                try:
                    screenshot = self.capture("p4-modular-port-settle-failure")
                except Exception as capture_error:
                    screenshot_error = type(capture_error).__name__
                last_sample.update({
                    "targets": names,
                    "error": f"{type(error).__name__}: {error}",
                    "screenshot": screenshot.get("file") if screenshot else None,
                    "screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                    "screenshot_error": screenshot_error,
                })
                self.record("modular_port_stability_diagnostic", last_sample)
                raise

        def settle_modular_port(name: str) -> dict[str, Any]:
            return settle_modular_ports([name])[name]

        def click_modular_port(name: str, target: dict[str, Any]) -> dict[str, Any]:
            require(target.get("objectName") == name and target.get("visible") is True and
                    target.get("enabled") is True and modular_viewport_contains(target),
                    f"refusing to click a non-visible modular port: {name} {target!r}")
            rect = target.get("bounds", {})
            click = self.dbg(
                "click",
                windowX=float(rect.get("x", 0)) + float(rect.get("width", 0)) / 2,
                windowY=float(rect.get("y", 0)) + float(rect.get("height", 0)) / 2,
            )
            require(click.get("sent") == "click",
                    f"visible modular port did not receive a real QtTest click: {name} {click!r}")
            return click


        self._ensure_visible("workspace.rack")
        self._click("workspace.rack")
        self.wait_for("active trial Rack workspace and modular source selector", lambda: (
            True if self._current_branch() == self.trial_branch and
            self._read("workspace.rack", "checked").get("checked") is True and
            (lambda item: item and item.get("visible") is True and item.get("enabled") is True)(
                self._safe_bounds("source.device:modular")) else None))
        before = self._project()
        require(not any(item.get("kind") == "modular" for item in before.get("devices", [])),
                "trial unexpectedly already contains a modular device")
        source_track = next((track for track in before.get("tracks", [])
                             if isinstance(track, dict) and track.get("kind") not in
                             {"instrument", "master"}), None)
        require(source_track is not None and source_track.get("id"),
                "trial has no existing non-instrument track to force a new modular source")
        source_row = "track:" + str(source_track["id"])
        if self._read(source_row, "current").get("current") is not True:
            self._ensure_visible(source_row)
            self._click(source_row)
        self.wait_for("non-instrument track selected before modular creation", lambda: (
            True if self._read(source_row, "current").get("current") is True else None))
        source_selector = "source.device:modular"
        self._ensure_visible(source_selector)
        selector_bounds = self._safe_bounds(source_selector) or {}
        selector_state = self._read(source_selector, "hint", "enabled")
        source_hint = str(selector_state.get("hint", ""))
        require(selector_bounds.get("visible") is True and selector_bounds.get("enabled") is True and
                selector_state.get("enabled") is True and "新建" in source_hint,
                f"modular source control is not on the new-track path: {source_hint!r}")
        source_click = self._click(source_selector)
        self.record("modular_source_visible_qttest_click", {
            "active_trial_branch": self.trial_branch,
            "selected_source_track_kind": source_track.get("kind"),
            "visible": selector_bounds.get("visible") is True,
            "enabled": selector_state.get("enabled") is True,
            "new_track_hint": source_hint,
            "qt_test_mouse_event": source_click.get("sent") == "click",
        })
        def modular_created() -> dict[str, Any] | None:
            project = self._project()
            device = next((item for item in project.get("devices", [])
                           if item.get("kind") == "modular"), None)
            if not device:
                return None
            track = _owner_track(project, str(device.get("id", "")))
            clip = next((item for item in project.get("clips", [])
                         if track and item.get("track_id") == track.get("id") and item.get("pattern_id")), None)
            return {"project": project, "device": device, "track": track, "clip": clip} \
                if track and clip else None
        try:
            created = self.wait_for(
                "real modular instrument track and four-bar MIDI clip",
                modular_created, timeout=40)
        except TimeoutError:
            screenshot_record = None
            screenshot_error = None
            try:
                screenshot_record = self.capture("p4-modular-source-click-failure")
            except Exception as error:
                screenshot_error = type(error).__name__
            active_branch = self._current_branch()
            latest = self._project()
            selector = self._safe_bounds("source.device:modular") or {}
            status = str(self._read("status.message", "text").get("text", ""))[:240]
            self.record("modular_source_action_diagnostic", {
                "active_branch": active_branch,
                "selected_source_track": {
                    "id": source_track["id"], "kind": source_track.get("kind"),
                },
                "source_hint": source_hint,
                "qt_test_click_sent": source_click.get("sent") == "click",
                "selector_visible": selector.get("visible") is True,
                "selector_enabled": selector.get("enabled") is True,
                "device_count": len(latest.get("devices", [])),
                "modular_device_count": sum(
                    item.get("kind") == "modular" for item in latest.get("devices", [])),
                "track_count": len(latest.get("tracks", [])),
                "instrument_track_count": sum(
                    item.get("kind") == "instrument" for item in latest.get("tracks", [])),
                "pattern_clip_count": sum(
                    bool(item.get("pattern_id")) for item in latest.get("clips", [])),
                "status_message": status,
                "failure_screenshot_captured": screenshot_record is not None,
                "failure_screenshot_bytes": (
                    screenshot_record.get("bytes") if screenshot_record else None),
                "failure_screenshot_error": screenshot_error,
            })
            raise
        self.modular_device_id = str(created["device"].get("id", ""))
        self.modular_track_id = str(created["track"].get("id", ""))
        self.modular_clip_id = str(created["clip"].get("id", ""))
        require(created["track"].get("kind") == "instrument", "modular did not create an instrument/MIDI track")
        require(abs(_qn(created["clip"].get("length")) - 16.0) < 1e-9,
                f"modular source action did not create the expected four-bar/16-QN MIDI clip: {created['clip']!r}")
        pattern_id = str(created["clip"].get("pattern_id", ""))
        require(pattern_id, "modular MIDI clip has no editable Pattern reference")
        pattern = next((item for item in created["project"].get("patterns", [])
                        if item.get("id") == pattern_id), None)
        require(pattern is not None, "modular MIDI clip has no editable Pattern")
        notes_before = list(pattern.get("notes", []))
        canvas = self.wait_for("real selected modular Piano Roll", lambda: (
            item if (item := self._bounds("pianoRollCanvas")).get("visible") is True else None), timeout=20)
        piano = self._read("pianoRollCanvas", "clipId", "visibleStartQuarterNotes", "pixelsPerQuarter",
                           "topPitch", "noteHeight", "keyboardWidth", "rulerHeight", "velocityLaneHeight")
        if (piano.get("clipId") != self.modular_clip_id or
                self._read("workspace.piano", "checked").get("checked") is not True):
            self._ensure_visible("workspace.piano")
            self._click("workspace.piano")
            self.wait_for("Piano Roll workspace selected", lambda: (
                True if self._read("workspace.piano", "checked").get("checked") is True else None))
            canvas = self.wait_for("visible Piano Roll after workspace selection", lambda: (
                item if (item := self._bounds("pianoRollCanvas")).get("visible") is True else None), timeout=20)
            piano = self._read("pianoRollCanvas", "clipId", "visibleStartQuarterNotes", "pixelsPerQuarter",
                               "topPitch", "noteHeight", "keyboardWidth", "rulerHeight", "velocityLaneHeight")
        require(piano.get("clipId") == self.modular_clip_id,
                f"Piano Roll does not target the newly-created modular clip: {piano!r}")
        require(self._read("workspace.piano", "checked").get("checked") is True,
                "Piano Roll canvas is visible but its real workspace is not selected")
        midi_click: dict[str, Any] | None = None
        midi_point: dict[str, float] | None = None
        if not notes_before:
            canvas_box = canvas.get("bounds", {})
            visible_start = float(piano.get("visibleStartQuarterNotes", 0.0))
            ppq = float(piano.get("pixelsPerQuarter", 0.0))
            note_height = float(piano.get("noteHeight", 0.0))
            ruler_height = float(piano.get("rulerHeight", 0.0))
            keyboard_width = float(piano.get("keyboardWidth", 0.0))
            velocity_height = float(piano.get("velocityLaneHeight", 0.0))
            canvas_width = float(canvas_box.get("width", 0.0))
            canvas_height = float(canvas_box.get("height", 0.0))
            require(ppq > 0 and note_height > 0 and
                    canvas_height > ruler_height + note_height + velocity_height,
                    f"Piano Roll did not expose a usable real coordinate transform: {piano!r}, {canvas!r}")
            visible_end = visible_start + max(0.0, canvas_width - keyboard_width) / ppq
            clip_start = _qn(created["clip"].get("start")) - _qn(created["clip"].get("source_offset"))
            clip_end = clip_start + _qn(created["clip"].get("length"))
            overlap_start, overlap_end = max(visible_start, clip_start), min(visible_end, clip_end)
            require(overlap_end - overlap_start >= 0.25,
                    f"new modular clip is not inside the visible Piano Roll interval: "
                    f"clip={created['clip']!r}, viewport={piano!r}, canvas={canvas_box!r}")
            target_time = overlap_start + min(0.5, (overlap_end - overlap_start) * 0.5)
            pitch = max(0, min(127, int(float(piano.get("topPitch", 84)) - 3)))
            local_x = keyboard_width + (target_time - visible_start) * ppq
            local_y = ruler_height + (float(piano.get("topPitch", 84)) - pitch + 0.5) * note_height
            require(keyboard_width < local_x < canvas_width and
                    ruler_height < local_y < canvas_height - velocity_height,
                    f"test MIDI note falls outside the visible piano grid: "
                    f"{local_x}/{local_y} {canvas_box!r}, {piano!r}")
            midi_point = {"x": local_x, "y": local_y, "time": target_time, "pitch": float(pitch)}
            midi_click = self.dbg("doubleClick", objectName="pianoRollCanvas", x=local_x, y=local_y)
            require(midi_click.get("sent") == "doubleClick",
                    f"real Piano Roll MIDI note-entry gesture was not sent: {midi_click!r}")
        def note_created() -> dict[str, Any] | None:
            current = self._project()
            current_pattern = next((item for item in current.get("patterns", [])
                                    if item.get("id") == pattern_id), None)
            if current_pattern and len(current_pattern.get("notes", [])) > len(notes_before):
                return current_pattern
            return None
        if not notes_before:
            try:
                pattern = self.wait_for("one real user-entered MIDI note on modular clip",
                                        note_created, timeout=20)
            except TimeoutError:
                screenshot = None
                screenshot_error = None
                try:
                    screenshot = self.capture("p4-modular-midi-note-entry-failure")
                except Exception as error:
                    screenshot_error = type(error).__name__
                current = self._project()
                current_pattern = next((item for item in current.get("patterns", [])
                                        if item.get("id") == pattern_id), None)
                self.record("modular_midi_note_entry_diagnostic", {
                    "clip": created["clip"], "pattern_id": pattern_id,
                    "notes_before": len(notes_before),
                    "notes_after": len(current_pattern.get("notes", [])) if current_pattern else None,
                    "canvas_bounds": canvas_box, "piano": piano,
                    "actual_qttest_double_click": midi_click,
                    "requested_local_point": midi_point,
                    "failure_screenshot": screenshot.get("file") if screenshot else None,
                    "failure_screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                    "failure_screenshot_error": screenshot_error,
                })
                raise
        else:
            require(len(notes_before) > 0, "modular MIDI Pattern has no notes")
        if self._read("workspace.rack", "checked").get("checked") is not True:
            self._ensure_visible("workspace.rack")
            rack_workspace_click = self._click("workspace.rack")
            require(rack_workspace_click.get("sent") == "click",
                    "Rack workspace was not activated by a real QtTest click after clip entry")
        self.wait_for("Rack workspace selected after Piano Roll note entry", lambda: (
            True if self._read("workspace.rack", "checked").get("checked") is True else None))
        if self._read("dock.rack", "checked").get("checked") is not True:
            self._ensure_visible("dock.rack")
            rack_dock_click = self._click("dock.rack")
            require(rack_dock_click.get("sent") == "click",
                    "Rack dock was not selected by a real QtTest click")
        self.wait_for("Rack device-chain dock selected", lambda: (
            True if self._read("dock.rack", "checked").get("checked") is True else None))
        editor_bounds = self.wait_for("visible modular editor after Rack selection", lambda: (
            item if (item := self._bounds("modular.editor")).get("visible") is True else None))
        require(editor_bounds.get("width", 0) > 0 and editor_bounds.get("height", 0) > 0,
                f"selected modular editor has no visible extent: {editor_bounds!r}")
        device_before = _project_device(self._project(), self.modular_device_id)
        require(device_before is not None, "new modular device disappeared from trial branch")
        committed_patch = _modular_patch(device_before)
        original_connections = _connections(committed_patch)
        filter_node = next((item for item in committed_patch["nodes"]
                            if int(item.get("id", 0)) == 4 and item.get("kind") == "filter"), None)
        require(filter_node is not None, "default modular graph lacks its standard filter node #4")
        original_cutoff = float(filter_node.get("parameters", {}).get("filter.cutoff_hz", 0))
        require(original_cutoff == 8000.0 and (3, 0, 4, 1) in original_connections,
                f"unexpected standard modular fixture: cutoff={original_cutoff}, routes={original_connections!r}")
        draft_cutoff = edit_modular_entry("modular.parameterValue:4/filter.cutoff_hz", "4000")
        require(self._state("modular.draftState") == "draft", "modular edit did not remain an unapplied draft")
        require(abs(draft_cutoff - 4000.0) < 1e-9,
                f"modular visible Entry draft value did not update: {draft_cutoff}")
        require(abs(_number(self._read("modular.committedValue:4/filter.cutoff_hz", "text").get("text")) -
                    original_cutoff) < 1e-9, "modular draft changed the committed value before Apply")
        # Force a real head change while the QML draft is pending: Apply must be blocked as stale.
        old_name = str(self._read("project.name", "value").get("value", ""))
        require(old_name, "Studio project title Entry did not expose its current value")
        old_revision = self._revision()
        self._replace_text("project.name", old_name + " P4 guard", commit=True)
        self._wait_revision_change(self.trial_branch, old_revision, "GUI project-title edit changed branch head")
        self.wait_for("modular draft stale guard", lambda: self._state("modular.draftState") == "stale")
        self._ensure_visible("modular.apply")
        stale_apply = wait_for_stable_modular_controls(["modular.apply"], require_enabled=False)
        require(stale_apply["bounds"]["modular.apply"].get("enabled") is False,
                "stale modular draft still enabled Apply")
        self._ensure_visible("modular.discard")
        wait_for_stable_modular_controls(["modular.discard"])
        self._click("modular.discard")
        self.wait_for("explicit stale-draft discard restored committed state",
                      lambda: self._state("modular.draftState") == "committed")
        discarded_project = self._project()
        discarded_device = _project_device(discarded_project, self.modular_device_id)
        require(discarded_device is not None and _modular_patch(discarded_device) == committed_patch,
                "stale draft discard mutated the committed modular graph")
        restore_revision = self._revision()
        self._replace_text("project.name", old_name, commit=True)
        self._wait_revision_change(self.trial_branch, restore_revision, "restore private trial project title")

        revision_before_invalid = self._revision()
        committed_before_invalid = self._project()
        baseline_render_meta, baseline_render = self._listen(
            self.trial_branch, revision_before_invalid, signal="track",
            object_id=self.modular_track_id, label="p4-modular-before")
        edit_modular_entry("modular.parameterValue:4/filter.cutoff_hz", "4000")
        count_before = int(self._read("modular.connectionCount", "count").get("count", -1))
        source_port = "modular.port.out:3:0"
        source_bounds = settle_modular_port(source_port)
        source_click = click_modular_port(source_port, source_bounds)
        require(source_click.get("sent") == "click",
                f"invalid-route source port did not receive a real click: {source_click!r}")
        source_selection_screenshot = self.capture("p4-modular-source-port-selected")
        source_selection = self._read(
            "modular.editor", "selectedSourceNodeId", "selectedSourcePortIndex")
        wire_hint_before = str(self._read("modular.wireHint", "text").get("text", ""))
        require(int(source_selection.get("selectedSourceNodeId", 0)) == 3 and
                int(source_selection.get("selectedSourcePortIndex", -1)) == 0 and "#3:0" in wire_hint_before,
                f"visible output click did not select control port #3:0: "
                f"state={source_selection!r}, hint={wire_hint_before!r}")
        destination_bounds = settle_modular_port("modular.port.in:4:0")
        destination_click = click_modular_port("modular.port.in:4:0", destination_bounds)
        require(destination_click.get("sent") == "click",
                f"invalid-route destination port did not receive a real click: {destination_click!r}")
        error_text = str(self._read("modular.error", "text").get("text", ""))
        wire_hint_after = str(self._read("modular.wireHint", "text").get("text", ""))
        if "control" not in error_text.lower() or "audio" not in error_text.lower():
            screenshot = None
            screenshot_error = None
            try:
                screenshot = self.capture("p4-modular-invalid-route-failure")
            except Exception as error:
                screenshot_error = type(error).__name__
            current = self._project()
            current_device = _project_device(current, self.modular_device_id)
            current_connections = (
                _connections(_modular_patch(current_device)) if current_device else set())
            source_selection_after = self._read(
                "modular.editor", "selectedSourceNodeId", "selectedSourcePortIndex")
            self.record("modular_invalid_typed_port_diagnostic", {
                "source_port_bounds": source_bounds, "source_click": source_click,
                "destination_port_bounds": destination_bounds, "destination_click": destination_click,
                "source_selection_after": source_selection_after,
                "wire_hint_before": wire_hint_before, "wire_hint_after": wire_hint_after,
                "source_selection_before": source_selection,
                "source_selection_screenshot": source_selection_screenshot.get("file"),
                "error_text": error_text, "draft_state": self._state("modular.draftState"),
                "connection_count_before": count_before,
                "connection_count_after": int(
                    self._read("modular.connectionCount", "count").get("count", -1)),
                "connections_unchanged": current_connections == original_connections,
                "revision_before": revision_before_invalid, "revision_after": self._revision(),
                "failure_screenshot": screenshot.get("file") if screenshot else None,
                "failure_screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                "failure_screenshot_error": screenshot_error,
            })
            require(False, f"typed-port mismatch was not visibly rejected: {error_text!r}")
        require(self._state("modular.draftState") == "draft" and
                int(self._read("modular.connectionCount", "count").get("count", -1)) == count_before,
                "invalid route changed modular draft state/connection count")
        require(abs(_number(self._read("modular.committedValue:4/filter.cutoff_hz", "text").get("text")) -
                    original_cutoff) < 1e-9, "unapplied modular draft mutated its committed parameter")
        require(self._revision() == revision_before_invalid and
                _digest(self._project()) == _digest(committed_before_invalid),
                "invalid modular route unexpectedly committed a branch revision")

        add_node_control = "modular.addNode"
        self._ensure_visible(add_node_control)
        settled_add_node = wait_for_stable_modular_controls([add_node_control])
        add_node_bounds = settled_add_node["bounds"][add_node_control]
        require(add_node_bounds.get("visible") is True and add_node_bounds.get("enabled") is True,
                f"modular Add Node control is not actually visible/enabled after scrolling: {add_node_bounds!r}")
        add_node_path = _tree_path(self._tree(), add_node_control)
        require(add_node_path is not None, "modular Add Node control disappeared from the QML tree")
        library = next((node for node in reversed(add_node_path[:-1])
                        if "flickable" in str(node.get("type", "")).lower()), None)
        if library is not None:
            viewport = library.get("bounds", {})
            item = add_node_path[-1].get("bounds", {})
            vx, vy = float(viewport.get("x", 0)), float(viewport.get("y", 0))
            vw, vh = float(viewport.get("width", 0)), float(viewport.get("height", 0))
            ix, iy = float(item.get("x", 0)), float(item.get("y", 0))
            iw, ih = float(item.get("width", 0)), float(item.get("height", 0))
            require(iw > 0 and ih > 0 and ix >= vx + 1 and iy >= vy + 1 and
                    ix + iw <= vx + vw - 1 and iy + ih <= vy + vh - 1,
                    f"modular Add Node remains clipped by LibraryPane after real scroll: "
                    f"control={item!r}, viewport={viewport!r}")
        add_node_click = self._click(add_node_control)
        require(add_node_click.get("sent") == "click",
                "modular Add Node was not activated by a real QtTest click")
        add_envelope_control = "modular.add:envelope"
        self._ensure_visible(add_envelope_control)
        settled_envelope = wait_for_stable_modular_controls([add_envelope_control])
        envelope_bounds = settled_envelope["bounds"][add_envelope_control]
        require(envelope_bounds.get("visible") is True and envelope_bounds.get("enabled") is True,
                f"modular envelope menu item is not visible/enabled: {envelope_bounds!r}")
        add_envelope_click = self._click(add_envelope_control)
        require(add_envelope_click.get("sent") == "click",
                "modular envelope menu item was not activated by a real QtTest click")
        self.wait_for("new envelope node is present in modular draft",
                      lambda: int(self._read("modular.nodeCount", "count").get("count", 0)) == 8)
        outside_source = "modular.port.out:8:0"
        outside_source_bounds = settle_modular_port(outside_source)
        visible_viewport = modular_viewport_for_port(outside_source_bounds)
        require(visible_viewport is not None,
                f"visible source has no matching modular.viewport: {outside_source_bounds!r}")
        viewport_bounds = visible_viewport.get("bounds", {})
        viewport_x = float(viewport_bounds.get("x", 0))
        viewport_y = float(viewport_bounds.get("y", 0))
        viewport_width = float(viewport_bounds.get("width", 0))
        viewport_height = float(viewport_bounds.get("height", 0))
        screen_height = int(self.xvfb_screen.split("x")[1])
        outside_x = viewport_x + viewport_width / 2
        outside_y = viewport_y + viewport_height + 6
        if outside_y >= screen_height - 1:
            outside_y = viewport_y - 6
        require((outside_y < viewport_y or outside_y >= viewport_y + viewport_height) and
                0 <= outside_x < 2560 and 0 <= outside_y < screen_height,
                f"no on-screen release point exists outside modular.viewport: "
                f"viewport={viewport_bounds!r}, release=({outside_x},{outside_y})")
        outside_drag_result = self.dbg("drag", **{
            "from": {
                "windowX": float(outside_source_bounds["bounds"]["x"]) +
                float(outside_source_bounds["bounds"]["width"]) / 2,
                "windowY": float(outside_source_bounds["bounds"]["y"]) +
                float(outside_source_bounds["bounds"]["height"]) / 2,
            },
            "to": {"windowX": outside_x, "windowY": outside_y},
            "steps": 16,
        })
        require(outside_drag_result.get("sent") == "drag",
                f"outside-viewport modular drag was not sent by QtTest: {outside_drag_result!r}")
        try:
            outside_error = self.wait_for("release outside clipped ModularEditor viewport is rejected", lambda: (
                text if self._read("modular.editor", "pointerWireActive").get("pointerWireActive") is False and
                "未更改连线" in
                (text := str(self._read("modular.error", "text").get("text", ""))) else None))
        except TimeoutError:
            screenshot = self.capture("p4-modular-clipped-release-failure")
            self.record("modular_clipped_release_diagnostic", {
                "source_bounds": outside_source_bounds["bounds"],
                "viewport_bounds": viewport_bounds,
                "release": {"x": outside_x, "y": outside_y},
                "qt_test_event": outside_drag_result,
                "pointer_wire_active": self._read("modular.editor", "pointerWireActive").get("pointerWireActive"),
                "error_text": self._read("modular.error", "text").get("text"),
                "connections": self._read("modular.connectionCount", "count").get("count"),
                "screenshot": screenshot.get("file"), "screenshot_bytes": screenshot.get("bytes"),
            })
            raise
        outside_count = int(self._read("modular.connectionCount", "count").get("count", -1))
        outside_unchanged = (
            outside_count == count_before and self._revision() == revision_before_invalid and
            _digest(self._project()) == _digest(committed_before_invalid))
        if not outside_unchanged:
            screenshot = self.capture("p4-modular-clipped-release-mutated")
            self.record("modular_clipped_release_mutation_diagnostic", {
                "source_bounds": outside_source_bounds["bounds"],
                "viewport_bounds": viewport_bounds,
                "release": {"x": outside_x, "y": outside_y},
                "qt_test_event": outside_drag_result,
                "error_text": outside_error, "connection_count": outside_count,
                "revision": self._revision(),
                "screenshot": screenshot.get("file"), "screenshot_bytes": screenshot.get("bytes"),
            })
            require(False, "outside-viewport drag changed the modular draft/project")
        outside_drop = {
            "source": outside_source_bounds["bounds"], "viewport": viewport_bounds,
            "release": {"x": outside_x, "y": outside_y},
            "qt_test_event": outside_drag_result, "error": outside_error,
            "connection_count_unchanged": outside_count == count_before,
        }

        # Remove the nearby default control edge, then prove a real same-type drag creates it.
        disconnect_control = "modular.disconnect:3:0:4:1"
        self._ensure_visible(disconnect_control)
        stable_disconnect = wait_for_stable_modular_controls([disconnect_control])
        disconnect_bounds = stable_disconnect["bounds"][disconnect_control]
        require(disconnect_bounds.get("visible") is True and disconnect_bounds.get("enabled") is True and
                modular_viewport_contains(disconnect_bounds),
                f"nearby modular connection cannot be visibly removed before drag proof: {disconnect_bounds!r}")
        disconnect_click = self._click(disconnect_control)
        require(disconnect_click.get("sent") == "click",
                "nearby modular connection was not removed by a real QtTest click")
        self.wait_for("nearby route removed from the modular draft",
                      lambda: int(self._read("modular.connectionCount", "count").get("count", -1)) ==
                      count_before - 1)
        require(self._revision() == revision_before_invalid and
                _digest(self._project()) == _digest(committed_before_invalid),
                "visible route removal unexpectedly committed the modular draft")

        drag_source = "modular.port.out:3:0"
        drag_destination = "modular.port.in:4:1"
        stable_pair = settle_modular_ports([drag_source, drag_destination])
        drag_source_bounds = stable_pair[drag_source]
        drag_destination_bounds = stable_pair[drag_destination]
        require(modular_viewport_contains(drag_source_bounds) and
                modular_viewport_contains(drag_destination_bounds),
                f"nearby same-type drag endpoints are not simultaneously visible: "
                f"{drag_source_bounds!r}, {drag_destination_bounds!r}")
        drag_source_rect = drag_source_bounds["bounds"]
        drag_destination_rect = drag_destination_bounds["bounds"]
        drag_result = self.dbg("drag", **{
            "from": {
                "windowX": float(drag_source_rect["x"]) + float(drag_source_rect["width"]) / 2,
                "windowY": float(drag_source_rect["y"]) + float(drag_source_rect["height"]) / 2,
            },
            "to": {
                "windowX": float(drag_destination_rect["x"]) + float(drag_destination_rect["width"]) / 2,
                "windowY": float(drag_destination_rect["y"]) + float(drag_destination_rect["height"]) / 2,
            },
            "steps": 16,
        })
        require(drag_result.get("sent") == "drag",
                f"same-type modular wire was not created by a real QtTest drag: {drag_result!r}")
        route_3_control = "modular.connection:3:0:4:1"
        self.wait_for("same-type port drag restores the draft connection", lambda: (
            item if (item := self._safe_bounds(route_3_control)) and item.get("visible") is True and
            int(self._read("modular.connectionCount", "count").get("count", -1)) == count_before else None))
        self._ensure_visible(route_3_control)
        stable_route = wait_for_stable_modular_controls([route_3_control])
        route_bounds = stable_route["bounds"][route_3_control]
        require(modular_viewport_contains(route_bounds),
                f"drag-created route is not visible inside modular.viewport: {route_bounds!r}")
        require(self._state("modular.draftState") == "draft" and
                int(self._read("modular.connectionCount", "count").get("count", -1)) == count_before,
                "same-type drag did not add exactly one valid route back to the modular draft")
        valid_wire_drag = {
            "qt_test_event": drag_result, "source": drag_source_rect,
            "destination": drag_destination_rect,
            "route": [3, 0, 4, 1], "route_bounds": route_bounds["bounds"],
            "connections_before_drag": count_before - 1,
            "connections_after_drag": count_before,
        }

        # The new node is a visible user click selection followed by a visible input click.
        source_wire = "modular.port.out:8:0"
        destination_wire = "modular.port.in:4:1"
        source_wire_bounds = settle_modular_port(source_wire)
        source_wire_click = click_modular_port(source_wire, source_wire_bounds)
        require(source_wire_click.get("sent") == "click",
                f"new envelope output did not receive a real visible click: {source_wire_click!r}")
        new_source_selection = self._read(
            "modular.editor", "selectedSourceNodeId", "selectedSourcePortIndex")
        new_source_hint = str(self._read("modular.wireHint", "text").get("text", ""))
        require(int(new_source_selection.get("selectedSourceNodeId", 0)) == 8 and
                int(new_source_selection.get("selectedSourcePortIndex", -1)) == 0 and "#8:0" in new_source_hint,
                f"visible new envelope output click was not selected: "
                f"state={new_source_selection!r}, hint={new_source_hint!r}")
        destination_wire_bounds = settle_modular_port(destination_wire)
        destination_wire_click = click_modular_port(destination_wire, destination_wire_bounds)
        require(destination_wire_click.get("sent") == "click",
                f"new envelope destination did not receive a real visible click: {destination_wire_click!r}")
        valid_route_error = str(self._read("modular.error", "text").get("text", ""))
        require(not valid_route_error,
                f"compatible click-route still reported a modular error: {valid_route_error!r}")
        route_control = "modular.connection:8:0:4:1"
        self.wait_for("visible clicks rewire the filter control input to node 8", lambda: (
            item if (item := self._safe_bounds(route_control)) and item.get("visible") is True and
            int(self._read("modular.connectionCount", "count").get("count", -1)) == count_before else None))
        self._ensure_visible(route_control)
        settled_route_click = wait_for_stable_modular_controls([route_control])
        route_click_bounds = settled_route_click["bounds"][route_control]
        require(modular_viewport_contains(route_click_bounds),
                f"click-rewired route did not stabilize inside modular.viewport: {route_click_bounds!r}")
        require(self._state("modular.draftState") == "draft" and
                int(self._read("modular.connectionCount", "count").get("count", -1)) == count_before and
                self._bounds(route_control).get("visible") is True,
                "visible node-8 click rewire did not replace exactly one draft connection")
        valid_route_click = {
            "source": source_wire_bounds["bounds"], "source_click": source_wire_click,
            "source_selection": new_source_selection, "wire_hint": new_source_hint,
            "destination": destination_wire_bounds["bounds"], "destination_click": destination_wire_click,
            "route_bounds": route_click_bounds["bounds"],
        }
        self._ensure_visible("modular.apply")
        wait_for_stable_modular_controls(["modular.apply"])
        self._click("modular.apply")
        revision_after = self._wait_revision_change(self.trial_branch, revision_before_invalid,
                                                     "explicit modular Apply")
        applied = self._project()
        device_after = _project_device(applied, self.modular_device_id)
        require(device_after is not None, "applied modular device missing from trial branch")
        patch_after = _modular_patch(device_after)
        require((8, 0, 4, 1) in _connections(patch_after) and
                (3, 0, 4, 1) not in _connections(patch_after),
                "SDK readback does not show the applied typed-route rewire")
        filter_after = next(item for item in patch_after["nodes"] if int(item.get("id", 0)) == 4)
        require(float(filter_after.get("parameters", {}).get("filter.cutoff_hz", 0)) == 4000.0,
                "SDK readback does not show the applied filter node change")
        try:
            self.wait_for(
                "modular editor reports committed state after Apply",
                lambda: (state if (state := self._state("modular.draftState")) == "committed" else None))
        except TimeoutError:
            screenshot = None
            screenshot_error = None
            try:
                screenshot = self.capture("p4-modular-apply-state-failure")
            except Exception as error:
                screenshot_error = type(error).__name__
            self.record("modular_apply_state_diagnostic", {
                "draft_state": self._state("modular.draftState"),
                "apply_control": self._safe_bounds("modular.apply"),
                "discard_control": self._safe_bounds("modular.discard"),
                "trial_revision": self._revision(),
                "expected_revision": revision_after,
                "screenshot": screenshot.get("file") if screenshot else None,
                "screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                "screenshot_error": screenshot_error,
            })
            raise
        applied_content = _content_digest(applied)
        applied_render_meta, applied_render = self._listen(
            self.trial_branch, revision_after, signal="track", object_id=self.modular_track_id,
            label="p4-modular-applied")
        changed_rms = _difference_rms(baseline_render, applied_render)
        require(changed_rms > 1e-7,
                f"modular patch edit produced no offline instrument render delta: {changed_rms}")
        self._ensure_visible("edit.undo")
        self._click("edit.undo")
        undo_revision = self._wait_revision_change(
            self.trial_branch, revision_after, "GUI modular Undo")
        undone_project = self._project()
        require(_content_digest(undone_project) == _content_digest(committed_before_invalid),
                "GUI modular Undo did not restore the pre-patch committed project")

        def wait_for_clean_modular_editor(action: str) -> dict[str, str]:
            def clean_state() -> dict[str, str] | None:
                state = self._state("modular.draftState")
                error = str(self._read("modular.error", "text").get("text") or "").strip()
                return {"draft_state": state, "error_text": error} if (
                    state == "committed" and not error) else None

            return self.wait_for(action, clean_state)

        undo_ui_state = wait_for_clean_modular_editor(
            "modular Undo leaves the editor committed with no stale error")
        self.record("modular_undo_clean_editor_state", undo_ui_state)
        undo_render_meta, undo_render = self._listen(
            self.trial_branch, undo_revision, signal="track", object_id=self.modular_track_id,
            label="p4-modular-undo")
        undo_delta = _difference_rms(baseline_render, undo_render)
        require(undo_delta < 1e-7, f"modular Undo render differs from its baseline: {undo_delta}")
        self._ensure_visible("edit.redo")
        self._click("edit.redo")
        redo_revision = self._wait_revision_change(
            self.trial_branch, undo_revision, "GUI modular Redo")
        redone_project = self._project()
        require(_content_digest(redone_project) == applied_content,
                "GUI modular Redo did not restore the applied patch project")
        redo_ui_state = wait_for_clean_modular_editor(
            "modular Redo leaves the editor committed with no stale error")
        self.record("modular_redo_clean_editor_state", redo_ui_state)
        redone_device = _project_device(redone_project, self.modular_device_id)
        require(redone_device is not None,
                "redone modular device is missing from the restored trial project")
        redone_graph = _modular_patch(redone_device)
        require(redone_graph == patch_after,
                "GUI Redo did not restore the expected modular graph exactly")
        redo_render_meta, redo_render = self._listen(
            self.trial_branch, redo_revision, signal="track", object_id=self.modular_track_id,
            label="p4-modular-redo")
        redo_delta = _difference_rms(applied_render, redo_render)
        require(redo_delta < 1e-7, f"modular Redo render differs from its applied state: {redo_delta}")
        self.expected_modular_device_id = self.modular_device_id
        self.expected_modular_graph = json.loads(json.dumps(redone_graph, sort_keys=True))
        self.expected_modular_revision = redo_revision
        self.record("modular_expected_graph_after_redo", {
            "device_id": self.expected_modular_device_id,
            "graph_digest": _digest(self.expected_modular_graph),
            "redo_revision": self.expected_modular_revision,
        })
        self._main_unchanged("modular undo/redo")
        self.record("modular_midi_patch_typed_route_invalid_draft_and_human_guard", {
            "branch": self.trial_branch, "device_id": self.modular_device_id,
            "track_id": self.modular_track_id, "clip_id": self.modular_clip_id,
            "pattern_id": pattern_id, "midi_notes": len(pattern.get("notes", [])),
            "node_count_after": len(patch_after.get("nodes", [])),
            "connection_count_before": len(original_connections),
            "connection_count_after_invalid": count_before,
            "typed_rejection": error_text,
            "stale_apply_disabled": True, "discard_restored_committed_patch": True,
            "filter_cutoff_hz": 4000.0,
            "rewired_route": [8, 0, 4, 1],
            "source_selection_screenshot": source_selection_screenshot.get("file"),
            "source_selection_state": source_selection,
            "source_selection_hint": wire_hint_before,
            "valid_same_type_drag": valid_wire_drag,
            "clipped_release_rejected_without_mutation": outside_drop,
            "new_route_click_rewire": valid_route_click,
            "render": {
                "baseline_rms": baseline_render_meta["rms"],
                "applied_rms": applied_render_meta["rms"],
                "apply_delta_rms": changed_rms,
                "undo_delta_rms": undo_delta, "redo_delta_rms": redo_delta,
                "undo_rms": undo_render_meta["rms"], "redo_rms": redo_render_meta["rms"],
            },
            "revisions": {"baseline": revision_before_invalid, "applied": revision_after,
                          "undo": undo_revision, "redo": redo_revision},
        })
        self._screenshot("p4-modular-applied")

    def _ensure_mastering_device(self, track_id: str) -> dict[str, Any]:
        project = self._project()
        track = next((item for item in project.get("tracks", []) if item.get("id") == track_id), None)
        require(track is not None, f"mastering target track is missing: {track_id}")
        track_row = "track:" + track_id
        if self._read(track_row, "current").get("current") is not True:
            self._ensure_visible(track_row)
            self._click(track_row)
        self.wait_for("mastering target track selected", lambda: (
            True if self._read(track_row, "current").get("current") is True else None))
        self._click("workspace.rack")

        devices = _devices_on_track(project, track_id, "mastering")
        if not devices:
            add_control = "chain.add"
            self._ensure_visible(add_control)
            add_bounds = self._bounds(add_control)
            require(add_bounds.get("visible") is True and add_bounds.get("enabled") is True,
                    f"mastering catalog Add control is not visible/enabled: {add_bounds!r}")
            add_click = self._click(add_control)
            require(add_click.get("sent") == "click",
                    "mastering catalog was not opened by a real QtTest click")
            insert_control = "chain.insert:mastering"
            self.wait_for("mastering item in the opened device catalog", lambda: (
                item if (item := self._safe_bounds(insert_control)) and
                item.get("visible") is True and item.get("enabled") is True else None))
            self._ensure_visible(insert_control)
            insert_bounds = self._bounds(insert_control)
            require(insert_bounds.get("visible") is True and insert_bounds.get("enabled") is True,
                    f"mastering insert catalog item is not visible/enabled: {insert_bounds!r}")
            insertion = self._click(insert_control)
            require(insertion.get("sent") == "click",
                    "mastering device was not inserted by a real QtTest click")

            def inserted() -> dict[str, Any] | None:
                current = self._project()
                candidates = _devices_on_track(current, track_id, "mastering")
                return candidates[-1] if candidates else None

            device = self.wait_for("explicitly inserted mastering device on target track",
                                   inserted, timeout=40)
        else:
            device = devices[-1]

        device_id = str(device.get("id", ""))
        require(device_id, "mastering device has no stable id")
        chain_control = "chain.device:" + device_id
        self._ensure_visible(chain_control)
        chain_bounds = self._bounds(chain_control)
        require(chain_bounds.get("visible") is True and chain_bounds.get("enabled") is True,
                f"mastering device chain control is not visible/enabled: {chain_bounds!r}")
        selection = self._click(chain_control)
        require(selection.get("sent") == "click",
                "mastering editor target was not selected by a real QtTest click")
        editor_bounds = self.wait_for("visible mastering editor for selected target device", lambda: (
            item if (item := self._bounds("mastering.editor")).get("visible") is True else None))
        require(editor_bounds.get("width", 0) > 0 and editor_bounds.get("height", 0) > 0,
                f"selected mastering editor has no visible extent: {editor_bounds!r}")
        selected = _project_device(self._project(), device_id)
        require(selected is not None and selected.get("kind") == "mastering" and
                selected.get("track_id", track_id) == track_id,
                "selected mastering device no longer belongs to the requested target track")
        return selected

    def _mastering_workflow(self) -> None:
        device = self._ensure_mastering_device(self.mastering_track_id)
        self.mastering_device_id = str(device.get("id", ""))
        require(self.mastering_device_id, "mastering device id is empty")
        project_before = self._project()
        device_before = _project_device(project_before, self.mastering_device_id)
        require(device_before is not None, "new mastering device missing from trial snapshot")
        self.mastering_track_id = str(device_before.get("track_id", self.mastering_track_id))
        def click_visible_switch(object_name: str, row_name: str) -> dict[str, Any]:
            """Click only a stable, enabled Switch fully inside its row and clipping viewports."""
            self._ensure_visible(row_name)
            previous_geometry: tuple[float, ...] | None = None

            def stable_switch() -> dict[str, Any] | None:
                nonlocal previous_geometry
                tree = self._tree()
                matches: list[tuple[dict[str, Any], list[dict[str, Any]]]] = []

                def walk(node: dict[str, Any], ancestors: list[dict[str, Any]]) -> None:
                    path = ancestors + [node]
                    if (node.get("objectName") == object_name and
                            "switch" in str(node.get("type", "")).lower()):
                        matches.append((node, path))
                    for child in node.get("children", []):
                        if isinstance(child, dict):
                            walk(child, path)

                walk(tree, [])
                if len(matches) != 1:
                    previous_geometry = None
                    return None
                switch, path = matches[0]
                bounds = switch.get("bounds", {})
                x = float(bounds.get("x", 0))
                y = float(bounds.get("y", 0))
                width = float(bounds.get("width", 0))
                height = float(bounds.get("height", 0))
                if (switch.get("visible") is not True or switch.get("enabled") is not True or
                        width <= 2 or height <= 2 or any(item.get("visible") is not True
                                                          for item in path)):
                    previous_geometry = None
                    return None

                row = next((item for item in path
                            if item.get("objectName") == row_name), None)
                if row is None:
                    previous_geometry = None
                    return None
                clips = [item for item in path[:-1]
                         if "flickable" in str(item.get("type", "")).lower()]
                if not clips:
                    previous_geometry = None
                    return None
                for clip in [row, *clips]:
                    clip_bounds = clip.get("bounds", {})
                    clip_x = float(clip_bounds.get("x", 0))
                    clip_y = float(clip_bounds.get("y", 0))
                    clip_right = clip_x + float(clip_bounds.get("width", 0))
                    clip_bottom = clip_y + float(clip_bounds.get("height", 0))
                    if (x < clip_x - 0.5 or y < clip_y - 0.5 or
                            x + width > clip_right + 0.5 or
                            y + height > clip_bottom + 0.5):
                        previous_geometry = None
                        return None

                geometry = tuple(round(value, 1) for value in (x, y, width, height))
                if geometry != previous_geometry:
                    previous_geometry = geometry
                    return None
                return {
                    "bounds": bounds,
                    "geometry": geometry,
                    "clipping_ancestors": [
                        item.get("objectName") or item.get("type") for item in clips
                    ],
                }

            stable = self.wait_for(
                f"stable, unclipped mastering Switch {object_name}", stable_switch, timeout=20)
            bounds = stable["bounds"]
            require(float(bounds.get("width", 0)) > 0 and float(bounds.get("height", 0)) > 0,
                    f"visible mastering Switch has no clickable area: {bounds!r}")
            x = float(bounds.get("x", 0)) + float(bounds.get("width", 0)) / 2
            y = float(bounds.get("y", 0)) + float(bounds.get("height", 0)) / 2
            click = self.dbg("click", windowX=x, windowY=y)
            require(click.get("sent") == "click",
                    f"visible mastering Switch did not receive a real QtTest click: {click!r}")
            return {
                "click": click, "bounds": bounds, "type": "QML Switch",
                "geometry_stable": stable["geometry"],
                "clipping_ancestors": stable["clipping_ancestors"],
                "window_point": {"x": x, "y": y},
            }

        def wait_for_clean_mastering_editor(action: str) -> dict[str, str]:
            def clean_state() -> dict[str, str] | None:
                state = self._state("mastering.draftState")
                error = str(self._read("mastering.error", "text").get("text") or "").strip()
                return {"draft_state": state, "error_text": error} if (
                    state == "committed" and not error) else None

            return self.wait_for(action, clean_state)

        before_revision = self._revision()
        before_render_meta, before_render = self._listen(
            self.trial_branch, before_revision, signal="bus", object_id="demo.chord_bus",
            label="p4-mastering-before")
        require(before_render_meta["rms"] > 0,
                f"mastering baseline render is silent: {before_render_meta!r}")
        initial_clean_state = wait_for_clean_mastering_editor(
            "mastering editor committed before enabling its EQ band")
        require(initial_clean_state["draft_state"] == "committed",
                f"mastering editor was not committed before the Switch action: {initial_clean_state!r}")
        enable_band = "mastering.parameterValue:band1_enabled"
        initial_band_enabled = float(device_before.get("parameters", {}).get("band1_enabled", 0.0))
        band_toggle = None
        if initial_band_enabled < 0.5:
            band_toggle = click_visible_switch(enable_band, "mastering.parameterRow:band1_enabled")
            switch_draft = self.wait_for(
                "one visible Switch click changes the mastering draft before Apply",
                lambda: ("draft" if self._state("mastering.draftState") == "draft" else None))
            require(switch_draft == "draft",
                    "one visible Switch click did not check band 1 before Apply")
            band_toggle["checked_before"] = initial_band_enabled
            band_toggle["checked_after"] = 1.0
            band_toggle["draft_state_after_click"] = switch_draft
        expected_draft: dict[str, float] = {}
        for key, value in (("width", "1.4"), ("low_mono_amount", "1"),
                           ("low_mono_hz", "180"), ("band1_center_hz", "220"),
                           ("band1_gain_db", "3"), ("band1_q", "1")):
            control = "mastering.parameterValue:" + key
            self._ensure_visible(control)
            self._replace_text(control, value, commit=True)
            shown_value = self._read(control, "value").get("value")
            require(abs(_number(shown_value) - float(value)) < 1e-6,
                    f"visible mastering draft edit did not take for {key}: {shown_value!r}")
            expected_draft[key] = float(value)
        require(self._state("mastering.draftState") == "draft",
                "mastering edits did not remain a draft until Apply")
        branch_before_apply = self._project()
        uncommitted = _project_device(branch_before_apply, self.mastering_device_id)
        require(uncommitted is not None and uncommitted.get("parameters", {}) ==
                device_before.get("parameters", {}),
                "mastering UI draft changed SDK committed parameters before Apply")
        self._ensure_visible("mastering.apply")
        self._click("mastering.apply")
        applied_revision = self._wait_revision_change(self.trial_branch, before_revision,
                                                       "explicit mastering Apply")
        applied_project = self._project()
        require(self._revision(self.trial_branch) == applied_revision,
                "mastering Apply is not the persisted trial-branch head")
        applied_device = _project_device(applied_project, self.mastering_device_id)
        require(applied_device is not None, "mastering device missing after Apply")
        applied_parameters = applied_device.get("parameters", {})
        applied_targets = {**expected_draft, "band1_enabled": 1.0}
        for key, target in applied_targets.items():
            require(abs(float(applied_parameters.get(key, math.nan)) - target) < 1e-6,
                    f"mastering Apply/readback mismatch for {key}: {applied_parameters!r}")
        after_render_meta, after_render = self._listen(
            self.trial_branch, applied_revision, signal="bus", object_id="demo.chord_bus",
            label="p4-mastering-applied")
        changed_rms = _difference_rms(before_render, after_render)
        require(changed_rms > 1e-7,
                f"width/low-mono/EQ settings produced no offline bus render delta: {changed_rms}")
        before_content = _content_digest(project_before)
        after_content = _content_digest(applied_project)
        self._ensure_visible("edit.undo")
        self._click("edit.undo")
        undo_revision = self._wait_revision_change(self.trial_branch, applied_revision, "GUI mastering Undo")
        undone_project = self._project()
        require(_content_digest(undone_project) == before_content,
                "GUI Undo did not restore the pre-mastering committed parameters")
        undo_ui_state = wait_for_clean_mastering_editor(
            "mastering Undo leaves the editor committed with no stale error")
        self.record("mastering_undo_clean_editor_state", undo_ui_state)
        undo_meta, undo_samples = self._listen(
            self.trial_branch, undo_revision, signal="bus", object_id="demo.chord_bus",
            label="p4-mastering-undo")
        undo_delta = _difference_rms(before_render, undo_samples)
        require(undo_delta < 1e-7, f"Undo render is not the original mastering baseline: {undo_delta}")
        self._ensure_visible("edit.redo")
        self._click("edit.redo")
        redo_revision = self._wait_revision_change(self.trial_branch, undo_revision, "GUI mastering Redo")
        redone_project = self._project()
        require(_content_digest(redone_project) == after_content,
                "GUI Redo did not restore the applied mastering parameters")
        redo_ui_state = wait_for_clean_mastering_editor(
            "mastering Redo leaves the editor committed with no stale error")
        self.record("mastering_redo_clean_editor_state", redo_ui_state)
        redo_meta, redo_samples = self._listen(
            self.trial_branch, redo_revision, signal="bus", object_id="demo.chord_bus",
            label="p4-mastering-redo")
        redo_delta = _difference_rms(after_render, redo_samples)
        require(redo_delta < 1e-7, f"Redo render differs from the applied mastering snapshot: {redo_delta}")
        self._main_unchanged("mastering undo/redo")
        self.record("mastering_width_low_mono_eq_undo_redo_render_delta", {
            "branch": self.trial_branch, "track_id": self.mastering_track_id,
            "device_id": self.mastering_device_id, "parameters": {
                key: applied_parameters.get(key) for key in
                ("width", "low_mono_amount", "low_mono_hz", "band1_enabled",
                 "band1_center_hz", "band1_gain_db", "band1_q")},
            "baseline_rms": before_render_meta["rms"], "applied_rms": after_render_meta["rms"],
            "applied_difference_rms": changed_rms,
            "undo_difference_rms": undo_delta,
            "redo_difference_rms": redo_delta,
            "revisions": {"before": before_revision, "applied": applied_revision,
                          "undo": undo_revision, "redo": redo_revision},
            "verified_output_metadata": {"undo": undo_meta, "redo": redo_meta},
            "visible_draft_values": expected_draft,
            "visible_band1_switch_click": band_toggle,
            "persisted_applied_revision": applied_revision,
        })
        self._screenshot("p4-mastering-redo")

    def _import_fixture_set(self) -> None:
        self._create_fixtures()
        self._open_trial_lab()
        reference = self._import_audio("trial.import.reference", "reference", "reference")
        self._open_trial_lab()
        candidate = self._import_audio("trial.import.candidate", "candidate", "audio")
        self._open_trial_lab()
        project_before_faust = self._project()
        non_audio_tracks = [
            item for item in project_before_faust.get("tracks", [])
            if isinstance(item, dict) and item.get("id") and item.get("kind") != "audio"
        ]
        require(non_audio_tracks,
                "Faust fixture import needs an existing non-audio track to create its own audio track")
        tree = self._tree()
        reference_track_id = str(reference["track"].get("id", ""))

        def measured_visible_row(track: dict[str, Any]) -> dict[str, Any] | None:
            path = _tree_path_visible(tree, "track:" + str(track["id"]))
            if path is None or len(path) < 3:
                return None
            row, viewport = path[-1], path[-3]
            if row.get("enabled") is not True:
                return None
            bounds = row.get("bounds", {})
            viewport_bounds = viewport.get("bounds", {})
            x, y = float(bounds.get("x", 0)), float(bounds.get("y", 0))
            width, height = float(bounds.get("width", 0)), float(bounds.get("height", 0))
            viewport_x, viewport_y = (float(viewport_bounds.get("x", 0)),
                                      float(viewport_bounds.get("y", 0)))
            viewport_width = float(viewport_bounds.get("width", 0))
            viewport_height = float(viewport_bounds.get("height", 0))
            if (x < viewport_x - 1 or y < viewport_y - 1 or
                    x + width > viewport_x + viewport_width + 1 or
                    y + height > viewport_y + viewport_height + 1):
                return None
            return {"row": bounds, "viewport": viewport_bounds}

        visible_anchors = []
        for track in non_audio_tracks:
            measured = measured_visible_row(track)
            if measured is None:
                continue
            track_id = str(track["id"])
            priority = 0 if track_id == reference_track_id else (
                1 if track_id == self.mastering_track_id else 2)
            visible_anchors.append((priority, float(measured["row"].get("y", 0)),
                                    track, measured))
        require(visible_anchors,
                "no non-audio track row is fully visible in the measured TrackHeaders viewport")
        _, _, faust_import_anchor, anchor_geometry = min(
            visible_anchors, key=lambda row: (row[0], row[1]))
        faust_anchor_id = str(faust_import_anchor["id"])
        faust_anchor_row = "track:" + faust_anchor_id
        faust_anchor_name = "track.name:" + faust_anchor_id
        name_bounds = self._bounds(faust_anchor_name)
        require(name_bounds.get("visible") is True and name_bounds.get("enabled") is True,
                f"measured visible non-audio track name Entry is unavailable: {faust_anchor_id} {name_bounds!r}")
        anchor_current = self._read(faust_anchor_row, "current").get("current") is True
        anchor_click = None
        if not anchor_current:
            anchor_click = self._click(faust_anchor_name)
            require(anchor_click.get("sent") == "click",
                    f"visible non-audio track name Entry did not receive a real click: {anchor_click!r}")
        try:
            self.wait_for("measured visible non-audio track selected before Faust input import", lambda: (
                True if self._read(faust_anchor_row, "current").get("current") is True else None),
                timeout=20)
        except TimeoutError:
            screenshot = None
            try:
                screenshot = self.capture("p4-faust-import-anchor-selection-failure")
            except Exception:
                pass
            self.record("faust_import_anchor_selection_diagnostic", {
                "track_id": faust_anchor_id,
                "track_kind": faust_import_anchor.get("kind"),
                "row_bounds": anchor_geometry["row"],
                "track_list_viewport_bounds": anchor_geometry["viewport"],
                "name_entry_bounds": name_bounds,
                "click": anchor_click,
                "current_after_click": self._read(faust_anchor_row, "current").get("current"),
                "screenshot": screenshot.get("file") if screenshot else None,
            })
            raise
        self.record("faust_import_non_audio_anchor_visible_row", {
            "track_id": faust_anchor_id,
            "track_kind": faust_import_anchor.get("kind"),
            "row_bounds": anchor_geometry["row"],
            "track_list_viewport_bounds": anchor_geometry["viewport"],
            "reference_track_preferred_if_visible": faust_anchor_id == reference_track_id,
            "selection_method": "click visible track-name Entry within measured TrackHeaders bounds",
            "click": anchor_click,
        })
        faust = self._import_audio("trial.import.faust", "faust", "audio")
        self.reference_clip = reference["clip"]
        self.candidate_clip = candidate["clip"]
        self.faust_clip = faust["clip"]
        self.reference_track_id = str(reference["track"].get("id", ""))
        self.candidate_track_id = str(candidate["track"].get("id", ""))
        self.faust_track_id = str(faust["track"].get("id", ""))
        for key, info in (("reference", reference), ("candidate", candidate)):
            clip = info["clip"]
            require(not clip.get("loop", False) and
                    int(clip.get("source_start_frame", 0)) == 0 and
                    int(clip.get("source_end_frame", info["asset"].get("frames", 0))) ==
                    int(info["asset"].get("frames", 0)),
                    f"reference fit {key} clip is transformed/looped: {clip!r}")
            require(int(info["asset"].get("frames", 0)) >= SAMPLE_RATE * 2 // 5,
                    f"reference fit {key} overlap is shorter than 400 ms")
        faust_source_clip = faust["clip"]
        require(int(faust["asset"].get("frames", 0)) == FAUST_FRAMES and
                int(faust["asset"].get("sample_rate", 0)) == SAMPLE_RATE and
                not faust_source_clip.get("loop", False) and
                int(faust_source_clip.get("source_start_frame", 0)) == 0 and
                int(faust_source_clip.get("source_end_frame", FAUST_FRAMES)) == FAUST_FRAMES,
                f"Faust input must be an untransformed, non-looping, exact {FAUST_FRAMES}-frame clip: {faust_source_clip!r}")

    def _select_analysis_inputs(self) -> None:
        reference_id = str(self.reference_clip.get("id", ""))
        candidate_id = str(self.candidate_clip.get("id", ""))
        require(reference_id and candidate_id and reference_id != candidate_id,
                "reference and target clips must be explicit, distinct managed clips")
        self._ensure_visible("trial.reference.clip")
        self._click("trial.reference.clip")
        self._click("trial.reference.clip." + reference_id)
        self.wait_for("explicit reference clip selection", lambda: (
            reference_id if self._read("trial.reference.clip", "value").get("value") == reference_id else None))
        candidate_row = "trial.candidate:" + candidate_id
        search = "trial.reference.search"
        clear = "trial.candidate.clear"
        selection_count = "trial.candidate.selectionCount"
        self._ensure_visible(candidate_row)
        self._click(candidate_row)
        self.wait_for("candidate click checks one explicit row", lambda: (
            True if self._read(candidate_row, "checked").get("checked") is True and
            int(self._read(selection_count, "count").get("count", -1)) == 1 and
            self._read(clear, "enabled").get("enabled") is True else None))
        require(self._bounds(search).get("enabled") is True,
                "reference search stayed disabled after selecting a candidate")
        self._click(candidate_row)
        self.wait_for("candidate second click clears explicit selection", lambda: (
            True if self._read(candidate_row, "checked").get("checked") is False and
            int(self._read(selection_count, "count").get("count", -1)) == 0 and
            self._read(clear, "enabled").get("enabled") is False else None))
        require(self._bounds(search).get("enabled") is False,
                "reference search remained enabled after candidate selection was cleared")
        self._click(candidate_row)
        self.wait_for("candidate reselection restores the one-item selection", lambda: (
            True if self._read(candidate_row, "checked").get("checked") is True and
            int(self._read(selection_count, "count").get("count", -1)) == 1 and
            self._read(clear, "enabled").get("enabled") is True else None))
        require(self._bounds(search).get("enabled") is True,
                "reference search did not enable after candidate was reselected")
        self.record("candidate_toggle_selection_and_search_guard", {
            "candidate_clip_id": candidate_id, "selected_count_steps": [1, 0, 1],
            "click_uncheck_recheck": True, "search_enabled_only_when_selected": True,
        })

    def _reference_workflow(self) -> None:
        if not self.fixtures:
            self._import_fixture_set()
        else:
            self._open_trial_lab()
        self._select_analysis_inputs()
        self._ensure_visible("trial.reference.alignment.downbeat")
        self._replace_text("trial.reference.alignment.downbeat", "0", commit=False)
        self._ensure_visible("trial.reference.alignment.firstBeat")
        self._replace_text("trial.reference.alignment.firstBeat", "0", commit=False)
        require(self._bounds("trial.reference.search").get("enabled") is False,
                "reference search accepted an incomplete manually entered beat range")
        for name, value in (
                ("trial.reference.alignment.endBeat", "2"),
                ("trial.reference.alignment.framesPerBeat", "12000")):
            self._ensure_visible(name)
            self._replace_text(name, value, commit=False)
        candidate_id = str(self.candidate_clip.get("id", ""))
        candidate_alignment_values = (
            ("trial.candidate.alignment.downbeat:" + candidate_id, "0"),
            ("trial.candidate.alignment.firstBeat:" + candidate_id, "0"),
            ("trial.candidate.alignment.endBeat:" + candidate_id, "2"),
            ("trial.candidate.alignment.framesPerBeat:" + candidate_id, "12000"),
            ("trial.candidate.alignment.adjustment:" + candidate_id, "960"),
        )
        for name, value in candidate_alignment_values:
            self._ensure_visible(name)
            self._replace_text(name, value, commit=False)
        candidate_selector = "trial.candidate:" + candidate_id
        self._ensure_visible(candidate_selector)
        self._click(candidate_selector)
        self.wait_for("candidate deselection clears alignment overrides", lambda: (
            True if self._read(candidate_selector, "checked").get("checked") is False else None))
        self._click(candidate_selector)
        self.wait_for("candidate reselection clears old alignment field text", lambda: (
            True if self._read(candidate_selector, "checked").get("checked") is True and
            all(self._read(name, "text").get("text", "") == ""
                for name, _value in candidate_alignment_values) else None))
        for name, value in candidate_alignment_values:
            self._ensure_visible(name)
            self._replace_text(name, value, commit=False)
        require(self._bounds("trial.reference.search").get("enabled") is True,
                "valid non-default downbeat/beat-range/alignment adjustment did not enable reference search")
        before_search = self._project()
        before_search_digest = _digest(before_search)
        before_track_meta, before_track_samples = self._listen(
            self.trial_branch, self._revision(), signal="track", object_id=self.candidate_track_id,
            label="p4-reference-target-before-fit")
        require(before_track_meta["rms"] > 1e-7,
                f"reference candidate target render is silent before fit; check clip start/playhead: {before_track_meta!r}")
        self._ensure_visible("trial.reference.search")
        self._click("trial.reference.search")
        proposal_name = "trial.proposal.row:" + str(self.candidate_clip.get("id", ""))
        self.wait_for("ranked explicit reference proposal appears", lambda: (
            box if (box := self._bounds(proposal_name)).get("visible") is True else None), timeout=120)
        algorithm_readback = self._read("trial.reference.algorithm", "text").get("text", "")
        algorithm_metadata = re.search(
            r"算法版本\s+(\d+)\s+·\s+特征步长\s+(\d+)\s+帧", str(algorithm_readback))
        algorithm_version = int(algorithm_metadata.group(1)) if algorithm_metadata else -1
        feature_hop_frames = int(algorithm_metadata.group(2)) if algorithm_metadata else 0
        require(algorithm_version == 2 and feature_hop_frames == 960,
                f"reference UI did not expose the active algorithm version: {algorithm_readback!r}")
        row_read = self._read(proposal_name, "candidate")
        candidate_report = row_read.get("candidate")
        if not isinstance(candidate_report, dict):
            raise AssertionError(f"proposal UI omitted its read-only score/components readback: {row_read!r}")
        score = float(candidate_report.get("score", -1))
        require(0.0 <= score <= 1.0, f"reference candidate score is out of range: {candidate_report!r}")
        alignment = candidate_report.get("alignment", {})
        overlap_frames = int(alignment.get("overlap_frames", 0)) if isinstance(alignment, dict) else 0
        require(isinstance(alignment, dict) and SAMPLE_RATE * 2 // 5 <= overlap_frames <= 24_000,
                f"reference beat-range crop did not bound overlap to the requested two beats: "
                f"{candidate_report!r}")
        require(alignment.get("downbeat_anchored") is True and
                int(alignment.get("candidate_minus_reference_frames", 0)) == feature_hop_frames,
                f"non-default GUI downbeat and one-feature-hop adjustment did not reach the final alignment: "
                f"{alignment!r}")
        confidence = float(candidate_report.get("confidence", -1))
        require(0.0 <= confidence <= 1.0,
                f"reference UI report omitted bounded confidence: {candidate_report!r}")
        require(candidate_report.get("usable_for_timbre_proposal") is True,
                f"synthetic target did not yield an explicitly usable fit proposal: {candidate_report!r}")
        uncertainty = [str(item) for item in candidate_report.get("uncertainty", [])]
        require(not any("ambiguousAlignment" in item or "shortOverlap" in item or "lowSignal" in item
                        for item in uncertainty),
                f"synthetic one-shot fixture produced an unusable alignment: {uncertainty!r}")
        bands = candidate_report.get("bands", [])
        require(isinstance(bands, list) and bool(bands), "usable reference match returned no EQ bands")
        for band in bands:
            require(20.0 <= float(band.get("center_hz", 0)) <= 20_000.0 and
                    -6.0 <= float(band.get("gain_db", 0)) <= 6.0 and
                    0.25 <= float(band.get("q", 0)) <= 4.0,
                    f"reference EQ proposal exceeded mastering bounds: {band!r}")
        adjustment_selector = "trial.candidate.alignment.adjustment:" + candidate_id
        self._ensure_visible(adjustment_selector)
        self._replace_text(adjustment_selector, "961", commit=False)
        require(self._read("trial.reference.resultStatus", "current").get("current") is False,
                "editing alignment controls left a stale reference proposal eligible for Apply")
        self._replace_text(adjustment_selector, "960", commit=False)
        self.wait_for("restoring the analyzed alignment re-enables its proposal readback",
                      lambda: True if self._read(
                          "trial.reference.resultStatus", "current").get("current") is True else None)
        require(_digest(self._project()) == before_search_digest,
                "reference scoring auto-applied a proposal before explicit user confirmation")
        self._click("trial.proposal.select:" + str(self.candidate_clip.get("id", "")))
        target_track_option = "trial.apply.track." + self.candidate_track_id
        self._ensure_visible("trial.apply.track")
        self._click("trial.apply.track")
        self._click(target_track_option)
        self.wait_for("explicit reference proposal target selected", lambda: (
            self.candidate_track_id if self._read("trial.apply.track", "value").get("value") ==
            self.candidate_track_id else None))
        apply_bounds = self._bounds("trial.proposal.apply")
        require(apply_bounds.get("enabled") is True,
                f"explicitly selected usable fit did not enable its Apply button: {apply_bounds!r}")
        before_revision = self._revision()
        self._click("trial.proposal.apply")
        after_revision = self._wait_revision_change(self.trial_branch, before_revision,
                                                    "explicit reference EQ fit Apply", timeout=60)
        fit_project = self._project()
        fit_devices = _devices_on_track(fit_project, self.candidate_track_id, "mastering")
        require(bool(fit_devices), "reference Apply did not create a regular mastering device on the selected target track")
        fit_device = fit_devices[-1]
        fit_params = fit_device.get("parameters", {})
        require(any(float(fit_params.get(f"band{index}_enabled", 0)) >= 0.5 for index in (1, 2, 3)),
                f"reference Apply did not enable any EQ band: {fit_params!r}")
        after_track_meta, after_track_samples = self._listen(
            self.trial_branch, after_revision, signal="track", object_id=self.candidate_track_id,
            label="p4-reference-target-after-fit")
        fit_delta = _difference_rms(before_track_samples, after_track_samples)
        require(fit_delta > 1e-7, f"reference fit produced no target-track render delta: {fit_delta}")
        self._main_unchanged("reference fit apply")
        self.record("reference_import_score_explicit_fit_apply", {
            "reference_clip_id": self.reference_clip.get("id"),
            "candidate_clip_id": self.candidate_clip.get("id"),
            "candidate_track_id": self.candidate_track_id,
            "score": score, "components": candidate_report.get("components", {}),
            "alignment": alignment, "uncertainty": uncertainty, "bands": bands,
            "algorithm_version": algorithm_version, "confidence": confidence,
            "feature_hop_frames": feature_hop_frames,
            "manual_alignment_options": {
                "reference_first_downbeat_frame": 0,
                "reference_beat_range": {
                    "first_beat": 0, "end_beat": 2, "frames_per_beat": 12000,
                },
                "candidate_alignment_adjustment_frames": 960,
            },
            "proposal_only_until_clicked": True,
            "target_track_render_before_rms": before_track_meta["rms"],
            "target_track_render_after_rms": after_track_meta["rms"],
            "fit_difference_rms": fit_delta,
            "revision_before": before_revision, "revision_after": after_revision,
        })
        self._screenshot("p4-reference-fit-applied")
        self._delivery_context_key_checks()

    def _delivery_context_key_checks(self) -> None:
        self._click("dock.delivery")
        self.wait_for("Delivery panel visible for consent-context GUI checks", lambda: (
            item if (item := self._bounds("delivery.panel")).get("visible") is True else None))
        initial_key = str(self._read(
            "delivery.panel", "externalConsentContextKey").get("externalConsentContextKey", ""))
        require(initial_key, "DeliveryPanel did not expose its frozen-source consent context")
        initial_context = json.loads(initial_key)

        self._ensure_visible("delivery.range.frames")
        self._click("delivery.range.frames")
        self._ensure_visible("delivery.startFrame")
        self._replace_text("delivery.startFrame", "1")
        frame_context = json.loads(self._read(
            "delivery.panel", "externalConsentContextKey").get("externalConsentContextKey", "[]"))
        require(frame_context[5] == "1" and frame_context != initial_context,
                "start-frame change did not invalidate/change the exact export-consent context")

        self._ensure_visible("delivery.export.exportMidi")
        self._click("delivery.export.exportMidi")
        midi_context = json.loads(self._read(
            "delivery.panel", "externalConsentContextKey").get("externalConsentContextKey", "[]"))
        require(midi_context[9] is True and midi_context != frame_context,
                "export selection change did not invalidate/change the exact export-consent context")

        self._ensure_visible("delivery.tail.fixed")
        self._click("delivery.tail.fixed")
        tail_context = json.loads(self._read(
            "delivery.panel", "externalConsentContextKey").get("externalConsentContextKey", "[]"))
        require(tail_context[16] == "fixed" and tail_context != midi_context,
                "tail-mode change did not invalidate/change the exact export-consent context")

        tracks = [track for track in self._project().get("tracks", [])
                  if track.get("kind") in {"instrument", "audio", "bus"}]
        require(len(tracks) > 1, "Delivery consent-context check needs multiple exportable tracks")
        changed_track_id = str(tracks[0].get("id", ""))
        track_selector = "delivery.track." + changed_track_id
        self._ensure_visible(track_selector)
        self._click(track_selector)
        track_context = json.loads(self._read(
            "delivery.panel", "externalConsentContextKey").get("externalConsentContextKey", "[]"))
        require(track_context[14] is False and changed_track_id not in track_context[15] and
                track_context != tail_context,
                "selectedTrackIds change did not invalidate/change the exact export-consent context")
        self.delivery_context_before_project_switch = track_context
        self.record("delivery_frozen_source_consent_context_changes", {
            "context_fields_checked": [
                "startFrame", "exportMidi", "tailMode", "selectedTrackIds",
            ],
            "every_change_changed_context_key": True,
            "selected_tracks_after_click": track_context[15],
        })

    def _faust_workflow(self) -> None:
        if not self.fixtures:
            self._import_fixture_set()
        else:
            self._open_trial_lab()
        track_id = self.faust_track_id
        clip_id = str(self.faust_clip.get("id", ""))
        require(track_id and clip_id, "Faust input track/clip identity is missing")
        self._ensure_visible("trial.faust.track")
        self._click("trial.faust.track")
        self._click("trial.faust.track." + track_id)
        self._ensure_visible("trial.faust.clip")
        self._click("trial.faust.clip")
        self._click("trial.faust.clip." + clip_id)
        self.wait_for("explicit Faust source clip selection", lambda: (
            clip_id if self._read("trial.faust.clip", "value").get("value") == clip_id else None))
        self._ensure_visible("trial.faust.source")
        self._replace_text("trial.faust.source", FAUST_SOURCE, commit=False)
        self.wait_for("visible Faust source editor contains the chosen fixture", lambda: (
            True if FAUST_SOURCE in str(self._read("trial.faust.source", "text").get("text", "")) else None))
        before = self._project()
        before_digest = _digest(before)
        self.faust_run_count = self._run_count()
        run_button = self._bounds("trial.faust.run")
        require(run_button.get("enabled") is False,
                "Faust Run enabled before this-run explicit authorization was checked")
        try:
            self._ensure_visible("trial.faust.authorize")
        except Exception:
            screenshot = None
            try:
                screenshot = self.capture("p4-faust-authorize-scroll-failure")
            except Exception:
                pass
            try:
                tree = self._tree()
                path = _tree_path(tree, "trial.faust.authorize") or []
                flickable = next((item for item in reversed(path[:-1])
                                  if "flickable" in str(item.get("type", "")).lower()), None)
                scrollbars = [item for item in _walk(flickable or {})
                              if "scrollbar" in str(item.get("type", "")).lower()]
                self.record("faust_authorize_scroll_diagnostic", {
                    "active_branch": self._current_branch(),
                    "item_bounds": path[-1].get("bounds") if path else None,
                    "item_visible": path[-1].get("visible") if path else None,
                    "flickable_bounds": flickable.get("bounds") if flickable else None,
                    "scrollbars": [{
                        "visible": item.get("visible"),
                        "bounds": item.get("bounds"),
                    } for item in scrollbars[:2]],
                    "screenshot_captured": screenshot is not None,
                    "screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                })
            except Exception as diagnostic_error:
                self.record("faust_authorize_scroll_diagnostic", {
                    "diagnostic_error": type(diagnostic_error).__name__,
                    "screenshot_captured": screenshot is not None,
                    "screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                })
            raise
        self._authorize_faust_run()
        edited_faust_source = FAUST_SOURCE.replace("0.8", "0.81", 1)
        require(edited_faust_source != FAUST_SOURCE,
                "Faust authorization regression fixture did not change the source")
        self._replace_text("trial.faust.source", edited_faust_source, commit=False)
        edited_source_readback = self.wait_for(
            "manual Faust source text reaches the editor",
            lambda: (text if (text := str(
                self._read("trial.faust.source", "text").get("text", ""))) == edited_faust_source
                else None))
        stale_authorization = self._read("trial.faust.authorize", "checked").get("checked")
        stale_run_button = self._bounds("trial.faust.run").get("enabled")
        require(stale_authorization is False and stale_run_button is False,
                "manual Faust source edit did not revoke checked authorization before execution: "
                f"authorized={stale_authorization!r}, run_enabled={stale_run_button!r}, "
                f"visible_text_matches={edited_source_readback == edited_faust_source}")
        self.record("faust_source_edit_revokes_one_time_authorization", {
            "source_text_changed_in_editor": True,
            "authorization_checked_after_edit": stale_authorization,
            "run_button_enabled_after_edit": stale_run_button,
            "changed_source_sha256": hashlib.sha256(
                edited_source_readback.encode("utf-8")).hexdigest(),
        })
        self._replace_text("trial.faust.source", FAUST_SOURCE, commit=False)
        self.wait_for("restored Faust source remains unauthorized", lambda: (
            True if self._read("trial.faust.authorize", "checked").get("checked") is False and
            str(self._read("trial.faust.source", "text").get("text", "")) == FAUST_SOURCE
            else None))
        self._authorize_faust_run()
        self._click("trial.open")
        self.wait_for("leaving TrialLab clears one-time Faust authorization", lambda: (
            True if self._bounds("trial.faust.authorize").get("visible") is False else None))
        self._click("trial.open")
        self._ensure_visible("trial.faust.authorize")
        self.wait_for("returning to TrialLab does not restore old Faust authorization", lambda: (
            True if self._read("trial.faust.authorize", "checked").get("checked") is False and
            str(self._read("trial.faust.source", "text").get("text", "")) == FAUST_SOURCE
            else None))
        self._authorize_faust_run()
        self._run_faust_user_action(timeout=150)
        expected_source_digest = hashlib.sha256(FAUST_SOURCE.encode("utf-8")).hexdigest()[:16]
        verified_source_readback = str(
            self._read("trial.faust.verified.readback", "text").get("text", ""))
        require(expected_source_digest in verified_source_readback,
                "verified Faust digest does not match the exact text visible in the source editor")
        require(_digest(self._project()) == before_digest,
                "Faust verification changed project content before explicit Print")
        cancelled_run_count = self._discard_prepared_faust_result(before_digest)
        self._authorize_faust_run()
        self._run_faust_user_action(timeout=150)
        fresh_run_count = self._run_count()
        require(fresh_run_count > cancelled_run_count,
                "fresh Faust trial after cancellation did not start a new worker run")
        require(_digest(self._project()) == before_digest,
                "fresh Faust trial changed project content before explicit Print")
        self.record("faust_fresh_trial_after_discard", {
            "run_count_after_discard": cancelled_run_count,
            "run_count_after_fresh_trial": fresh_run_count,
            "fresh_authorization_required": True,
            "project_unchanged_before_print": True,
        })
        self._verify_faust_controls()
        gain_slider = "trial.faust.parameter:gain"
        self._ensure_visible(gain_slider)
        slider = self._read(gain_slider, "value", "from", "to", "stepSize", "width", "height")
        start_value = float(slider.get("value", -1))
        lower, upper = float(slider.get("from", 0)), float(slider.get("to", 0))
        require(abs(start_value - 0.8) < 1e-6 and lower == 0.0 and upper == 2.0,
                f"verified Faust control has unexpected value/range: {slider!r}")
        width, height = float(slider.get("width", 0)), float(slider.get("height", 0))
        drag_result = self.dbg("drag", **{
            "from": {"objectName": gain_slider, "x": width * (0.8 / 2.0), "y": height / 2},
            "to": {"objectName": gain_slider, "x": width * (1.2 / 2.0), "y": height / 2},
            "steps": 8,
        })
        require(drag_result.get("sent") == "drag", "DebugBridge did not send the real Slider drag")
        def gain_changed() -> float | None:
            values = self._read(gain_slider, "value")
            actual = float(values.get("value", 0)) if values else 0.0
            return actual if abs(actual - 1.2) < 0.015 else None
        adjustment_input = "pointer_drag"
        key_steps = 0
        step_size = float(slider.get("stepSize", 0.01))
        try:
            changed_value = float(self.wait_for(
                "real drag updates verified Faust gain control", gain_changed, timeout=2))
        except TimeoutError:
            current_value = float(self._read(gain_slider, "value").get("value", start_value))
            require(step_size > 0, "verified Faust control omitted its writable step size")
            direction = "Right" if current_value < 1.2 else "Left"
            key_steps = round(abs(1.2 - current_value) / step_size)
            require(0 < key_steps <= 100,
                    f"verified Faust keyboard adjustment exceeded a bounded step count: {key_steps}")
            for _ in range(key_steps):
                key_result = self.dbg("key", objectName=gain_slider, key=direction)
                require(key_result.get("sent") == "key",
                        "DebugBridge did not send the real Faust Slider arrow key")
            adjustment_input = "visible slider arrow keys"
            try:
                changed_value = float(self.wait_for(
                    "visible Faust Slider arrow keys update verified parameter",
                    gain_changed, timeout=5))
            except TimeoutError:
                after_state = self._read(gain_slider, "value")
                screenshot = None
                try:
                    screenshot = self.capture("p4-faust-slider-key-failure")
                except Exception:
                    pass
                try:
                    tree = self._tree()
                    path = _tree_path(tree, gain_slider) or []
                    slider_node = path[-1] if path else {}
                    small_children = []
                    for node in _walk(slider_node):
                        if node is slider_node or node.get("visible") is not True:
                            continue
                        item_bounds = node.get("bounds", {})
                        item_width = float(item_bounds.get("width", 0))
                        item_height = float(item_bounds.get("height", 0))
                        if 6 <= item_width <= 100 and 6 <= item_height <= 100:
                            small_children.append({
                                "type": node.get("type"), "bounds": item_bounds,
                            })
                    self.record("faust_slider_adjustment_diagnostic", {
                        "branch": self.trial_branch,
                        "value_before": start_value,
                        "value_after_pointer_drag": current_value,
                        "value_after_keyboard": after_state.get("value"),
                        "step_size": step_size,
                        "keyboard_direction": direction,
                        "keyboard_steps": key_steps,
                        "drag_event_sent": drag_result.get("sent") == "drag",
                        "slider_bounds": slider_node.get("bounds") if slider_node else None,
                        "small_visible_child_geometry": small_children[:4],
                        "status": str(self._read("trial.faust.status", "text").get("text", ""))[:180],
                        "screenshot_captured": screenshot is not None,
                        "screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                    })
                except Exception as diagnostic_error:
                    self.record("faust_slider_adjustment_diagnostic", {
                        "diagnostic_error": type(diagnostic_error).__name__,
                        "value_after_keyboard": after_state.get("value"),
                        "step_size": step_size,
                        "keyboard_steps": key_steps,
                        "screenshot_captured": screenshot is not None,
                        "screenshot_bytes": screenshot.get("bytes") if screenshot else None,
                    })
                raise
        self.record("verified_faust_control_real_ui_adjustment", {
            "branch": self.trial_branch,
            "input_method": adjustment_input,
            "mouse_drag_sent": drag_result.get("sent") == "drag",
            "keyboard_steps": key_steps,
            "value_before": start_value,
            "value_after": changed_value,
            "step_size": step_size,
        })
        self._ensure_visible("trial.faust.authorize")
        self._authorize_faust_run()
        self._run_faust_user_action(timeout=150)
        self._verify_faust_controls(expected_gain=changed_value, expected_crossfeed=0.15)
        crossfeed_value = float(self._read("trial.faust.parameter:crossfeed", "value").get("value", -1))
        require(abs(crossfeed_value - 0.15) < 0.015,
                f"verified crossfeed control differs from the Faust source default: {crossfeed_value}")
        self._ensure_visible("trial.faust.parameter:gain")
        self._screenshot("p4-faust-verified-controls")
        self._ensure_visible("trial.faust.print")
        print_bounds = self._bounds("trial.faust.print")
        require(print_bounds.get("enabled") is True,
                "managed Faust Print enabled without current verified, unedited controls")
        revision_before_print = self._revision()
        project_before_print = self._project()
        require(_digest(project_before_print) == before_digest,
                "project changed before explicit Faust Print")
        input_render_meta, input_render_samples = self._listen(
            self.trial_branch, revision_before_print, signal="track", object_id=track_id,
            label="p4-faust-input-before-managed-print",
            duration_seconds=FAUST_FRAMES / SAMPLE_RATE)
        require(input_render_meta["frames"] == FAUST_FRAMES and input_render_meta["rms"] > 0,
                f"Faust source track did not render the full audible {FAUST_FRAMES}-frame input: "
                f"{input_render_meta!r}")
        self._click("trial.faust.print")
        print_revision = self._wait_revision_change(self.trial_branch, revision_before_print,
                                                    "explicit verified Faust managed Print", timeout=90)
        printed_project = self._project()
        printed_clip = next((item for item in printed_project.get("clips", [])
                             if item.get("id") == clip_id), None)
        require(printed_clip is not None and printed_clip.get("asset_id"),
                "Faust Print did not produce a managed replacement clip")
        raw_recipe = printed_clip.get("trial_faust")
        recipe = json.loads(raw_recipe) if isinstance(raw_recipe, str) else raw_recipe
        require(isinstance(recipe, dict) and recipe.get("state_roundtrip_verified") is True,
                f"managed print is missing its verified inert recipe: {recipe!r}")
        printed_asset = next((item for item in printed_project.get("assets", [])
                              if item.get("id") == printed_clip.get("asset_id")), None)
        require(printed_asset is not None and int(printed_asset.get("sample_rate", 0)) == SAMPLE_RATE and
                int(printed_asset.get("frames", 0)) == FAUST_FRAMES and
                int(printed_asset.get("channels", 0)) == 2 and
                str(printed_asset.get("content_hash", "")).lower() ==
                str(recipe.get("frozen_asset_sha256", "")).lower(),
                f"Faust Print asset is not project-managed stereo {FAUST_FRAMES}-frame media: {printed_asset!r}")
        require(str(recipe.get("source_sha256", "")).lower() == hashlib.sha256(
            FAUST_SOURCE.encode("utf-8")).hexdigest(),
            "managed Faust recipe does not identify the explicitly supplied source")
        printed_render_meta, printed_render_samples = self._listen(
            self.trial_branch, print_revision, signal="track", object_id=track_id,
            label="p4-faust-printed-track-full-two-seconds",
            duration_seconds=FAUST_FRAMES / SAMPLE_RATE)
        require(printed_render_meta["frames"] == FAUST_FRAMES and printed_render_meta["rms"] > 0,
                f"managed Faust output is not an audible full-length {FAUST_FRAMES}-frame render: "
                f"{printed_render_meta!r}")
        input_to_print_delta = _difference_rms(input_render_samples, printed_render_samples)
        require(input_to_print_delta > 1e-3,
                f"verified gain/crossfeed print did not change the Faust source PCM: {input_to_print_delta}")
        self.faust_gain_value = float(changed_value)
        self.faust_crossfeed_value = float(crossfeed_value)
        self.faust_input_render_meta = input_render_meta
        self.faust_print_render_meta = printed_render_meta
        self.faust_input_to_print_delta_rms = float(input_to_print_delta)
        self._main_unchanged("managed Faust Print")
        self.record("explicit_opt_in_verified_faust_controls_and_managed_print", {
            "branch": self.trial_branch, "track_id": track_id, "clip_id": clip_id,
            "source_sha256": recipe.get("source_sha256"),
            "state_roundtrip_verified": recipe.get("state_roundtrip_verified"),
            "faust_version": recipe.get("faust_version"), "dependency_hash": recipe.get("dependency_hash"),
            "verified_controls": ["gain", "crossfeed"], "gain_after_real_drag": changed_value,
            "crossfeed_value": crossfeed_value,
            "input_frames": input_render_meta["frames"], "input_rms": input_render_meta["rms"],
            "printed_frames": printed_render_meta["frames"], "printed_rms": printed_render_meta["rms"],
            "input_to_print_delta_rms": input_to_print_delta,
            "asset_id": printed_asset.get("id"), "asset_hash": printed_asset.get("content_hash"),
            "frames": printed_asset.get("frames"), "sample_rate": printed_asset.get("sample_rate"),
            "revision": print_revision,
        })

    def _discard_prepared_faust_result(self, expected_project_digest: str) -> int:
        self._ensure_visible("trial.cancel")
        verified = self._bounds("trial.faust.verified.parameters")
        print_button = self._bounds("trial.faust.print")
        cancel_button = self._bounds("trial.cancel")
        require(verified.get("visible") is True and print_button.get("enabled") is True and
                cancel_button.get("visible") is True and cancel_button.get("enabled") is True,
                "verified Faust result is not available for a real pre-print discard")
        run_count = self._run_count()
        revision = self._revision()
        click = self._click("trial.cancel")
        require(click.get("sent") == "click",
                f"DebugBridge did not send the real discard-result click: {click!r}")

        def discarded() -> dict[str, Any] | None:
            status = str(self._read("trial.faust.status", "text").get("text", ""))
            cancel = self._bounds("trial.cancel")
            parameters = self._bounds("trial.faust.verified.parameters")
            print_control = self._bounds("trial.faust.print")
            authorization = self._read("trial.faust.authorize", "checked").get("checked")
            run = self._bounds("trial.faust.run")
            current_run_count = self._run_count()
            if (cancel.get("visible") is False and parameters.get("visible") is False and
                    print_control.get("enabled") is False and authorization is False and
                    run.get("enabled") is False and "已取消" in status and
                    current_run_count == run_count):
                return {
                    "status": status,
                    "cancel_visible": cancel.get("visible"),
                    "verified_parameters_visible": parameters.get("visible"),
                    "print_enabled": print_control.get("enabled"),
                    "authorization_checked": authorization,
                    "run_enabled": run.get("enabled"),
                    "run_count": current_run_count,
                }
            return None

        state = self.wait_for(
            "discarding prepared Faust result removes stale controls and consumed authority",
            discarded)
        after_project = self._project()
        after_revision = self._revision()
        require(_digest(after_project) == expected_project_digest,
                "discarding a prepared Faust result changed trial-branch project content")
        require(after_revision == revision,
                "discarding a prepared Faust result created a trial-branch revision")
        self.record("faust_prepared_result_discarded_before_print", {
            "click_sent": True,
            "project_content_unchanged": True,
            "revision_unchanged": True,
            "stale_commit_unavailable": state["print_enabled"] is False,
            **state,
        })
        return run_count

    def _authorize_faust_run(self) -> None:
        name = "trial.faust.authorize"
        bounds = self._bounds(name)
        require(bounds.get("visible") is True and bounds.get("enabled") is True,
                "explicit Faust authorization checkbox is not visible/enabled")
        width = float(bounds.get("width", 0))
        height = float(bounds.get("height", 0))
        require(width > 2 and height > 2, "Faust authorization checkbox has no clickable area")
        press = self.dbg("key", objectName=name, key="Space")
        checked = self._read(name, "checked").get("checked")
        if checked is not True:
            screenshot = None
            try:
                screenshot = self.capture("p4-faust-opt-in-key-failure")
            except Exception:
                pass
            self.record("faust_opt_in_checkbox_diagnostic", {
                "visible": bounds.get("visible") is True,
                "enabled": bounds.get("enabled") is True,
                "key": "Space",
                "qt_test_key_sent": press.get("sent") == "key",
                "checked_after_key": checked,
                "screenshot_captured": screenshot is not None,
                "screenshot_bytes": screenshot.get("bytes") if screenshot else None,
            })
        require(checked is True, "explicit Faust opt-in checkbox did not record the user choice")
        self.record("faust_explicit_ui_opt_in", {
            "branch": self.trial_branch,
            "checkbox_visible": True,
            "explicit_space_press_by_real_qttest": press.get("sent") == "key",
            "checked_after_key": True,
        })

    def _run_count(self) -> int:
        text = str(self._read("trial.faust.run-count", "text").get("text", ""))
        match = re.search(r"(\d+)", text)
        require(match is not None, f"Faust worker run-count readback missing: {text!r}")
        return int(match.group(1))

    def _run_faust_user_action(self, *, timeout: float) -> None:
        self._ensure_visible("trial.faust.run")
        run_count_before = self._run_count()
        click_result = self._click("trial.faust.run")
        self.record("faust_run_button_visible_user_click", {
            "click_sent": click_result.get("sent") == "click",
            "run_count_before": run_count_before,
            "authorization_checked": self._read("trial.faust.authorize", "checked").get("checked") is True,
        })

        def worker_started() -> dict[str, Any] | None:
            count = self._run_count()
            status = str(self._read("trial.faust.status", "text").get("text", ""))
            if count > run_count_before:
                return {"run_count": count, "status": status}
            if any(token in status for token in ("失败", "未通过", "超时", "超过资源")):
                return {"run_count": count, "status": status, "failure": True}
            return None

        try:
            start_state = self.wait_for("visible Faust Run click reached the isolated worker",
                                        worker_started, timeout=20)
        except TimeoutError:
            self._record_faust_run_diagnostic(
                "faust_worker_not_started_after_visible_click", run_count_before, click_result)
            raise
        if start_state.get("failure") is True:
            self._record_faust_run_diagnostic(
                "faust_worker_rejected_visible_click", run_count_before, click_result)
            raise AssertionError(f"Faust UI run failed before worker start: {start_state['status']}")
        self.record("faust_worker_started_after_visible_click", start_state)
        self._wait_faust_verified(timeout=timeout, run_count_before=run_count_before,
                                  click_result=click_result)

    def _record_faust_run_diagnostic(self, label: str, run_count_before: int,
                                     click_result: dict[str, Any] | None = None) -> None:
        try:
            status = str(self._read("trial.faust.status", "text").get("text", ""))
        except Exception as error:
            status = f"unavailable:{type(error).__name__}"
        try:
            run_count = self._run_count()
        except Exception:
            run_count = None
        try:
            readback = str(self._read("trial.faust.verified.readback", "text").get("text", ""))
        except Exception:
            readback = ""
        try:
            authorization = self._read("trial.faust.authorize", "checked").get("checked")
        except Exception:
            authorization = None
        diagnostic: dict[str, Any] = {
            "run_count_before_click": run_count_before,
            "run_count_at_diagnostic": run_count,
            "status": status,
            "authorization_checked": authorization,
            "run_button": self._safe_bounds("trial.faust.run"),
            "cancel_button": self._safe_bounds("trial.cancel"),
            "verified_controls": self._safe_bounds("trial.faust.verified.parameters"),
            "verified_readback": readback,
            "click": click_result,
        }
        try:
            screenshot = self.capture("p4-faust-run-diagnostic")
            diagnostic["screenshot"] = {
                "file": screenshot.get("file"), "bytes": screenshot.get("bytes"),
                "width": screenshot.get("width"), "height": screenshot.get("height"),
            }
        except Exception as error:
            diagnostic["screenshot_error"] = type(error).__name__
        self.record(label, diagnostic)

    def _wait_faust_verified(self, *, timeout: float, run_count_before: int,
                             click_result: dict[str, Any]) -> None:
        self._ensure_visible("trial.faust.verified.parameters")

        def verified_or_failed() -> dict[str, Any] | None:
            values = self._safe_bounds("trial.faust.verified.parameters")
            try:
                readback = str(self._read("trial.faust.verified.readback", "text").get("text", ""))
            except Exception:
                readback = ""
            if values and values.get("visible") is True and "状态往返已验证" in readback:
                return {"verified": True, "readback": readback}
            status_text = str(self._read("trial.faust.status", "text").get("text", ""))
            if any(token in status_text for token in ("失败", "未通过", "超时", "超过资源")):
                return {"failure": status_text}
            return None

        try:
            result = self.wait_for("Faust isolated run verified state round-trip and controls",
                                   verified_or_failed, timeout=timeout)
        except TimeoutError:
            self._record_faust_run_diagnostic(
                "faust_verification_timeout", run_count_before, click_result)
            raise
        if result.get("failure"):
            self._record_faust_run_diagnostic(
                "faust_verification_failed", run_count_before, click_result)
            raise AssertionError(f"Faust isolated run failed: {result['failure']!r}")
        status = str(self._read("trial.faust.status", "text").get("text", ""))
        require("未通过" not in status and "失败" not in status,
                f"Faust run status is not successful: {status!r}")

    def _verify_faust_controls(self, *, expected_gain: float | None = None,
                               expected_crossfeed: float | None = None) -> None:
        tree = self._tree()
        names = {str(node.get("objectName", "")) for node in _walk(tree)}
        require("trial.faust.parameter:gain" in names and "trial.faust.parameter:crossfeed" in names,
                "verified Faust report did not expose both source-declared controls")
        gain = self._read("trial.faust.parameter:gain", "from", "to", "stepSize", "value")
        crossfeed = self._read("trial.faust.parameter:crossfeed", "from", "to", "stepSize", "value")
        require(float(gain.get("from", -1)) == 0.0 and float(gain.get("to", -1)) == 2.0 and
                abs(float(gain.get("stepSize", 0)) - 0.01) < 1e-9,
                f"gain control does not match Faust's verified description: {gain!r}")
        require(float(crossfeed.get("from", -1)) == 0.0 and float(crossfeed.get("to", -1)) == 0.5 and
                abs(float(crossfeed.get("stepSize", 0)) - 0.01) < 1e-9,
                f"crossfeed control does not match Faust's verified description: {crossfeed!r}")
        if expected_gain is not None:
            require(abs(float(gain.get("value", 0)) - expected_gain) < 0.015,
                    f"revalidated Faust control value differs from the visible gesture: {gain!r}")

        if expected_crossfeed is not None:
            require(abs(float(crossfeed.get("value", 0)) - expected_crossfeed) < 0.015,
                    f"revalidated Faust crossfeed differs from the source value: {crossfeed!r}")

    def _save_and_reopen_private_copy(self) -> None:
        require(self.client is not None, "reopen validation requires the existing private Gateway client")
        documents = self.private / "home" / "Documents"
        copy_path = documents / ("p4-studio-reopen-" + self.run_id.replace("T", "-").replace("Z", "") + ".divisi")
        require(not copy_path.exists(), f"refusing to overwrite a previous private project copy: {copy_path}")
        original_path = (self.private / "xdg" / "data" / "Divisi" / "Divisi" /
                         "Projects" / "Example.divisi").resolve()
        require(original_path.exists() and original_path != copy_path.resolve(),
                f"private original demo project path is missing or aliases the Save As copy: {original_path}")
        self._click("project.menu")
        self._click("project.saveAs")
        self.wait_for("Save As path input", lambda: (
            item if (item := self._bounds("source.path")).get("visible") is True else None))
        self._replace_text("source.path", str(copy_path), commit=False)
        self._click("source.submit")
        def copy_ready() -> dict[str, Any] | None:
            project = self.stats().get("project", {})
            branch = str(project.get("branchName", ""))
            if copy_path.exists() and project.get("loading") is False and branch:
                return {"branch": branch}
            return None
        copy_state = self.wait_for(
            "private Save As copy is loaded before scoped Gateway reconnection",
            copy_ready, timeout=90)
        self.record("private_save_as_copy_ready_for_scoped_readback", {
            "copy_exists": copy_path.exists(),
            "loading": False,
            "active_branch": copy_state["branch"],
        })
        self._open_access_scope_form()
        if self._read("access.state", "text").get("text") != "已开启":
            self._click("access.start")
            self.wait_for("trusted Gateway restarted on the private copy", lambda: (
                True if self._read("access.state", "text").get("text") == "已开启" else None),
                timeout=30)
        self._grant_trial_readback(record_name="saved_copy_scoped_sdk_readback")
        def saved_as() -> bool:
            summary = self._summary(self.trial_branch)
            return bool(copy_path.exists() and summary.get("id"))
        self.wait_for("single private Save As copy is current", saved_as, timeout=90)
        saved_summary = self._summary(self.trial_branch)
        self.record("private_save_as_scoped_sdk_readback", {
            "copy_exists": copy_path.exists(),
            "project_id": saved_summary.get("id"),
            "source_project_identity_preserved": saved_summary.get("id") == self.original_project_id,
            "trial_branch": self.trial_branch,
            "revision": saved_summary.get("revision"),
        })
        self.snapshot_path = copy_path
        copied_main = self._project("main")
        require(_content_digest(copied_main) == self.main_content_digest,
                "private Save As copy changed the protected main branch content")
        branches = self.client.branches().get("branches", [])
        names = {str(row.get("name", "")) for row in branches if isinstance(row, dict)}
        require("main" in names and self.trial_branch in names,
                f"private saved copy did not retain both protected main and trial branches: {names!r}")
        if self._current_branch() != self.trial_branch:
            self._click("sidebar.collaboration")
            self._click("branch.refresh")
            self._click("branch.switch:" + self.trial_branch)
            self.wait_for("Save As copy retains trial as the current branch",
                          lambda: self._current_branch() == self.trial_branch, timeout=45)
            if self._read("sidebar.collaboration", "checked").get("checked") is True:
                self._click("sidebar.collaboration")
        self._open_trial_lab()
        recipe_clip = next((item for item in self._project(self.trial_branch).get("clips", [])
                            if item.get("id") == str(self.faust_clip.get("id", ""))), None)
        require(recipe_clip is not None and recipe_clip.get("asset_id"),
                "private Save As copy lost its managed Faust print clip")
        recipe_track = str(recipe_clip.get("track_id", ""))
        def select_recipe_clip() -> None:
            self._ensure_visible("trial.faust.track")
            self._click("trial.faust.track")
            self._click("trial.faust.track." + recipe_track)
            self._ensure_visible("trial.faust.clip")
            self._click("trial.faust.clip")
            self._click("trial.faust.clip." + str(recipe_clip.get("id", "")))
        select_recipe_clip()
        self._ensure_visible("trial.recipe.recover")
        self._click("trial.recipe.recover")
        preopen_recipe_status = self.wait_for(
            "explicit pre-open read of inert recipe",
            lambda: (text if (text := str(self._read("trial.recipe.status", "text").get("text", ""))) and
                     "未执行" in text else None), timeout=20)
        before_count = self._run_count()
        require(before_count == self.faust_run_count + 3,
                f"unexpected explicit Faust worker count before reopen: {before_count} vs {self.faust_run_count}")
        current_revision = self._revision(self.trial_branch)
        before_reopen_meta, before_reopen_samples = self._listen(
            self.trial_branch, current_revision, signal="track", object_id=self.faust_track_id,
            label="p4-faust-print-track-before-private-reopen",
            duration_seconds=FAUST_FRAMES / SAMPLE_RATE)
        require(before_reopen_meta["frames"] == FAUST_FRAMES and before_reopen_meta["rms"] > 0,
                f"pre-reopen Faust track is not full-length audible output: {before_reopen_meta!r}")
        # Save once, leave the Save-As root through the isolated demo root, then reopen the single copy.
        self._click("project.menu")
        self._click("project.save")

        def open_path_dialog(label: str) -> None:
            self._click("project.menu")
            self._click("project.open")
            self.wait_for(label, lambda: (
                item if (item := self._bounds("source.path")).get("visible") is True and
                item.get("enabled") is True else None), timeout=20)

        def path_from_dialog() -> Path:
            text = str(self._read("source.path", "text").get("text", "")).strip()
            require(text, "visible Studio Open path field did not expose its current project path")
            return Path(text).expanduser().resolve()

        def wait_project_loaded(label: str) -> dict[str, Any]:
            return self.wait_for(label, lambda: (
                state if (state := self.stats().get("project", {})).get("loading") is False and
                str(state.get("branchName", "")) else None), timeout=90)

        open_path_dialog("private Save-As session path before opening the isolated original")
        save_as_session_path = path_from_dialog()
        require(save_as_session_path in {original_path, copy_path.resolve()},
                f"Save As left Studio on an unexpected private project root: {save_as_session_path}")
        self.record("private_save_as_session_path_before_open", {
            "current_path": str(save_as_session_path),
            "original_path": str(original_path),
            "copy_path": str(copy_path.resolve()),
        })
        self._replace_text("source.path", str(original_path), commit=False)
        self._click("source.submit")
        wait_project_loaded("isolated original project loaded through visible Studio Open")
        self._click("dock.analysis")
        self._click("dock.delivery")
        self.wait_for("DeliveryPanel reopens after project epoch change", lambda: (
            item if (item := self._bounds("delivery.panel")).get("visible") is True else None))
        switched_context_key = str(self._read(
            "delivery.panel", "externalConsentContextKey").get("externalConsentContextKey", ""))
        switched_context = json.loads(switched_context_key)
        previous_context = getattr(self, "delivery_context_before_project_switch", [])
        previous_project_context = previous_context[0] if previous_context else None
        require(switched_context[0] != previous_project_context and
                switched_context[5] == "0" and switched_context[9] is False and
                switched_context[14] is True and switched_context[15] == [] and
                switched_context[16] == "none" and
                self._read("delivery.panel", "externalFrozenConsent").get("externalFrozenConsent") is False,
                "project epoch did not clear DeliveryPanel export/consent state")
        self.record("delivery_project_epoch_clears_consent_context", {
            "context_key_changed": switched_context[0] != previous_project_context,
            "start_frame_reset": switched_context[5],
            "midi_reset": switched_context[9],
            "all_tracks_selected": switched_context[14],
            "tail_mode": switched_context[16],
            "frozen_consent": False,
        })
        self._click("dock.analysis")
        if self._read("trial.open", "checked").get("checked") is not True:
            self._click("trial.open")
        self.wait_for(
            "project switch clears TrialLab source, clip/track targets, and authorization",
            lambda: (True if
                str(self._read("trial.faust.source", "text").get("text", "")) == "" and
                self._read("trial.faust.authorize", "checked").get("checked") is False and
                self._read("trial.faust.track", "value").get("value") == "" and
                self._read("trial.faust.clip", "value").get("value") == "" and
                self._read("trial.apply.track", "value").get("value") == ""
                else None), timeout=30)
        self.record("project_switch_clears_trial_sensitive_state", {
            "source_cleared": True,
            "faust_track_cleared": True,
            "faust_clip_cleared": True,
            "reference_target_track_cleared": True,
            "authorization_unchecked": True,
        })
        if save_as_session_path != original_path:
            self.wait_for("distinct original-root Open clears the prior inert recipe",
                          lambda: (item if (item := self._bounds("trial.recipe.status")).get("visible") is False
                                   else None), timeout=60)
        run_count_after_original_open = self._run_count()
        require(run_count_after_original_open == before_count,
                f"opening the isolated original unexpectedly launched Faust: {before_count} → "
                f"{run_count_after_original_open}")

        open_path_dialog("verify isolated original path before reopening the saved copy")
        opened_original_path = path_from_dialog()
        require(opened_original_path == original_path,
                f"visible Studio Open path did not switch to isolated original: {opened_original_path}")
        self.record("private_original_project_opened_before_saved_copy", {
            "current_path_before_original_open": str(save_as_session_path),
            "opened_original_path": str(opened_original_path),
            "context_changed": save_as_session_path != original_path,
            "run_count_before_open": before_count,
            "run_count_after_open": run_count_after_original_open,
        })
        self._replace_text("source.path", str(copy_path), commit=False)
        self._click("source.submit")
        wait_project_loaded("single Save-As copy loaded after switching through the isolated original")
        self._click("dock.analysis")
        if self._read("trial.open", "checked").get("checked") is not True:
            self._click("trial.open")
        self.wait_for("distinct saved-copy Open clears any prior inert recipe state",
                      lambda: (item if (item := self._bounds("trial.recipe.status")).get("visible") is False
                               else None), timeout=60)
        after_count = self._run_count()
        require(after_count == before_count,
                f"opening the saved project launched Faust: worker run count {before_count} → {after_count}")
        self.wait_for("saved copy loaded through Studio UI", lambda: (
            state if (state := self.stats().get("project", {})).get("loading") is False and
            self._current_branch() else None), timeout=90)
        # A project-root change may stop Access; reacquire its scoped grant before refreshing Collaboration.
        self._open_access_scope_form()
        if self._read("access.state", "text").get("text") != "已开启":
            self._click("access.start")
            self.wait_for("trusted Gateway restarted after reopening the private copy", lambda: (
                True if self._read("access.state", "text").get("text") == "已开启" else None),
                timeout=30)
        self._grant_trial_readback(record_name="reopened_copy_scoped_sdk_readback")
        if self.modular_device_id:
            expected_device_id = getattr(self, "expected_modular_device_id", None)
            expected_graph = getattr(self, "expected_modular_graph", None)
            expected_revision = getattr(self, "expected_modular_revision", None)
            require(expected_device_id == self.modular_device_id,
                    f"modular Redo expectation has wrong device ID: "
                    f"{expected_device_id!r} != {self.modular_device_id!r}")
            require(isinstance(expected_graph, dict),
                    "all-slice modular Redo expectation was not captured before SaveAs")
            reopened_project = self._project(self.trial_branch)
            reopened_device = _project_device(reopened_project, expected_device_id)
            require(reopened_device is not None,
                    f"reopened SaveAs copy lost redone modular device {expected_device_id}")
            reopened_graph = _modular_patch(reopened_device)
            require(reopened_graph == expected_graph,
                    f"SaveAs/reopen changed the post-Redo modular graph: "
                    f"{_digest(expected_graph)} != {_digest(reopened_graph)}")
            self.record("saveas_reopen_redone_modular_graph_matches", {
                "device_id": expected_device_id,
                "expected_graph_sha256": _digest(expected_graph),
                "reopened_graph_sha256": _digest(reopened_graph),
                "graph_equal": True,
                "expected_redo_revision_informational": expected_revision,
                "reopened_trial_revision": self._revision(self.trial_branch),
            })
        self._click("dock.analysis")
        if self._read("sidebar.collaboration", "checked").get("checked") is not True:
            self._click("sidebar.collaboration")
        self._click("branch.refresh")
        current_branch = self._current_branch()
        if current_branch != self.trial_branch:
            self.wait_for("reopened trial branch switch is visible", lambda: (
                item if (item := self._bounds("branch.switch:" + self.trial_branch)).get("visible") is True and
                item.get("enabled") is True else None), timeout=30)
            self._click("branch.switch:" + self.trial_branch)
            self.wait_for("reopened UI returned to the explicit trial branch",
                          lambda: self._current_branch() == self.trial_branch, timeout=45)
        main_switch = self.wait_for("reopened branch list retains protected main", lambda: (
            item if (item := self._bounds("branch.switch:main")).get("visible") is True and
            item.get("enabled") is True else None), timeout=30)
        reopened_branches = self.client.branches().get("branches", [])
        reopened_names = {str(row.get("name", "")) for row in reopened_branches if isinstance(row, dict)}
        require("main" in reopened_names and self.trial_branch in reopened_names,
                f"reopened project lost main/trial branch: {reopened_names!r}")
        require(self._current_branch() == self.trial_branch,
                "reopen path changed the current branch away from the trial")
        if self._read("sidebar.collaboration", "checked").get("checked") is True:
            self._click("sidebar.collaboration")
        self._open_trial_lab()
        reopened_head = self._revision(self.trial_branch)
        reopened_identity = self.wait_for("reopened TrialLab context identifies trial branch", lambda: (
            value if self.trial_branch in str((value := self._read("trial.identity", "text")).get("text", ""))
            else None))
        self.record("reopened_triallab_context", {
            "visible_branch_identity": reopened_identity.get("text"),
            "scoped_sdk_branch_head": reopened_head,
        })
        require(self._bounds("trial.faust.verified.parameters").get("visible") is False,
                "reopened project automatically compiled or exposed a verified Faust result")
        recipe_clip = next((item for item in self._project(self.trial_branch).get("clips", [])
                            if item.get("id") == str(self.faust_clip.get("id", ""))), None)
        require(recipe_clip is not None and recipe_clip.get("asset_id"),
                "saved/reopened managed Faust print clip is missing")
        recipe_track = str(recipe_clip.get("track_id", ""))
        select_recipe_clip()
        self._ensure_visible("trial.recipe.recover")
        self._click("trial.recipe.recover")
        self.wait_for("inert Faust recipe readback is explicitly marked not executed", lambda: (
            text if (text := str(self._read("trial.recipe.status", "text").get("text", ""))) and
            "未执行" in text else None), timeout=20)
        require(self._bounds("trial.faust.verified.parameters").get("visible") is False,
                "reading an inert recipe unexpectedly compiled it")
        require(self._run_count() == before_count,
                "reading an inert recipe unexpectedly launched another Faust worker")
        count_before_recipe_load = self._run_count()
        self._ensure_visible("trial.recipe.load")
        self._click("trial.recipe.load")
        loaded_recipe_source = self.wait_for(
            "loading inert recipe synchronizes visible Faust source text",
            lambda: (text if (text := str(
                self._read("trial.faust.source", "text").get("text", ""))) == FAUST_SOURCE else None))
        require(self._read("trial.faust.authorize", "checked").get("checked") is False and
                self._run_count() == count_before_recipe_load,
                "loading a recipe did not clear authorization or unexpectedly executed Faust")
        self.record("inert_recipe_load_updates_visible_editor_without_execution", {
            "source_sha256": hashlib.sha256(loaded_recipe_source.encode("utf-8")).hexdigest(),
            "authorization_unchecked": True,
            "faust_run_count_unchanged": True,
        })
        reopened_revision = self._revision(self.trial_branch)
        reopened_meta, reopened_samples = self._listen(
            self.trial_branch, reopened_revision, signal="track", object_id=self.faust_track_id,
            label="p4-faust-print-track-after-private-reopen",
            duration_seconds=FAUST_FRAMES / SAMPLE_RATE)
        require(reopened_meta["frames"] == FAUST_FRAMES and reopened_meta["rms"] > 0,
                f"reopened Faust track is not full-length audible output: {reopened_meta!r}")
        reopen_delta = _difference_rms(before_reopen_samples, reopened_samples)
        require(reopen_delta < 1e-7,
                f"reopened target track render differs from saved applied state: {reopen_delta}")
        main_after = self._project("main")
        require(_content_digest(main_after) == self.main_content_digest,
                "protected main branch content changed in the saved/reopened copy")
        self.record("save_open_original_then_copy_inert_recipe_and_sound", {
            "private_copy": str(copy_path.resolve()), "original_path": str(original_path),
            "original_context_changed": save_as_session_path != original_path,
            "trial_branch": self.trial_branch,
            "main_content_sha256": _content_digest(main_after),
            "main_switch_visible_after_open": main_switch.get("visible") is True,
            "run_count_before_reopen": before_count,
            "run_count_after_original_open": run_count_after_original_open,
            "run_count_after_reopen": after_count,
            "run_count_after_inert_recipe_read": self._run_count(),
            "inert_recipe_status_before_open": preopen_recipe_status,
            "inert_recipe_status": self._read("trial.recipe.status", "text").get("text"),
            "faust_verified_controls_hidden_after_open": True,
            "faust_track_id": self.faust_track_id,
            "gain_value": self.faust_gain_value, "crossfeed_value": self.faust_crossfeed_value,
            "source_input_frames": self.faust_input_render_meta["frames"],
            "printed_asset_frames": self.faust_print_render_meta["frames"],
            "faust_track_frames_before_reopen": before_reopen_meta["frames"],
            "faust_track_frames_after_reopen": reopened_meta["frames"],
            "source_to_print_delta_rms": self.faust_input_to_print_delta_rms,
            "before_reopen_faust_track_rms": before_reopen_meta["rms"],
            "after_reopen_faust_track_rms": reopened_meta["rms"],
            "reopen_faust_track_delta_rms": reopen_delta,
            "revision_after_reopen": reopened_revision,
        })
        self._screenshot("p4-reopened-inert-recipe")

    def run(self, slice_name: str) -> int:
        outcome = 0
        try:
            self.start_desktop()
            self._set_display_profile()
            self._create_trial_branch()
            self._main_unchanged("trial branch setup")
            if slice_name in {"all", "modular"}:
                self._modular_workflow()
            if slice_name in {"all", "mastering"}:
                self._mastering_workflow()
            if slice_name in {"all", "reference", "faust"}:
                self._import_fixture_set()
            if slice_name in {"all", "reference"}:
                self._reference_workflow()
            if slice_name in {"all", "faust"}:
                self._faust_workflow()
            self._main_unchanged("suite completion before private reopen")
            if slice_name in {"all", "faust"}:
                self._save_and_reopen_private_copy()
            self.evidence["status"] = "passed"
            self.record("suite_pass", {"slice": slice_name, "screenshots": self.capture_names})
        except Exception as error:
            self.evidence["status"] = "failed"
            try:
                self.record("fatal", {"error": str(error), "traceback": traceback.format_exc()})
            except Exception:
                pass
            print(f"P4 Studio workflow failed: {error}\nEvidence: {self.evidence_path}\nDesktop log: {self.log_path}",
                  file=sys.stderr)
            outcome = 1
        finally:
            self.close()
        if self.evidence.get("cleanup_errors"):
            outcome = 1
        if not outcome:
            print(f"P4 Studio workflow passed: {self.evidence_path}")
        return outcome


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Run real Studio P4 workflow in the existing private QHD Xvfb/PipeWire harness.",
        epilog=(
            "No GUI/build run is performed by --self-test. Run with "
            "DIVISI_BUILD_DIR=/path/to/binary-directory or DIVISI_WORKFLOW_BINARY=/path/to/divisi."
        ),
    )
    parser.add_argument("--slice", choices=SLICES, default="all",
                        help="all (default) or one isolated modular/mastering/reference/Faust acceptance slice")
    parser.add_argument("--list-slices", action="store_true", help="list runnable slices")
    parser.add_argument("--self-test", action="store_true", help="run pure deterministic fixture/render helpers only")
    args = parser.parse_args()
    if args.list_slices:
        print("\n".join(SLICES))
        return 0
    if args.self_test:
        _pure_self_test()
        print("P4 Studio pure helpers passed; no desktop, build, project, or audio device was started.")
        return 0
    harness = P4StudioHarness(args.slice)
    return harness.run(args.slice)


if __name__ == "__main__":
    raise SystemExit(main())
