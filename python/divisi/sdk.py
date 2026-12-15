"""Stdlib client for the local Divisi JSON-RPC gateway (API v1)."""
from __future__ import annotations

import base64
import binascii
import hashlib
import json
import math
import os
import socket
import stat
import threading
import uuid
from dataclasses import dataclass
from typing import Any, Iterator, Mapping, Sequence


class DivisiError(RuntimeError):
    """A structured JSON-RPC or gateway error."""

    def __init__(self, message: str, *, code: str | int | None = None,
                 data: Any = None, rpc_code: int | None = None):
        super().__init__(message)
        self.code = code
        self.data = data
        self.rpc_code = rpc_code

    def as_dict(self) -> dict[str, Any]:
        error: dict[str, Any] = {"message": str(self)}
        if self.code is not None:
            error["code"] = self.code
        if self.rpc_code is not None:
            error["rpc_code"] = self.rpc_code
        if self.data is not None:
            error["data"] = self.data
        return error

def read_grant_file(path: str | os.PathLike[str]) -> str:
    """Read a host-issued grant from an owner-only regular file, without echoing it."""
    flags = os.O_RDONLY | getattr(os, "O_CLOEXEC", 0) | getattr(os, "O_NOFOLLOW", 0)
    fd = os.open(os.fspath(path), flags)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise ValueError("grant file must be a regular file")
        if info.st_uid != os.geteuid():
            raise ValueError("grant file must be owned by the current user")
        if stat.S_IMODE(info.st_mode) & 0o077:
            raise ValueError("grant file permissions must exclude group and other users")
        with os.fdopen(fd, "r", encoding="utf-8") as stream:
            fd = -1
            token = stream.read(8193).strip()
        if len(token) > 8192:
            raise ValueError("grant file exceeds the supported size")
        if not token:
            raise ValueError("grant file is empty")
        return token
    except UnicodeError:
        raise ValueError("grant file must contain valid UTF-8") from None
    finally:
        if fd >= 0:
            os.close(fd)

@dataclass(frozen=True)
class MediaReference:
    """A server-scoped local media reference. The SDK never reads the file."""

    uri: str
    mime_type: str | None = None
    metadata: Mapping[str, Any] | None = None

@dataclass(frozen=True)
class MediaArtifactChunk:
    """One verified-size, server-scoped chunk; data is decoded in memory only."""

    job_id: str
    artifact_id: str
    offset: int
    chunk_bytes: int
    total_bytes: int
    mime_type: str
    sha256: str
    data: bytes
    done: bool
    next_offset: int

    def as_json(self) -> dict[str, Any]:
        """Return the wire result shape for a caller that needs the Base64 chunk."""
        return {
            "job_id": self.job_id, "artifact_id": self.artifact_id,
            "offset": self.offset, "chunk_bytes": self.chunk_bytes,
            "total_bytes": self.total_bytes, "mime_type": self.mime_type,
            "sha256": self.sha256,
            "data_base64": base64.b64encode(self.data).decode("ascii"),
            "done": self.done, "next_offset": self.next_offset,
        }
@dataclass(frozen=True)
class AnalysisSignal:
    """Typed selector for P2 offline analyze/compare snapshots."""

    kind: str = "master"
    track_id: str | None = None
    track_ids: tuple[str, ...] | None = None
    bus_id: str | None = None
    device_id: str | None = None
    probe_id: str | None = None
    stage: str | None = None
    solo: bool | None = None

    @classmethod
    def master(cls) -> "AnalysisSignal":
        return cls()

    @classmethod
    def track(cls, track_id: str, *, solo: bool = False) -> "AnalysisSignal":
        return cls(kind="track", track_id=track_id, solo=solo)

    @classmethod
    def solo_group(cls, track_ids: Sequence[str]) -> "AnalysisSignal":
        if isinstance(track_ids, str) or not isinstance(track_ids, Sequence) or not track_ids:
            raise ValueError("solo_group requires a non-empty track ID sequence")
        return cls(kind="track", track_ids=tuple(track_ids), solo=True)

    @classmethod
    def bus(cls, bus_id: str, *, solo: bool = False) -> "AnalysisSignal":
        return cls(kind="bus", bus_id=bus_id, solo=solo)

    @classmethod
    def device(cls, device_id: str, *, stage: str = "after",
               solo: bool = False) -> "AnalysisSignal":
        return cls(kind="device", device_id=device_id, stage=stage, solo=solo)

    @classmethod
    def probe(cls, probe_id: str) -> "AnalysisSignal":
        return cls(kind="probe", probe_id=probe_id)

    def as_json(self) -> dict[str, Any]:
        params: dict[str, Any] = {"kind": self.kind}
        for key in ("track_id", "track_ids", "bus_id", "device_id",
                    "probe_id", "stage", "solo"):
            value = getattr(self, key)
            if value is not None:
                params[key] = list(value) if key == "track_ids" else value
        return params


@dataclass(frozen=True)
class CompareMember:
    """A committed snapshot or owner-scoped staged preview; no client identity fields."""

    branch: str
    revision: str | None = None
    base_revision: str | None = None
    transaction_id: str | None = None

    @classmethod
    def committed(cls, branch: str, revision: str) -> "CompareMember":
        return cls(branch=branch, revision=revision)

    @classmethod
    def staged_preview(cls, branch: str, base_revision: str,
                       transaction_id: str) -> "CompareMember":
        return cls(branch=branch, base_revision=base_revision, transaction_id=transaction_id)

    def as_params(self) -> dict[str, str]:
        if not isinstance(self.branch, str) or not self.branch:
            raise ValueError("compare member branch must be a non-empty string")
        if self.revision is not None:
            if not isinstance(self.revision, str) or not self.revision or \
                    self.base_revision is not None or self.transaction_id is not None:
                raise ValueError("committed compare member requires only branch and revision")
            return {"branch": self.branch, "revision": self.revision}
        if not isinstance(self.base_revision, str) or not self.base_revision or \
                not isinstance(self.transaction_id, str) or not self.transaction_id:
            raise ValueError("preview compare member requires branch, base_revision, transaction_id")
        return {"branch": self.branch, "base_revision": self.base_revision,
                "transaction_id": self.transaction_id}



_DEFAULT_CAPABILITIES = {
    "audio": False,
    "image": False,
    "structured_data": True,
    "local_file_refs": True,
    "inline_media": False,
}
_INLINE_MEDIA_KEYS = frozenset({"base64", "data_base64", "audio_base64", "image_base64"})
_MAX_MEDIA_CHUNK_BYTES = 512 * 1024
_ANALYSIS_OUTPUTS = frozenset({"audio", "metrics", "routing", "envelope", "midi", "automation"})
_ANALYSIS_VIEWS = frozenset({
    "waveform", "spectrum", "spectrogram", "phase", "piano_roll", "automation",
    "device_chain", "mixer",
})
_ANALYSIS_SIGNALS = frozenset({"master", "track", "bus", "device", "probe"})
_ANALYSIS_CHANNELS = frozenset({"stereo", "left", "right", "mid", "side"})
_LISTEN_CHANNELS = frozenset({"stereo", "left", "right", "mid", "side", "mono"})
_LISTEN_SIGNALS = frozenset({"master", "track", "tracks", "solo", "bus", "device", "tap"})
_LISTEN_FORMATS = frozenset({"float32", "pcm16", "pcm24", "pcm32"})
_ANALYSIS_FORMATS = _LISTEN_FORMATS
_UINT64_MAX = (1 << 64) - 1


def _finite_number(value: Any, label: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"{label} must be a finite number")
    try:
        number = float(value)
    except (OverflowError, ValueError):
        raise ValueError(f"{label} must be a finite number") from None
    if not math.isfinite(number):
        raise ValueError(f"{label} must be a finite number")
    return number


def _normalize_observation_aliases(method: str, options: Mapping[str, Any]) -> dict[str, Any]:
    """Convert only unambiguous legacy listen/observe fields, then validate the canonical contract."""
    params = dict(options)
    if method == "listen":
        if "duration_ms" in params:
            if "duration_seconds" in params:
                raise ValueError("duration_ms conflicts with duration_seconds")
            duration_ms = _finite_number(params.pop("duration_ms"), "duration_ms")
            params["duration_seconds"] = duration_ms / 1000.0
        if "channels" in params:
            if "channel" in params:
                raise ValueError("channels conflicts with channel")
            channels = params.pop("channels")
            if isinstance(channels, str):
                params["channel"] = channels
            elif isinstance(channels, Sequence) and not isinstance(channels, (str, bytes)) and len(channels) == 1:
                params["channel"] = channels[0]
            else:
                raise ValueError("legacy channels is ambiguous; use one canonical channel")
        if "end_frame" in params:
            if "duration_seconds" in params:
                raise ValueError("end_frame conflicts with duration_seconds")
            if "start_frame" not in params or "sample_rate" not in params:
                raise ValueError("end_frame requires start_frame and explicit sample_rate; use duration_seconds otherwise")
            start_frame, end_frame = params["start_frame"], params.pop("end_frame")
            sample_rate = params["sample_rate"]
            if any(isinstance(value, bool) or not isinstance(value, int) or value < 0
                   for value in (start_frame, end_frame)):
                raise ValueError("start_frame/end_frame must be non-negative integers")
            if isinstance(sample_rate, bool) or not isinstance(sample_rate, int) or sample_rate <= 0:
                raise ValueError("end_frame conversion requires a positive integer sample_rate")
            if end_frame <= start_frame:
                raise ValueError("end_frame must exceed start_frame")
            params["duration_seconds"] = (end_frame - start_frame) / sample_rate
        allowed = {
            "signal", "track_id", "track_ids", "solo", "bus_id", "device_id", "tap_id", "stage",
            "start_frame", "start_seconds", "duration_seconds", "sample_rate", "gain_db", "format",
            "include_reference", "channel",
        }
        unknown = set(params) - allowed
        if unknown:
            raise ValueError(f"listen contains unsupported fields: {', '.join(sorted(unknown))}")
        signal = params.get("signal")
        selector_keys = {"track_id", "track_ids", "bus_id", "device_id", "tap_id"}
        if signal is not None and (not isinstance(signal, str) or signal not in _LISTEN_SIGNALS):
            raise ValueError("listen signal must be master, track, tracks, solo, bus, device, or tap")
        if "start_frame" in params and "start_seconds" in params:
            raise ValueError("use either start_frame or start_seconds, not both")
        if "start_frame" in params and (isinstance(params["start_frame"], bool) or
                                        not isinstance(params["start_frame"], int) or params["start_frame"] < 0):
            raise ValueError("start_frame must be a non-negative integer")
        if "start_frame" in params:
            frame_rate = params.get("sample_rate", 96_000)
            if isinstance(frame_rate, bool) or not isinstance(frame_rate, int) or \
                    not 8_000 <= frame_rate <= 96_000:
                raise ValueError("sample_rate must be in 8000..96000 Hz")
            if params["start_frame"] > frame_rate * 600:
                raise ValueError("start_frame exceeds the 600-second observation limit at the requested sample_rate")
        if "start_seconds" in params:
            start_seconds = _finite_number(params["start_seconds"], "start_seconds")
            if not 0 <= start_seconds <= 600:
                raise ValueError("start_seconds must be within 0..600 seconds")
        if "duration_seconds" in params:
            duration = _finite_number(params["duration_seconds"], "duration_seconds")
            if not 0 < duration <= 30:
                raise ValueError("duration_seconds must be greater than 0 and at most 30")
        if "sample_rate" in params:
            rate = params["sample_rate"]
            if isinstance(rate, bool) or not isinstance(rate, int) or not 8_000 <= rate <= 96_000:
                raise ValueError("sample_rate must be in 8000..96000 Hz")
        if "gain_db" in params:
            gain = _finite_number(params["gain_db"], "gain_db")
            if not -60 <= gain <= 12:
                raise ValueError("gain_db must be within -60..12 dB")
        if "format" in params and (not isinstance(params["format"], str) or
                                   params["format"] not in _LISTEN_FORMATS):
            raise ValueError("format must be float32, pcm16, pcm24, or pcm32")
        if "channel" in params and (not isinstance(params["channel"], str) or
                                    params["channel"] not in _LISTEN_CHANNELS):
            raise ValueError("channel must be stereo, left, right, mid, side, or mono")
        if "include_reference" in params and not isinstance(params["include_reference"], bool):
            raise ValueError("include_reference must be a boolean")
        if "solo" in params and not isinstance(params["solo"], bool):
            raise ValueError("solo must be a boolean")
        if "stage" in params and (not isinstance(params["stage"], str) or
                                  params["stage"] not in {"before", "after"}):
            raise ValueError("listen stage must be 'before' or 'after'")
        expected_selector = {
            "master": set(),
            "track": {"track_id"},
            "tracks": {"track_ids"},
            "solo": {"track_ids"},
            "bus": {"bus_id"},
            "device": {"device_id"},
            "tap": {"tap_id"},
        }.get(signal)
        present_selectors = selector_keys.intersection(params)
        if signal is None:
            if present_selectors or "solo" in params or "stage" in params:
                raise ValueError("listen selector fields require an explicit signal")
        elif present_selectors != expected_selector:
            raise ValueError(f"signal {signal!r} requires exactly selector fields {sorted(expected_selector)}")
        if signal in {"tracks", "solo"} and params.get("solo") is False:
            raise ValueError(f"signal {signal!r} requires solo=true")
        if signal not in {"track", "bus", "tracks", "solo", "device"} and "solo" in params:
            raise ValueError(f"solo is not valid with signal {signal!r}")
        if signal not in {"device", "tap"} and "stage" in params:
            raise ValueError(f"stage is not valid with signal {signal!r}")
        if "track_ids" in params:
            ids = params["track_ids"]
            if isinstance(ids, (str, bytes)) or not isinstance(ids, Sequence) or not 1 <= len(ids) <= 64 or \
                    any(not isinstance(item, str) or not item for item in ids) or len(set(ids)) != len(ids):
                raise ValueError("track_ids must contain 1..64 unique non-empty IDs")
            params["track_ids"] = list(ids)
        for key in ("track_id", "bus_id", "device_id", "tap_id"):
            if key in params and (not isinstance(params[key], str) or not params[key]):
                raise ValueError(f"{key} must be a non-empty string")
        if "idempotency_key" in params:
            raise ValueError("listen does not accept idempotency_key")
        return params

    if "start" in params or "end" in params:
        if "start_beat" in params or "duration_beats" in params:
            raise ValueError("legacy start/end conflicts with start_beat/duration_beats")
        if "start" not in params or "end" not in params:
            raise ValueError("legacy start/end must be supplied together; use start_beat/duration_beats")
        start = _finite_number(params.pop("start"), "start")
        end = _finite_number(params.pop("end"), "end")
        if start < 0 or end <= start:
            raise ValueError("legacy start/end must be non-negative increasing beats")
        params["start_beat"] = start
        params["duration_beats"] = end - start
    allowed = {"view", "width", "height", "start_beat", "duration_beats", "sample_rate"}
    unknown = set(params) - allowed
    if unknown:
        raise ValueError(f"observe contains unsupported fields: {', '.join(sorted(unknown))}")
    if "view" in params and params["view"] != "arrangement":
        raise ValueError("observe view currently supports only 'arrangement'")
    for key, minimum, maximum in (("width", 320, 4096), ("height", 200, 4096)):
        if key in params and (isinstance(params[key], bool) or not isinstance(params[key], int) or
                              not minimum <= params[key] <= maximum):
            raise ValueError(f"{key} must be between {minimum} and {maximum}")
    if params.get("width", 1280) * params.get("height", 720) > 16_000_000:
        raise ValueError("observe image dimensions exceed the 16 megapixel limit")
    if "start_beat" in params and _finite_number(params["start_beat"], "start_beat") < 0:
        raise ValueError("start_beat must be non-negative")
    if "duration_beats" in params:
        duration = _finite_number(params["duration_beats"], "duration_beats")
        if not 0 < duration <= 1024:
            raise ValueError("duration_beats must be greater than 0 and at most 1024")
    if "sample_rate" in params:
        sample_rate = params["sample_rate"]
        if isinstance(sample_rate, bool) or not isinstance(sample_rate, int) or \
                not 8_000 <= sample_rate <= 96_000:
            raise ValueError("sample_rate must be in 8000..96000 Hz")
    return params


def _validate_frame_window(start_frame: int | None, end_frame: int | None, *, required: bool = False) -> None:
    if start_frame is None and end_frame is None:
        if required:
            raise ValueError("start_frame and end_frame are required")
        return
    if start_frame is None or end_frame is None:
        raise ValueError("start_frame and end_frame must be supplied together")
    if any(isinstance(frame, bool) or not isinstance(frame, int) or frame < 0
           for frame in (start_frame, end_frame)):
        raise ValueError("frame bounds must be non-negative integers")
    if end_frame <= start_frame:
        raise ValueError("frame range must be a non-empty half-open interval")

def _validate_analysis_duration(start_frame: int | None, end_frame: int | None,
                                sample_rate: int | None) -> None:
    if start_frame is not None and end_frame is not None and sample_rate is not None and \
            end_frame - start_frame > sample_rate * 30:
        raise ValueError("analysis frame window exceeds 30 seconds at the requested sample rate")
def _normalize_analysis_signal(signal: AnalysisSignal | Mapping[str, Any]) -> dict[str, Any]:
    if isinstance(signal, AnalysisSignal):
        params = signal.as_json()
    elif isinstance(signal, Mapping):
        params = dict(signal)
    else:
        raise ValueError("analyze/compare signal must be a tagged signal object")
    kind = params.get("kind")
    if not isinstance(kind, str) or kind not in _ANALYSIS_SIGNALS:
        raise ValueError(f"unsupported tagged signal kind: {kind!r}")
    allowed = {
        "master": {"kind"},
        "track": {"kind", "track_id", "track_ids", "solo"},
        "bus": {"kind", "bus_id", "solo"},
        "device": {"kind", "device_id", "stage", "solo"},
        "probe": {"kind", "probe_id"},
    }[kind]
    if set(params) - allowed:
        raise ValueError(f"signal kind {kind!r} contains unsupported fields")
    if kind == "master":
        return {"kind": kind}
    if kind == "track":
        has_track_id = "track_id" in params
        has_track_ids = "track_ids" in params
        if has_track_id == has_track_ids:
            raise ValueError("track signal requires exactly one of track_id or track_ids")
        if "solo" not in params or not isinstance(params["solo"], bool):
            raise ValueError("track signal requires an explicit solo boolean")
        solo = params["solo"]
        if has_track_id:
            track_id = params["track_id"]
            if not isinstance(track_id, str) or not track_id:
                raise ValueError("track signal track_id must be a non-empty string")
            return {"kind": kind, "track_id": track_id, "solo": solo}
        track_ids = params["track_ids"]
        if isinstance(track_ids, str) or not isinstance(track_ids, Sequence) or not track_ids:
            raise ValueError("track signal track_ids must be a non-empty sequence")
        selected = list(track_ids)
        if any(not isinstance(item, str) or not item for item in selected):
            raise ValueError("track signal track_ids must be non-empty strings")
        if len(set(selected)) != len(selected):
            raise ValueError("track signal track_ids must be unique")
        if len(selected) > 64:
            raise ValueError("track signal track_ids may contain at most 64 IDs")
        if not solo:
            raise ValueError("track_ids requires solo=true")
        return {"kind": kind, "track_ids": selected, "solo": True}
    if kind in {"bus", "device"}:
        id_key = "bus_id" if kind == "bus" else "device_id"
        identifier = params.get(id_key)
        if not isinstance(identifier, str) or not identifier:
            raise ValueError(f"{kind} signal requires a non-empty {id_key}")
        if "solo" not in params or not isinstance(params["solo"], bool):
            raise ValueError(f"{kind} signal requires an explicit solo boolean")
        normalized = {"kind": kind, id_key: identifier, "solo": params["solo"]}
        if kind == "device":
            stage = params.get("stage")
            if not isinstance(stage, str) or stage not in {"before", "after"}:
                raise ValueError("device signal requires stage before or after")
            normalized["stage"] = stage
        return normalized
    probe_id = params.get("probe_id")
    if not isinstance(probe_id, str) or not probe_id or len(probe_id) > 256:
        raise ValueError("probe signal requires a non-empty probe_id of at most 256 characters")
    return {"kind": "probe", "probe_id": probe_id}


def _offline_options(*, signal: AnalysisSignal | Mapping[str, Any], channel: str,
                     format: str, include_reference: bool | None,
                     sample_rate: int | None, gain_db: float | None,
                     outputs: Sequence[str] | None, views: Sequence[str] | None,
                     taps: Sequence[str] | None, tap_preview_points: int,
                     analysis: Mapping[str, Any] | None,
                     width: int | None, height: int | None, seed: int | None) -> dict[str, Any]:
    if not isinstance(channel, str) or channel not in _ANALYSIS_CHANNELS:
        raise ValueError(f"unsupported analysis channel: {channel}")
    if not isinstance(format, str) or format not in _ANALYSIS_FORMATS:
        raise ValueError(f"unsupported audio format: {format}")
    params: dict[str, Any] = {
        "signal": _normalize_analysis_signal(signal),
        "channel": channel,
        "format": format,
    }
    if isinstance(tap_preview_points, bool) or not isinstance(tap_preview_points, int) or \
            not 0 <= tap_preview_points <= 512:
        raise ValueError("tap_preview_points must be between 0 and 512")
    params["tap_preview_points"] = tap_preview_points
    if include_reference is not None:
        if not isinstance(include_reference, bool):
            raise ValueError("include_reference must be a boolean")
        params["include_reference"] = include_reference
    if sample_rate is not None:
        if isinstance(sample_rate, bool) or not isinstance(sample_rate, int) or \
                not 8_000 <= sample_rate <= 96_000:
            raise ValueError("sample_rate must be in 8000..96000 Hz")
        params["sample_rate"] = sample_rate
    if gain_db is not None:
        if isinstance(gain_db, bool) or not isinstance(gain_db, (int, float)) or \
                not math.isfinite(float(gain_db)) or not -60.0 <= float(gain_db) <= 12.0:
            raise ValueError("gain_db must be a finite number within -60..12 dB")
        params["gain_db"] = gain_db
    if seed is not None:
        if isinstance(seed, bool) or not isinstance(seed, int) or not 0 <= seed <= _UINT64_MAX:
            raise ValueError("seed must be an unsigned 64-bit integer")
        params["seed"] = seed
    selected_width = width if width is not None else 1280
    selected_height = height if height is not None else 720
    if width is not None:
        if isinstance(width, bool) or not isinstance(width, int) or not 320 <= width <= 4096:
            raise ValueError("width must be between 320 and 4096")
        params["width"] = width
    if height is not None:
        if isinstance(height, bool) or not isinstance(height, int) or not 200 <= height <= 4096:
            raise ValueError("height must be between 200 and 4096")
        params["height"] = height
    if selected_width * selected_height > 16_000_000:
        raise ValueError("analysis image dimensions exceed the 16 megapixel limit")
    for label, values, allowed, maximum in (
        ("outputs", outputs, _ANALYSIS_OUTPUTS, len(_ANALYSIS_OUTPUTS)),
        ("views", views, _ANALYSIS_VIEWS, len(_ANALYSIS_VIEWS)),
    ):
        if values is not None:
            if isinstance(values, str):
                raise ValueError(f"{label} must be a sequence of names, not a string")
            selected = list(values)
            if len(selected) > maximum or any(not isinstance(item, str) or item not in allowed for item in selected):
                raise ValueError(f"{label} contains unsupported or too many entries")
            if len(set(selected)) != len(selected):
                raise ValueError(f"{label} must not contain duplicates")
            params[label] = selected
    if taps is not None:
        if isinstance(taps, str):
            raise ValueError("taps must be a sequence of probe IDs, not a string")
        selected_taps = list(taps)
        if len(selected_taps) > 16 or any(
                not isinstance(item, str) or not item or len(item) > 256 for item in selected_taps):
            raise ValueError("taps must contain at most 16 probe IDs of 1..256 characters")
        if len(set(selected_taps)) != len(selected_taps):
            raise ValueError("taps must not contain duplicate probe IDs")
        params["taps"] = selected_taps
        if tap_preview_points and not selected_taps:
            raise ValueError("tap_preview_points requires at least one offline taps probe ID")
    elif tap_preview_points:
        raise ValueError("tap_preview_points requires at least one offline taps probe ID")
    if analysis is not None:
        if not isinstance(analysis, Mapping):
            raise ValueError("analysis settings must be an object")
        allowed_analysis = {"fft_size", "fft_hop_size", "level_window_ms"}
        if set(analysis) - allowed_analysis:
            raise ValueError("analysis contains unsupported settings")
        for key, value in analysis.items():
            if isinstance(value, bool) or not isinstance(value, int):
                raise ValueError(f"analysis.{key} must be an integer")
            if key == "fft_size":
                if value < 256 or value > 32768 or value & (value - 1):
                    raise ValueError("analysis.fft_size must be a power of two in 256..32768")
            elif key == "fft_hop_size":
                if value < 1 or value > 32768:
                    raise ValueError("analysis.fft_hop_size must be in 1..32768")
            elif not 1 <= value <= 10_000:
                raise ValueError("analysis.level_window_ms must be in 1..10000")
        if analysis.get("fft_hop_size", 512) > analysis.get("fft_size", 2048):
            raise ValueError("analysis.fft_hop_size may not exceed fft_size")
        params["analysis"] = dict(analysis)
    return params




def _scope_allows_media(scope: Mapping[str, Any], flag: str) -> bool:
    return flag not in scope or scope.get(flag) is True


def _media_modality_allowed(capabilities: Mapping[str, Any], scope: Mapping[str, Any],
                            mime_type: str | None) -> bool:
    if not isinstance(mime_type, str):
        return False
    normalized = mime_type.lower().split(";", 1)[0].strip()
    if normalized.startswith("audio/"):
        return bool(capabilities.get("audio", False)) and _scope_allows_media(scope, "audio_media_allowed")
    if normalized.startswith("image/"):
        return bool(capabilities.get("image", False)) and _scope_allows_media(scope, "image_media_allowed")
    return False


def _without_inline_media(value: Any, capabilities: Mapping[str, Any], *,
                          scope: Mapping[str, Any] | None = None,
                          media_context: bool = False, media_mime: str | None = None) -> Any:
    """Redact media payloads and references unless authority, modality, and transport were negotiated."""
    selected_scope = scope or {}
    if isinstance(value, list):
        return [_without_inline_media(item, capabilities, scope=selected_scope,
                                      media_context=media_context, media_mime=media_mime)
                for item in value]
    if not isinstance(value, dict):
        return value

    mime_type = value.get("mime_type")
    if not isinstance(mime_type, str):
        mime_type = media_mime
    if isinstance(mime_type, str):
        mime_type = mime_type.lower().split(";", 1)[0].strip()
    current_is_media = media_context or isinstance(mime_type, str) or any(
        key in value for key in ("media", "media_ref", "artifact", "artifacts")
    )
    local_refs = (bool(capabilities.get("local_file_refs", False)) and
                  _scope_allows_media(selected_scope, "local_file_refs_allowed"))
    inline = (bool(capabilities.get("inline_media", False)) and
              _scope_allows_media(selected_scope, "inline_media_allowed"))
    modality_allowed = _media_modality_allowed(capabilities, selected_scope, mime_type)
    omitted_inline = False
    omitted_path = False
    result: dict[str, Any] = {}
    for key, item in value.items():
        normalized = str(key).lower()
        if current_is_media and normalized == "path" and not (local_refs and modality_allowed):
            omitted_path = True
            continue
        if normalized in _INLINE_MEDIA_KEYS:
            if normalized == "audio_base64":
                allowed_inline = inline and _media_modality_allowed(capabilities, selected_scope, "audio/wav")
                allowed_inline = allowed_inline and mime_type is not None and mime_type.startswith("audio/")
            elif normalized == "image_base64":
                allowed_inline = inline and _media_modality_allowed(capabilities, selected_scope, "image/png")
                allowed_inline = allowed_inline and mime_type is not None and mime_type.startswith("image/")
            else:
                allowed_inline = inline and modality_allowed
            if not allowed_inline:
                omitted_inline = True
                continue
        child_media = current_is_media or normalized in {"media", "media_ref", "artifact", "artifacts"}
        result[key] = _without_inline_media(item, capabilities, scope=selected_scope,
                                            media_context=child_media, media_mime=mime_type)
    if omitted_inline:
        result["inline_media_omitted"] = True
    if omitted_path:
        result["media_ref_omitted"] = True
    return result


class DivisiClient:
    """Persistent, thread-safe Unix-socket JSON-RPC client.

    A connection performs exactly one ``gateway.handshake`` before any API calls.
    Keep the client open across branch/edit/commit calls: without a host grant the
    gateway client identity is connection-scoped. No request is automatically
    retried after a transport failure.
    """

    API_VERSION = 1

    def __init__(self, socket_path: str | os.PathLike[str] | None = None, *,
                 client_identity: str | None = None, grant: str | None = None,
                 capabilities: Mapping[str, bool] | None = None,
                 timeout: float = 30.0, max_frame_bytes: int = 16 * 1024 * 1024,
                 allow_inline_media: bool = False):
        selected = socket_path or os.environ.get("DIVISI_SOCKET")
        if not selected:
            raise ValueError("socket path required (use --socket or DIVISI_SOCKET)")
        self.socket_path = os.fspath(selected)
        if not os.path.isabs(self.socket_path):
            raise ValueError("gateway socket path must be absolute")
        self.client_identity = client_identity or f"python-{uuid.uuid4().hex}"
        self.grant = grant if grant is not None else os.environ.get("DIVISI_GRANT")
        self.capabilities = dict(_DEFAULT_CAPABILITIES)
        if capabilities is not None:
            unknown = set(capabilities) - self.capabilities.keys()
            if unknown:
                raise ValueError(f"unknown gateway capabilities: {', '.join(sorted(unknown))}")
            if any(not isinstance(value, bool) for value in capabilities.values()):
                raise ValueError("gateway capabilities must be explicit booleans")
            self.capabilities.update(capabilities)
        if allow_inline_media:
            self.capabilities["audio"] = True
            self.capabilities["image"] = True
            self.capabilities["inline_media"] = True
        self.timeout = timeout
        self.max_frame_bytes = max_frame_bytes
        self.allow_inline_media = bool(self.capabilities["inline_media"])
        self._sock: socket.socket | None = None
        self._buffer = bytearray()
        self._lock = threading.RLock()
        self._send_lock = threading.Lock()
        self._next_id = 0
        self._inflight_id: str | None = None
        self._cancelled_id: str | None = None
        self.handshake: dict[str, Any] | None = None
        self.client_id: str | None = None
        self.session_id: str | None = None
        self._negotiated_capabilities: dict[str, Any] = {}
        self._methods: set[str] | None = None
        self._method_versions: dict[str, int] = {}
        self._scope: dict[str, Any] = {}
        self._previous_connection: dict[str, Any] | None = None
        self._last_resync_identity: dict[str, Any] | None = None
        self.project_epoch: int | None = None
        self.monitor_epoch: str | None = None


    def __enter__(self) -> "DivisiClient":
        self.connect()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def connect(self) -> "DivisiClient":
        with self._lock:
            if self._sock is not None:
                return self
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.settimeout(self.timeout)
            try:
                sock.connect(self.socket_path)
                self._sock = sock
                params: dict[str, Any] = {
                    "api_version": self.API_VERSION,
                    "client_identity": self.client_identity,
                    "capabilities": self.capabilities,
                }
                if self.grant:
                    params["grant"] = self.grant
                reply = self._exchange("gateway.handshake", params, handshake=True)
                result = reply.get("result")
                if not isinstance(result, dict):
                    raise DivisiError("gateway handshake result must be an object", code="INVALID_HANDSHAKE")
                version = result.get("api_version")
                if version != self.API_VERSION:
                    raise DivisiError(f"unsupported gateway API version: {version!r}",
                                      code="API_VERSION_MISMATCH", data=result)
                protocol = result.get("protocol")
                if (not isinstance(protocol, dict) or protocol.get("name") != "divisi.local-jsonrpc" or
                        protocol.get("framing") != "newline-delimited-utf8" or protocol.get("version") != 1):
                    raise DivisiError("gateway handshake protocol is incompatible", code="INVALID_HANDSHAKE",
                                      data=protocol)
                if not isinstance(result.get("client_id"), str) or not isinstance(result.get("session_id"), str):
                    raise DivisiError("gateway handshake omitted server-issued session identity",
                                      code="INVALID_HANDSHAKE", data=result)
                project_epoch = result.get("project_epoch")
                if project_epoch is not None and (
                        isinstance(project_epoch, bool) or not isinstance(project_epoch, int) or
                        not 0 <= project_epoch <= _UINT64_MAX):
                    raise DivisiError("gateway handshake project epoch is invalid",
                                      code="INVALID_HANDSHAKE", data=result)
                monitor_epoch = result.get("monitor_epoch")
                if monitor_epoch is not None and (
                        not isinstance(monitor_epoch, str) or not monitor_epoch):
                    raise DivisiError("gateway handshake monitor epoch is invalid",
                                      code="INVALID_HANDSHAKE", data=result)
                response_capabilities = result["capabilities"]
                if any(key in response_capabilities and not isinstance(response_capabilities[key], bool)
                       for key in self.capabilities):
                    raise DivisiError("gateway handshake capabilities must be booleans",
                                      code="INVALID_HANDSHAKE")
                self.handshake = result
                self.client_id = result.get("client_id")
                self.session_id = result.get("session_id")
                self.project_epoch = project_epoch
                self.monitor_epoch = monitor_epoch
                self._negotiated_capabilities = {
                    key: bool(requested and response_capabilities.get(key, False))
                    for key, requested in self.capabilities.items()
                }
                scope = result.get("scope")
                self._scope = dict(scope) if isinstance(scope, dict) else {}
                methods = result.get("methods")
                if isinstance(methods, list):
                    self._methods = {
                        name for entry in methods
                        if isinstance(entry, (str, dict))
                        for name in [entry if isinstance(entry, str) else entry.get("name", entry.get("method"))]
                        if isinstance(name, str) and name
                    }
                elif isinstance(methods, dict):
                    self._methods = set(map(str, methods))
                else:
                    self._methods = None
                version_map = result.get("method_versions")
                if isinstance(version_map, dict):
                    self._method_versions = {
                        str(name): int(version) for name, version in version_map.items()
                        if isinstance(version, int) and not isinstance(version, bool)
                    }
                else:
                    self._method_versions = {}
                return self
            except BaseException:
                self.close()
                raise

    def close(self) -> None:
        with self._lock:
            if self.client_id is not None and self.session_id is not None:
                self._previous_connection = {
                    "client_id": self.client_id,
                    "session_id": self.session_id,
                    "project_epoch": self.project_epoch,
                    "monitor_epoch": self.monitor_epoch,
                }
            sock, self._sock = self._sock, None
            self._buffer.clear()
            if sock is not None:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                sock.close()
            self.handshake = None
            self.client_id = None
            self.session_id = None
            self.project_epoch = None
            self.monitor_epoch = None
            self._negotiated_capabilities = {}
            self._methods = None
            self._inflight_id = None
            self._cancelled_id = None
            self._scope = {}
            self._method_versions = {}


    def _resync_branch_heads(self) -> dict[str, str]:
        result = self.branches()
        entries = result.get("branches") if isinstance(result, dict) else None
        if not isinstance(entries, list):
            raise DivisiError("gateway returned an invalid branch list during resync",
                              code="INVALID_RESPONSE")
        heads: dict[str, str] = {}
        for entry in entries:
            if not isinstance(entry, dict):
                raise DivisiError("gateway returned an invalid branch entry during resync",
                                  code="INVALID_RESPONSE")
            name = entry.get("name")
            revision = entry.get("head_revision")
            if not isinstance(name, str) or not name or not isinstance(revision, str) or not revision:
                raise DivisiError("gateway returned an invalid branch entry during resync",
                                  code="INVALID_RESPONSE")
            heads[name] = revision
        return heads


    def _resync_diff(self, branch: str, base_revision: str, candidate_revision: str,
                     page_size: int) -> dict[str, Any]:
        changes: list[Any] = []
        offset = 0
        total: int | None = None
        while True:
            page = self.diff(branch, base_revision, candidate_revision,
                             offset=offset, limit=page_size)
            if not isinstance(page, dict):
                raise DivisiError("gateway returned an invalid diff page during resync",
                                  code="INVALID_RESPONSE")
            page_total = page.get("total")
            page_offset = page.get("offset")
            page_changes = page.get("changes")
            has_more = page.get("has_more")
            if (isinstance(page_total, bool) or not isinstance(page_total, int) or page_total < 0 or
                    isinstance(page_offset, bool) or not isinstance(page_offset, int) or page_offset != offset or
                    not isinstance(page_changes, list) or not isinstance(has_more, bool)):
                raise DivisiError("gateway returned an invalid diff page during resync",
                                  code="INVALID_RESPONSE")
            if total is None:
                total = page_total
            elif page_total != total:
                raise DivisiError("gateway diff changed while resync was paging",
                                  code="INVALID_RESPONSE")
            changes.extend(page_changes)
            if len(changes) > total or (has_more and not page_changes):
                raise DivisiError("gateway returned an incomplete diff page during resync",
                                  code="INVALID_RESPONSE")
            if not has_more:
                if len(changes) != total:
                    raise DivisiError("gateway returned an incomplete diff during resync",
                                      code="INVALID_RESPONSE")
                return {
                    "branch": branch,
                    "base_revision": base_revision,
                    "candidate_revision": candidate_revision,
                    "offset": 0,
                    "total": total,
                    "has_more": False,
                    "changes": changes,
                }
            offset += len(page_changes)

    def _drain_resync_events(
            self, after_sequence: int, *, project_epoch: int | None,
            monitor_epoch: str | None) -> tuple[list[dict[str, Any]], int, bool, bool, bool]:
        events: list[dict[str, Any]] = []
        cursor = after_sequence
        lost_events = False
        complete = False
        cursor_ahead = False
        # Bound work if the event source is busier than this caller can drain.
        for _ in range(10):
            page = self.monitor(after_sequence=cursor, limit=100)
            if not isinstance(page, dict):
                raise DivisiError("gateway returned an invalid monitor page during resync",
                                  code="INVALID_RESPONSE")
            page_events = page.get("events")
            next_sequence = page.get("next_sequence")
            page_lost = page.get("lost_events")
            page_ahead = page.get("cursor_ahead", False)
            if (not isinstance(page_events, list) or isinstance(next_sequence, bool) or
                    not isinstance(next_sequence, int) or
                    not 0 <= next_sequence <= _UINT64_MAX or len(page_events) > 100 or
                    (next_sequence < cursor and not page_ahead) or
                    not isinstance(page_lost, bool) or not isinstance(page_ahead, bool)):
                raise DivisiError("gateway returned an invalid monitor page during resync",
                                  code="INVALID_RESPONSE")
            page_project_epoch = page.get("project_epoch")
            if page_project_epoch is not None and (
                    isinstance(page_project_epoch, bool) or not isinstance(page_project_epoch, int) or
                    not 0 <= page_project_epoch <= _UINT64_MAX):
                raise DivisiError("gateway returned an invalid project epoch during resync",
                                  code="INVALID_RESPONSE")
            page_monitor_epoch = page.get("monitor_epoch")
            if page_monitor_epoch is not None and (
                    not isinstance(page_monitor_epoch, str) or not page_monitor_epoch):
                raise DivisiError("gateway returned an invalid monitor epoch during resync",
                                  code="INVALID_RESPONSE")
            if project_epoch is not None and page_project_epoch is not None and \
                    page_project_epoch != project_epoch:
                raise DivisiError("gateway project epoch changed during resync",
                                  code="PROJECT_EPOCH_CHANGED")
            if monitor_epoch is not None and page_monitor_epoch is not None and \
                    page_monitor_epoch != monitor_epoch:
                raise DivisiError("gateway monitor epoch changed during resync",
                                  code="MONITOR_EPOCH_CHANGED")
            previous_event_sequence = cursor
            for event in page_events:
                if not isinstance(event, dict):
                    raise DivisiError("gateway returned an invalid monitor event during resync",
                                      code="INVALID_RESPONSE")
                sequence = event.get("sequence")
                if (isinstance(sequence, bool) or not isinstance(sequence, int) or
                        not 0 < sequence <= _UINT64_MAX or sequence <= previous_event_sequence or
                        sequence > next_sequence or not isinstance(event.get("event"), dict)):
                    raise DivisiError("gateway returned a non-monotonic monitor event during resync",
                                      code="INVALID_RESPONSE")
                previous_event_sequence = sequence
            if page_ahead:
                if page_events or next_sequence > cursor:
                    raise DivisiError("gateway returned an invalid future-cursor response",
                                      code="INVALID_RESPONSE")
                cursor = next_sequence
                lost_events = lost_events or page_lost
                cursor_ahead = True
                complete = True
                break
            events.extend(page_events)
            lost_events = lost_events or page_lost
            if next_sequence == cursor and page_events:
                raise DivisiError("gateway monitor cursor did not advance during resync",
                                  code="INVALID_RESPONSE")
            cursor = next_sequence
            if len(page_events) < 100:
                complete = True
                break
        return events, cursor, lost_events, complete, cursor_ahead

    def resync(self, branch: str, known_revision: str, *,
               after_sequence: int | None = None,
               pending_transactions: Sequence[Mapping[str, Any]] = (),
               previous_client_id: str | None = None,
               previous_session_id: str | None = None,
               previous_project_epoch: int | None = None,
               previous_monitor_epoch: str | None = None,
               diff_page_size: int = 1000) -> dict[str, Any]:
        """Read an authorized branch snapshot/diff and resume event polling.

        No writes are retried or replayed. Persist ``event_cursor`` and
        ``monitor_epoch`` and pass them as ``after_sequence`` and
        ``previous_monitor_epoch`` on a later connection. Session IDs rotate on
        reconnect; the monitor epoch binds a resumable event cursor.
        """
        with self._lock:
            return self._resync_locked(
                branch, known_revision, after_sequence=after_sequence,
                pending_transactions=pending_transactions,
                previous_client_id=previous_client_id,
                previous_session_id=previous_session_id,
                previous_project_epoch=previous_project_epoch,
                previous_monitor_epoch=previous_monitor_epoch,
                diff_page_size=diff_page_size,
            )

    def _resync_locked(self, branch: str, known_revision: str, *,
                       after_sequence: int | None,
                       pending_transactions: Sequence[Mapping[str, Any]],
                       previous_client_id: str | None,
                       previous_session_id: str | None,
                       previous_project_epoch: int | None,
                       previous_monitor_epoch: str | None,
                       diff_page_size: int) -> dict[str, Any]:
        if not isinstance(branch, str) or not branch:
            raise ValueError("resync requires an explicit branch")
        if not isinstance(known_revision, str) or not known_revision:
            raise ValueError("known_revision must be a non-empty string")
        if after_sequence is not None and (
                isinstance(after_sequence, bool) or not isinstance(after_sequence, int) or
                not 0 <= after_sequence <= _UINT64_MAX):
            raise ValueError("after_sequence must be a non-negative 64-bit integer")
        if isinstance(diff_page_size, bool) or not isinstance(diff_page_size, int) or \
                not 1 <= diff_page_size <= 1000:
            raise ValueError("diff_page_size must be between 1 and 1000")
        if isinstance(pending_transactions, (str, bytes)) or \
                not isinstance(pending_transactions, Sequence) or len(pending_transactions) > 1000:
            raise ValueError("pending_transactions must be a sequence of transaction descriptors")
        pending: list[dict[str, str]] = []
        for item in pending_transactions:
            if not isinstance(item, Mapping):
                raise ValueError("each pending transaction must be an object")
            tx_branch = item.get("branch")
            base_revision = item.get("base_revision")
            transaction_id = item.get("transaction_id")
            if any(not isinstance(value, str) or not value
                   for value in (tx_branch, base_revision, transaction_id)):
                raise ValueError("pending transactions require branch, base_revision, and transaction_id")
            pending.append({
                "branch": tx_branch,
                "base_revision": base_revision,
                "transaction_id": transaction_id,
            })
        for label, value in (("previous_client_id", previous_client_id),
                             ("previous_session_id", previous_session_id)):
            if value is not None and (not isinstance(value, str) or not value):
                raise ValueError(f"{label} must be a non-empty string when provided")
        if previous_project_epoch is not None and (
                isinstance(previous_project_epoch, bool) or not isinstance(previous_project_epoch, int) or
                not 0 <= previous_project_epoch <= _UINT64_MAX):
            raise ValueError("previous_project_epoch must be a non-negative 64-bit integer")
        if previous_monitor_epoch is not None and (
                not isinstance(previous_monitor_epoch, str) or not previous_monitor_epoch):
            raise ValueError("previous_monitor_epoch must be a non-empty string when provided")

        self.connect()
        for required_method in ("branches", "inspect", "diff"):
            if self._methods is not None and required_method not in self._methods:
                raise DivisiError(
                    f"gateway does not advertise required resync method: {required_method}",
                    code="METHOD_NOT_AVAILABLE", data={"method": required_method},
                )

        old = self._previous_connection or self._last_resync_identity or {}
        old_client_id = previous_client_id or old.get("client_id")
        old_session_id = previous_session_id or old.get("session_id")
        cached_identity_matches = (
            previous_session_id is None or previous_session_id == old.get("session_id")
        )
        old_project_epoch = (previous_project_epoch if previous_project_epoch is not None
                             else old.get("project_epoch") if cached_identity_matches else None)
        old_monitor_epoch = (previous_monitor_epoch if previous_monitor_epoch is not None
                             else old.get("monitor_epoch") if cached_identity_matches else None)
        identity = {
            "client_id": self.client_id,
            "session_id": self.session_id,
            "previous_client_id": old_client_id,
            "previous_session_id": old_session_id,
            "client_changed": None if old_client_id is None else old_client_id != self.client_id,
            "session_changed": None if old_session_id is None else old_session_id != self.session_id,
            "project_epoch": self.project_epoch,
            "monitor_epoch": self.monitor_epoch,
        }


        heads = self._resync_branch_heads()
        head_revision = heads.get(branch)
        if head_revision is None:
            # The host's branch list is already scope-filtered; do not reveal whether
            # an omitted branch exists outside this client's grant.
            raise DivisiError("branch is not visible to the current client",
                              code="PERMISSION_DENIED", data={"branch": branch})

        event_available = (
            self._methods is not None and "gateway.monitor.poll" in self._methods and
            self._scope.get("shared_monitor") is True
        )
        # Session IDs rotate on each handshake; only a matching project/monitor
        # epoch makes a persisted sequence cursor resumable.
        same_session = identity["session_changed"] is False
        project_epoch_matches = (
            old_project_epoch is None or self.project_epoch is None or
            old_project_epoch == self.project_epoch
        )
        same_monitor_epoch = (
            old_monitor_epoch is not None and self.monitor_epoch is not None and
            old_monitor_epoch == self.monitor_epoch and project_epoch_matches
        )
        legacy_same_session = (
            old_monitor_epoch is None and self.monitor_epoch is None and same_session
        )
        cursor_epoch_matches = same_monitor_epoch or legacy_same_session
        cursor = after_sequence if cursor_epoch_matches and after_sequence is not None else 0
        events: list[dict[str, Any]] | None = [] if event_available else None
        lost_events = False
        cursor_ahead = False
        event_batch_complete: bool | None = None
        if event_available:
            first_events, cursor, first_lost, _, first_ahead = self._drain_resync_events(
                cursor, project_epoch=self.project_epoch, monitor_epoch=self.monitor_epoch)
            cursor_ahead = first_ahead
            if first_ahead:
                first_events, cursor, retry_lost, _, retry_ahead = self._drain_resync_events(
                    0, project_epoch=self.project_epoch, monitor_epoch=self.monitor_epoch)
                if retry_ahead:
                    raise DivisiError("gateway rejected a fresh monitor cursor during resync",
                                      code="INVALID_RESPONSE")
                first_lost = first_lost or retry_lost
            assert events is not None
            events.extend(first_events)
            lost_events = first_lost


        summary_result = self.inspect(branch=branch, revision=head_revision, object="summary")
        summary = summary_result.get("data") if isinstance(summary_result, dict) else None
        if not isinstance(summary, dict):
            raise DivisiError("gateway returned an invalid branch summary during resync",
                              code="INVALID_RESPONSE")

        history_available = True
        history_error: str | None = None
        try:
            diff = self._resync_diff(branch, known_revision, head_revision, diff_page_size)
        except DivisiError as exc:
            if exc.code not in {"PERMISSION_DENIED", "NOT_FOUND"}:
                raise
            # Re-check visibility before describing an inaccessible base as missing
            # history; permission revocation must not be mistaken for normal staleness.
            refreshed = self._resync_branch_heads()
            if branch not in refreshed:
                raise
            history_available = False
            history_error = "base_revision_unavailable"
            diff = None

        if event_available:
            last_events, cursor, last_lost, event_batch_complete, last_ahead = self._drain_resync_events(
                cursor, project_epoch=self.project_epoch, monitor_epoch=self.monitor_epoch)
            cursor_ahead = cursor_ahead or last_ahead
            if last_ahead:
                last_events, cursor, retry_lost, event_batch_complete, retry_ahead = \
                    self._drain_resync_events(
                        0, project_epoch=self.project_epoch, monitor_epoch=self.monitor_epoch)
                if retry_ahead:
                    raise DivisiError("gateway rejected a fresh monitor cursor during resync",
                                      code="INVALID_RESPONSE")
                last_lost = last_lost or retry_lost
            assert events is not None
            events.extend(last_events)
            lost_events = lost_events or last_lost


        transactions: list[dict[str, Any]] = []
        owner_changed = identity["client_changed"] is True
        for item in pending:
            transaction_status = "stale" if (
                item["branch"] in heads and heads[item["branch"]] != item["base_revision"]
            ) else "unverified"
            entry: dict[str, Any] = {
                **item,
                "status": transaction_status,
                "owner_changed": owner_changed,
            }
            if item["branch"] in heads:
                entry["current_head"] = heads[item["branch"]]
            transactions.append(entry)

        baseline_start = old_session_id is None and old_monitor_epoch is None and after_sequence is None
        result = {
            "branch": branch,
            "known_revision": known_revision,
            "head_revision": head_revision,
            "head_changed": known_revision != head_revision,
            "summary": summary,
            "diff": diff,
            "history_available": history_available,
            "history_error": history_error,
            "events": events,
            "event_cursor": cursor if event_available else None,
            "project_epoch": self.project_epoch,
            "monitor_epoch": self.monitor_epoch,
            "event_stream_available": event_available,
            "event_continuous": bool(
                event_available and not lost_events and not cursor_ahead and
                (same_monitor_epoch or legacy_same_session or baseline_start)
            ),
            "event_batch_complete": event_batch_complete,
            "lost_events": lost_events,
            "cursor_ahead": cursor_ahead,
            "identity": identity,
            "transactions": transactions,
        }
        self._last_resync_identity = {
            "client_id": self.client_id or "",
            "session_id": self.session_id or "",
            "project_epoch": self.project_epoch,
            "monitor_epoch": self.monitor_epoch,
        }
        self._previous_connection = None
        return result

    @property
    def negotiated_capabilities(self) -> dict[str, Any]:
        self.connect()
        return dict(self._negotiated_capabilities)

    @property
    def scope(self) -> dict[str, Any]:
        self.connect()
        return dict(self._scope)

    @property
    def method_versions(self) -> dict[str, int]:
        self.connect()
        return dict(self._method_versions)


    def reconnect(self) -> "DivisiClient":
        """Open a new gateway session with the same explicit identity and grant."""
        with self._lock:
            self.close()
            return self.connect()

    @property
    def methods(self) -> frozenset[str] | None:
        if self._sock is None:
            self.connect()
        return None if self._methods is None else frozenset(self._methods)

    def supports(self, method: str) -> bool | None:
        """Return advertised availability, or None when the server omitted discovery."""
        if self._sock is None:
            self.connect()
        return None if self._methods is None else method in self._methods

    def call(self, method: str, params: Mapping[str, Any] | None = None) -> Any:
        if not isinstance(method, str) or not method:
            raise ValueError("method must be a non-empty string")
        with self._lock:
            if self._sock is None:
                self.connect()
            response = self._exchange(method, dict(params or {}))
            if "error" in response:
                error = response["error"]
                error_data = error.get("data") if isinstance(error, dict) else None
                data = _without_inline_media(error_data, self._negotiated_capabilities, scope=self._scope)
                domain_code = data.get("code") if isinstance(data, dict) else None
                raise DivisiError(
                    str(error.get("message", "JSON-RPC error")) if isinstance(error, dict) else "JSON-RPC error",
                    code=domain_code if domain_code is not None else (error.get("code") if isinstance(error, dict) else None),
                    data=data,
                    rpc_code=error.get("code") if isinstance(error, dict) and isinstance(error.get("code"), int) else None,
                )
            return _without_inline_media(response.get("result"), self._negotiated_capabilities,
                                         scope=self._scope)

    def _exchange(self, method: str, params: Mapping[str, Any], *, handshake: bool = False) -> dict[str, Any]:
        if self._sock is None:
            raise DivisiError("gateway socket is not connected", code="NOT_CONNECTED")
        self._next_id += 1
        request_id = f"py-{self._next_id}"
        request = {"jsonrpc": "2.0", "id": request_id, "method": method, "params": dict(params)}
        try:
            wire = (json.dumps(request, ensure_ascii=False, separators=(",", ":")) + "\n").encode("utf-8")
            with self._send_lock:
                if not handshake:
                    self._inflight_id = request_id
                    self._cancelled_id = None
                self._sock.sendall(wire)
            raw = self._readline()
            response = json.loads(raw.decode("utf-8"))
        except (OSError, UnicodeError, json.JSONDecodeError) as exc:
            raise DivisiError(f"gateway transport/protocol failure: {exc}", code="TRANSPORT_ERROR") from exc
        finally:
            if not handshake:
                with self._send_lock:
                    if self._inflight_id == request_id:
                        self._inflight_id = None
                        self._cancelled_id = None
        if not isinstance(response, dict) or response.get("jsonrpc") != "2.0" or response.get("id") != request_id:
            raise DivisiError("gateway returned an invalid JSON-RPC response", code="INVALID_RESPONSE",
                              data=response)
        if "error" in response and handshake:
            error = response["error"]
            raise DivisiError(str(error.get("message", "handshake failed")),
                              code=(error.get("data", {}).get("code") if isinstance(error.get("data"), dict)
                                    else error.get("code")), data=error.get("data"),
                              rpc_code=error.get("code") if isinstance(error.get("code"), int) else None)
        return response

    def cancel_current(self) -> bool:
        """Cancel the current RPC through the gateway's standard JSON-RPC control notification."""
        with self._send_lock:
            if self._sock is None or self._inflight_id is None:
                return False
            if self._cancelled_id == self._inflight_id:
                return True
            request = {"jsonrpc": "2.0", "method": "$/cancelRequest",
                       "params": {"id": self._inflight_id}}
            try:
                wire = (json.dumps(request, separators=(",", ":")) + "\n").encode("utf-8")
                self._sock.sendall(wire)
            except OSError as exc:
                raise DivisiError(f"could not cancel gateway request: {exc}", code="TRANSPORT_ERROR") from exc
            self._cancelled_id = self._inflight_id
            return True

    def _readline(self) -> bytes:
        assert self._sock is not None
        while True:
            newline = self._buffer.find(b"\n")
            if newline >= 0:
                line = bytes(self._buffer[:newline])
                del self._buffer[:newline + 1]
                if not line:
                    continue
                return line
            if len(self._buffer) > self.max_frame_bytes:
                raise DivisiError("gateway response exceeds configured frame limit", code="FRAME_TOO_LARGE")
            chunk = self._sock.recv(min(65536, self.max_frame_bytes + 1 - len(self._buffer)))
            if not chunk:
                raise DivisiError("gateway closed the connection before a complete response", code="CONNECTION_CLOSED")
            self._buffer.extend(chunk)

    @staticmethod
    def _idem(key: str | None) -> str:
        if key is None:
            return uuid.uuid4().hex
        if not isinstance(key, str) or not key:
            raise ValueError("idempotency_key must be a non-empty string")
        if len(key) > 128:
            raise ValueError("idempotency_key must not exceed 128 characters")
        return key

    @staticmethod
    def _snapshot_params(*, branch: str | None, revision: str | None,
                         base_revision: str | None, transaction_id: str | None,
                         require_branch: bool) -> dict[str, str]:
        if require_branch and (not isinstance(branch, str) or not branch):
            raise ValueError("an explicit branch is required")
        if branch is not None and (not isinstance(branch, str) or not branch):
            raise ValueError("branch must be a non-empty string")
        if revision is not None and (not isinstance(revision, str) or not revision):
            raise ValueError("revision must be a non-empty string")
        if base_revision is not None or transaction_id is not None:
            if not isinstance(base_revision, str) or not base_revision or \
                    not isinstance(transaction_id, str) or not transaction_id:
                raise ValueError("preview requires both base_revision and transaction_id")
            if revision is not None:
                raise ValueError("a preview selector cannot include a committed revision")
            if not branch:
                raise ValueError("a preview selector requires an explicit branch")
        params: dict[str, str] = {}
        for key, value in (("branch", branch), ("revision", revision),
                           ("base_revision", base_revision), ("transaction_id", transaction_id)):
            if value is not None:
                params[key] = value
        return params

    def inspect(self, *, branch: str | None = None, revision: str | None = None,
                base_revision: str | None = None, transaction_id: str | None = None,
                object: str | None = None, id: str | None = None,
                fields: Sequence[str] | None = None,
                selectors: Sequence[Mapping[str, Any]] | None = None,
                offset: int = 0, limit: int = 100) -> Any:
        if isinstance(offset, bool) or not isinstance(offset, int) or offset < 0:
            raise ValueError("offset must be a non-negative integer")
        if isinstance(limit, bool) or not isinstance(limit, int) or not 1 <= limit <= 1000:
            raise ValueError("limit must be between 1 and 1000")
        params: dict[str, Any] = {"offset": offset, "limit": limit}
        params.update(self._snapshot_params(branch=branch, revision=revision,
                                            base_revision=base_revision,
                                            transaction_id=transaction_id,
                                            require_branch=False))
        if object is not None:
            params["object"] = object
        if id is not None:
            params["id"] = id
        if fields is not None:
            if isinstance(fields, str) or not isinstance(fields, Sequence):
                raise ValueError("fields must be a sequence of non-empty field paths")
            selected_fields = list(fields)
            if any(not isinstance(field, str) or not field for field in selected_fields):
                raise ValueError("fields must be a sequence of non-empty field paths")
            params["fields"] = selected_fields
        if selectors is not None:
            if isinstance(selectors, str) or not isinstance(selectors, Sequence) or \
                    len(selectors) > 1000 or any(not isinstance(selector, Mapping) for selector in selectors):
                raise ValueError("selectors must be up to 1000 History selector objects")
            params["selectors"] = [dict(selector) for selector in selectors]
        if object == "selection" and selectors is None:
            raise ValueError("inspect object 'selection' requires explicit History selectors")
        return self.call("inspect", params)

    def find(self, query: str | None = None, *, branch: str,
             revision: str | None = None, base_revision: str | None = None,
             transaction_id: str | None = None, entity: str | None = None,
             offset: int = 0, limit: int = 100) -> Any:
        params: dict[str, Any] = self._snapshot_params(
            branch=branch, revision=revision, base_revision=base_revision,
            transaction_id=transaction_id, require_branch=True,
        )
        if query is not None:
            if not isinstance(query, str):
                raise ValueError("query must be a string")
            params["query"] = query
        if entity is not None:
            if not isinstance(entity, str) or not entity:
                raise ValueError("entity must be a non-empty string")
            params["entity"] = entity
        if isinstance(offset, bool) or not isinstance(offset, int) or offset < 0:
            raise ValueError("offset must be a non-negative integer")
        if isinstance(limit, bool) or not isinstance(limit, int) or not 1 <= limit <= 1000:
            raise ValueError("limit must be between 1 and 1000")
        params.update({"offset": offset, "limit": limit})
        self._require_advertised("find")
        return self.call("find", params)

    def branch(self, name: str, *, from_revision: str | None = None,
               source_branch: str | None = None, private: bool = True,
               idempotency_key: str | None = None) -> Any:
        if not private:
            raise ValueError("external SDK branch creation is private by default; public branches require a trusted host client")
        p: dict[str, Any] = {"name": name, "private": True,
                             "idempotency_key": self._idem(idempotency_key)}
        if from_revision is not None: p["from_revision"] = from_revision
        if source_branch is not None: p["source_branch"] = source_branch
        return self.call("branch", p)

    def edit(self, branch: str, base_revision: str, ops: Sequence[Mapping[str, Any]], *,
             label: str = "Agent edit", idempotency_key: str | None = None) -> Any:
        if not branch:
            raise ValueError("edit requires an explicit candidate branch; main is never selected implicitly")
        return self.call("edit", {"branch": branch, "base_revision": base_revision,
                                   "idempotency_key": self._idem(idempotency_key),
                                   "label": label, "ops": list(ops)})

    def commit(self, branch: str, transaction_id: str, expected_head: str, *,
               idempotency_key: str | None = None) -> Any:
        if not branch:
            raise ValueError("commit requires an explicit branch")
        return self.call("commit", {"branch": branch, "transaction_id": transaction_id,
                                     "expected_head": expected_head,
                                     "idempotency_key": self._idem(idempotency_key)})

    def merge(self, source_branch: str, source_revision: str, target_branch: str,
              expected_head: str, *, base_revision: str | None = None,
              selections: Sequence[Mapping[str, Any]] | None = None,
              label: str | None = None, idempotency_key: str | None = None) -> Any:
        p: dict[str, Any] = {"source_branch": source_branch, "source_revision": source_revision,
                             "target_branch": target_branch, "expected_head": expected_head,
                             "idempotency_key": self._idem(idempotency_key)}
        if base_revision is not None: p["base_revision"] = base_revision
        if selections is not None: p["selections"] = list(selections)
        if label is not None: p["label"] = label
        return self.call("merge", p)

    def history(self, branch: str | None = None, *, offset: int = 0, limit: int = 100) -> Any:
        p: dict[str, Any] = {"offset": offset, "limit": limit}
        if branch is not None: p["branch"] = branch
        return self.call("history", p)

    def rewind(self, revision: str, *, name: str | None = None,
               idempotency_key: str | None = None) -> Any:
        p: dict[str, Any] = {"revision": revision, "idempotency_key": self._idem(idempotency_key)}
        if name is not None: p["name"] = name
        return self.call("rewind", p)

    def branches(self) -> Any:
        return self.call("branches")

    def diff(self, branch: str, base_revision: str, candidate_revision: str, *,
             offset: int = 0, limit: int = 100) -> Any:
        return self.call("diff", {"branch": branch, "base_revision": base_revision,
                                  "candidate_revision": candidate_revision,
                                  "offset": offset, "limit": limit})

    def undo(self, branch: str | None = None, *, idempotency_key: str | None = None) -> Any:
        params = {"branch": branch} if branch else {}
        params["idempotency_key"] = self._idem(idempotency_key)
        return self.call("undo", params)

    def redo(self, branch: str | None = None, *, idempotency_key: str | None = None) -> Any:
        params = {"branch": branch} if branch else {}
        params["idempotency_key"] = self._idem(idempotency_key)
        return self.call("redo", params)

    def listen(self, *, branch: str, revision: str | None = None, **options: Any) -> Any:
        return self._observe("listen", branch=branch, revision=revision, options=options)

    def observe(self, *, branch: str, revision: str | None = None, **options: Any) -> Any:
        return self._observe("observe", branch=branch, revision=revision, options=options)

    def analyze(self, *, branch: str, start_frame: int, end_frame: int,
                revision: str | None = None,
                signal: AnalysisSignal | Mapping[str, Any] = AnalysisSignal(),
                include_reference: bool | None = None, channel: str = "stereo",
                sample_rate: int | None = None, gain_db: float | None = None,
                format: str = "float32", outputs: Sequence[str] | None = None,
                views: Sequence[str] | None = None, taps: Sequence[str] | None = None,
                tap_preview_points: int = 0, analysis: Mapping[str, Any] | None = None,
                width: int | None = None, height: int | None = None,
                seed: int | None = None, idempotency_key: str | None = None) -> Any:
        """Analyze one authorized snapshot; offline Graph taps share this job/window."""
        if not isinstance(branch, str) or not branch:
            raise ValueError("analyze requires an explicit branch for Python sessions")
        if revision is not None and (not isinstance(revision, str) or not revision):
            raise ValueError("revision must be a non-empty string when provided")
        _validate_frame_window(start_frame, end_frame, required=True)
        params: dict[str, Any] = {"branch": branch}
        if revision is not None:
            params["revision"] = revision
        params.update(_offline_options(
            signal=signal, channel=channel, format=format, include_reference=include_reference,
            sample_rate=sample_rate, gain_db=gain_db, outputs=outputs, views=views,
            taps=taps, tap_preview_points=tap_preview_points, analysis=analysis,
            width=width, height=height, seed=seed,
        ))
        _validate_analysis_duration(start_frame, end_frame, sample_rate)
        params["start_frame"] = start_frame
        params["end_frame"] = end_frame
        params["idempotency_key"] = self._idem(idempotency_key)
        self._require_observation_media(outputs=outputs, views=views)
        self._require_advertised("analyze")
        return self.call("analyze", params)

    def _require_observation_media(self, *, outputs: Sequence[str] | None,
                                   views: Sequence[str] | None) -> None:
        capabilities = self.negotiated_capabilities
        scope = self.scope
        if outputs and "audio" in outputs and not _media_modality_allowed(capabilities, scope, "audio/wav"):
            raise DivisiError("audio output was not negotiated or authorized", code="CAPABILITY_MISSING",
                              data={"capability": "audio"})
        if views and not _media_modality_allowed(capabilities, scope, "image/png"):
            raise DivisiError("view images were not negotiated or authorized", code="CAPABILITY_MISSING",
                              data={"capability": "image"})

    def tap_start(self, *, branch: str, revision: str, source_id: str,
                  duration_ms: int, idempotency_key: str | None = None) -> Any:
        if any(not isinstance(value, str) or not value for value in (branch, revision, source_id)):
            raise ValueError("tap.start requires non-empty branch, revision, and source_id")
        if isinstance(duration_ms, bool) or not isinstance(duration_ms, int) or not 1 <= duration_ms <= 5000:
            raise ValueError("duration_ms must be between 1 and 5000")
        self._require_live_tap()
        return self.call("tap.start", {
            "branch": branch, "revision": revision, "source_id": source_id,
            "duration_ms": duration_ms, "idempotency_key": self._idem(idempotency_key),
        })

    def tap_poll(self, tap_id: str, *, offset: int = 0, limit: int = 1024) -> Any:
        if not tap_id:
            raise ValueError("tap.poll requires tap_id")
        if isinstance(offset, bool) or not isinstance(offset, int) or not 0 <= offset <= 262_144:
            raise ValueError("tap sample offset must be between 0 and 262144")
        if isinstance(limit, bool) or not isinstance(limit, int) or not 1 <= limit <= 4096:
            raise ValueError("tap.poll limit must be between 1 and 4096")
        self._require_live_tap()
        return self.call("tap.poll", {"tap_id": tap_id, "offset": offset, "limit": limit})

    def tap_cancel(self, tap_id: str) -> Any:
        if not tap_id:
            raise ValueError("tap.cancel requires tap_id")
        self._require_live_tap()
        return self.call("tap.cancel", {"tap_id": tap_id})

    def _require_live_tap(self) -> None:
        if not self.negotiated_capabilities.get("audio", False):
            raise DivisiError("realtime tap audio was not negotiated", code="CAPABILITY_MISSING",
                              data={"capability": "audio"})
        if self.scope and not self.scope.get("shared_monitor", False):
            raise DivisiError("realtime tap requires a shared-monitor grant", code="PERMISSION_DENIED")
        if self.scope and not self.scope.get("audio_media_allowed", False):
            raise DivisiError("realtime tap requires audio media scope", code="PERMISSION_DENIED")
        if self._methods is not None and not {"tap.start", "tap.poll", "tap.cancel"} <= self._methods:
            raise DivisiError("LiveInspector tap is not available for this client",
                              code="METHOD_NOT_AVAILABLE", data={"method": "tap"})

    def _observe(self, method: str, *, branch: str, revision: str | None,
                 options: Mapping[str, Any]) -> Any:
        if not isinstance(branch, str) or not branch:
            raise ValueError(f"{method} requires an explicit non-empty branch")
        if revision is not None and (not isinstance(revision, str) or not revision):
            raise ValueError("revision must be a non-empty string when provided")
        normalized = _normalize_observation_aliases(method, options)
        params = {"branch": branch, **normalized}
        if revision is not None:
            params["revision"] = revision
        self._require_advertised(method)
        return self.call(method, params)


    def observation_status(self, observation_id: str) -> Any:
        return self.call("observation.status", {"observation_id": observation_id})

    def observation_get(self, observation_id: str) -> Any:
        return self.call("observation.get", {"observation_id": observation_id})

    def observation_cancel(self, observation_id: str) -> Any:
        return self.call("observation.cancel", {"observation_id": observation_id})

    def monitor(self, *, after_sequence: int | None = None, limit: int = 100) -> Any:
        p: dict[str, Any] = {"limit": limit}
        if after_sequence is not None:
            p["after_sequence"] = after_sequence
        return self.call("gateway.monitor.poll", p)

    def media_chunk(self, job_id: str, artifact_id: str, *, offset: int = 0,
                    max_bytes: int = _MAX_MEDIA_CHUNK_BYTES) -> MediaArtifactChunk:
        """Fetch one bounded Base64 artifact chunk after explicit inline opt-in."""
        if not job_id or not artifact_id:
            raise ValueError("job_id and artifact_id must be non-empty")
        if isinstance(offset, bool) or not isinstance(offset, int) or offset < 0:
            raise ValueError("offset must be a non-negative integer")
        if isinstance(max_bytes, bool) or not isinstance(max_bytes, int) or not 1 <= max_bytes <= _MAX_MEDIA_CHUNK_BYTES:
            raise ValueError("max_bytes must be between 1 and 524288")
        capabilities = self.negotiated_capabilities
        scope = self.scope
        if not capabilities.get("inline_media", False) or not _scope_allows_media(scope, "inline_media_allowed"):
            raise DivisiError("inline artifact chunks were not negotiated or authorized",
                              code="CAPABILITY_MISSING", data={"capability": "inline_media"})
        if not (_media_modality_allowed(capabilities, scope, "audio/wav") or
                _media_modality_allowed(capabilities, scope, "image/png")):
            raise DivisiError("no audio or image modality was negotiated for inline chunks",
                              code="CAPABILITY_MISSING", data={"capability": "audio_or_image"})
        if self.supports("media.chunk") is False:
            raise DivisiError("media chunk reader is not advertised by this gateway",
                              code="METHOD_NOT_AVAILABLE", data={"method": "media.chunk"})
        result = self.call("media.chunk", {"job_id": job_id, "artifact_id": artifact_id,
                                           "offset": offset, "max_bytes": max_bytes})
        if not isinstance(result, dict):
            raise DivisiError("media.chunk returned a non-object result", code="INVALID_RESPONSE")
        mime_type = result.get("mime_type")
        if not isinstance(mime_type, str):
            raise DivisiError("media chunk MIME type is invalid", code="INVALID_RESPONSE")
        normalized_mime = mime_type.lower()
        if not _media_modality_allowed(capabilities, scope, normalized_mime):
            modality = "audio" if normalized_mime.startswith("audio/") else (
                "image" if normalized_mime.startswith("image/") else None)
            if modality is None:
                raise DivisiError("media chunk MIME type is not an audio or image artifact",
                                  code="INVALID_RESPONSE")
            raise DivisiError(f"{modality} chunks were not negotiated or authorized",
                              code="CAPABILITY_MISSING", data={"capability": modality})
        encoded = result.get("data_base64")
        if not isinstance(encoded, str):
            raise DivisiError("media chunk payload was withheld by negotiated capabilities",
                              code="CAPABILITY_MISSING", data={
                                  "capability": "audio_or_image",
                                  "response": {key: value for key, value in result.items()
                                               if key != "data_base64"},
                              })
        if len(encoded) > 4 * ((max_bytes + 2) // 3):
            raise DivisiError("media chunk Base64 length exceeds the requested bound",
                              code="INVALID_RESPONSE")
        try:
            data = base64.b64decode(encoded, validate=True)
        except (ValueError, binascii.Error):
            raise DivisiError("media chunk contains invalid Base64", code="INVALID_RESPONSE") from None

        def integer(name: str) -> int:
            value = result.get(name)
            if isinstance(value, bool) or not isinstance(value, int) or value < 0:
                raise DivisiError(f"media chunk field {name} is invalid", code="INVALID_RESPONSE")
            return value

        if result.get("job_id") != job_id or result.get("artifact_id") != artifact_id or \
                integer("offset") != offset:
            raise DivisiError("media chunk identity or offset does not match the request",
                              code="INVALID_RESPONSE")
        digest = result.get("sha256")
        done = result.get("done")
        chunk_bytes = integer("chunk_bytes")
        total_bytes = integer("total_bytes")
        next_offset = integer("next_offset")
        if not isinstance(digest, str) or len(digest) != 64 or \
                any(char not in "0123456789abcdefABCDEF" for char in digest):
            raise DivisiError("media chunk metadata is invalid", code="INVALID_RESPONSE")
        if not isinstance(done, bool) or chunk_bytes != len(data) or chunk_bytes > max_bytes or \
                next_offset != offset + chunk_bytes or next_offset > total_bytes or \
                (done and next_offset != total_bytes) or (not done and next_offset >= total_bytes) or \
                (not done and chunk_bytes == 0):
            raise DivisiError("media chunk bounds are inconsistent", code="INVALID_RESPONSE")
        if base64.b64encode(data).decode("ascii") != encoded:
            raise DivisiError("media chunk Base64 is not canonical", code="INVALID_RESPONSE")
        if done and offset == 0 and hashlib.sha256(data).hexdigest() != digest.lower():
            raise DivisiError("complete media chunk SHA-256 verification failed", code="HASH_MISMATCH")
        return MediaArtifactChunk(job_id, artifact_id, offset, chunk_bytes, total_bytes,
                                  mime_type, digest.lower(), data, done, next_offset)

    def iter_media_artifact(self, job_id: str, artifact_id: str, *,
                            max_bytes: int = _MAX_MEDIA_CHUNK_BYTES,
                            max_total_bytes: int = 512 * 1024 * 1024) -> Iterator[MediaArtifactChunk]:
        """Stream chunks and verify the repeated full-artifact SHA-256 on exhaustion."""
        if isinstance(max_total_bytes, bool) or not isinstance(max_total_bytes, int) or max_total_bytes < 0:
            raise ValueError("max_total_bytes must be a non-negative integer")
        offset = 0
        digest = hashlib.sha256()
        artifact_sha256: str | None = None
        total_bytes: int | None = None
        mime_type: str | None = None
        while True:
            chunk = self.media_chunk(job_id, artifact_id, offset=offset, max_bytes=max_bytes)
            if total_bytes is None:
                total_bytes = chunk.total_bytes
                artifact_sha256 = chunk.sha256
                mime_type = chunk.mime_type
                if total_bytes > max_total_bytes:
                    raise DivisiError("artifact exceeds the client download limit", code="RESOURCE_LIMIT",
                                      data={"total_bytes": total_bytes, "max_total_bytes": max_total_bytes})
            elif (chunk.total_bytes != total_bytes or chunk.sha256 != artifact_sha256 or
                  chunk.mime_type != mime_type):
                raise DivisiError("media chunk metadata changed during artifact download",
                                  code="INVALID_RESPONSE")
            digest.update(chunk.data)
            offset = chunk.next_offset
            yield chunk
            if chunk.done:
                if digest.hexdigest() != artifact_sha256:
                    raise DivisiError("artifact SHA-256 verification failed", code="HASH_MISMATCH")
                return

    def read_media_artifact(self, job_id: str, artifact_id: str, *,
                            max_bytes: int = _MAX_MEDIA_CHUNK_BYTES,
                            max_total_bytes: int = 512 * 1024 * 1024) -> bytes:
        """Collect a verified artifact only on explicit opt-in, with a bounded size."""
        return b"".join(chunk.data for chunk in self.iter_media_artifact(
            job_id, artifact_id, max_bytes=max_bytes, max_total_bytes=max_total_bytes))


    def focus(self, *, branch: str, revision: str, start_frame: int,
              end_frame: int, track_id: str | None = None) -> Any:
        """Publish an explicit shared-monitor attention range; never changes transport."""
        if any(not isinstance(value, str) or not value for value in (branch, revision)):
            raise ValueError("focus requires an explicit branch and revision")
        _validate_frame_window(start_frame, end_frame, required=True)
        if track_id is not None and (not isinstance(track_id, str) or not track_id):
            raise ValueError("track_id must be non-empty when provided")
        if self.scope and not self.scope.get("shared_monitor", False):
            raise DivisiError("explicit focus publishing requires a shared-monitor grant",
                              code="PERMISSION_DENIED")
        params: dict[str, Any] = {
            "branch": branch, "revision": revision,
            "start_frame": start_frame, "end_frame": end_frame,
        }
        if track_id is not None:
            params["track_id"] = track_id
        if self.supports("gateway.focus") is False:
            raise DivisiError("explicit focus publishing is not granted by this gateway",
                              code="METHOD_NOT_AVAILABLE", data={"method": "gateway.focus"})
        return self.call("gateway.focus", params)

    def render(self, *, branch: str, start_frame: int, end_frame: int, name: str,
               revision: str | None = None, mix: bool | None = None,
               stems: str | None = None, buses: bool | None = None,
               returns: bool | None = None, midi: bool | None = None,
               track_ids: Sequence[str] | None = None,
               tail: Mapping[str, Any] | None = None,
               idempotency_key: str | None = None) -> Any:
        """Request a grant-authorized export; destination paths stay gateway-owned."""
        if not isinstance(branch, str) or not branch or not isinstance(name, str) or \
                not name or name in {".", ".."} or "/" in name or "\\" in name or "\0" in name:
            raise ValueError("render requires branch and a safe one-component name")
        if revision is not None and (not isinstance(revision, str) or not revision):
            raise ValueError("revision must be a non-empty string when provided")
        _validate_frame_window(start_frame, end_frame, required=True)
        if stems is not None and (not isinstance(stems, str) or stems not in {"dry", "wet", "both"}):
            raise ValueError("stems must be dry, wet, or both")
        params: dict[str, Any] = {
            "branch": branch, "start_frame": start_frame, "end_frame": end_frame,
            "name": name, "idempotency_key": self._idem(idempotency_key),
        }
        if revision is not None:
            params["revision"] = revision
        if stems is not None:
            params["stems"] = stems
        for key, value in (("mix", mix), ("buses", buses), ("returns", returns), ("midi", midi)):
            if value is not None:
                if not isinstance(value, bool):
                    raise ValueError(f"{key} must be a boolean")
                params[key] = value
        if track_ids is not None:
            if isinstance(track_ids, str):
                raise ValueError("track_ids must be a sequence, not a string")
            selected = list(track_ids)
            if any(not isinstance(item, str) or not item for item in selected):
                raise ValueError("track_ids must contain non-empty track IDs")
            if len(set(selected)) != len(selected):
                raise ValueError("track_ids must be unique")
            params["track_ids"] = selected
        if tail is not None:
            if not isinstance(tail, Mapping):
                raise ValueError("tail must be an object")
            allowed_tail = {"mode", "frames", "max_frames", "threshold_db", "quiet_frames"}
            mode = tail.get("mode")
            if set(tail) - allowed_tail or not isinstance(mode, str) or \
                    mode not in {"none", "fixed_frames", "below_threshold"}:
                raise ValueError("tail contains unsupported settings or mode")
            for key in ("frames", "max_frames", "quiet_frames"):
                value = tail.get(key)
                if value is not None and (isinstance(value, bool) or not isinstance(value, int) or value < 0):
                    raise ValueError(f"tail.{key} must be a non-negative integer")
            threshold = tail.get("threshold_db")
            if threshold is not None and (isinstance(threshold, bool) or
                                          not isinstance(threshold, (int, float)) or
                                          not math.isfinite(float(threshold))):
                raise ValueError("tail.threshold_db must be finite")
            params["tail"] = dict(tail)
        self._require_advertised("render")
        return self.call("render", params)

    def execute(self, *, branch: str, base_revision: str, source: str,
                context: Any = None, idempotency_key: str | None = None) -> Any:
        """Ask the authorized sandbox for proposals only; this never stages or commits."""
        if not isinstance(branch, str) or not branch or not isinstance(base_revision, str) or \
                not base_revision or not isinstance(source, str):
            raise ValueError("execute requires branch, base_revision, and source")
        try:
            source_size = len(source.encode("utf-8"))
        except UnicodeEncodeError:
            raise ValueError("execute source must be valid UTF-8 text") from None
        if source_size > 16 * 1024:
            raise ValueError("execute source exceeds 16 KiB")
        params: dict[str, Any] = {
            "branch": branch, "base_revision": base_revision, "source": source,
            "idempotency_key": self._idem(idempotency_key),
        }
        if context is not None:
            if not isinstance(context, dict):
                raise ValueError("execute context must be a JSON object")
            try:
                encoded_context = json.dumps(context, ensure_ascii=False, separators=(",", ":"),
                                             allow_nan=False).encode("utf-8")
            except (TypeError, ValueError, RecursionError, UnicodeEncodeError):
                raise ValueError("execute context must be JSON-serializable") from None
            if len(encoded_context) > 256 * 1024:
                raise ValueError("execute context exceeds 256 KiB")
            stack: list[tuple[Any, int]] = [(context, 1)]
            nodes = 0
            while stack:
                item, depth = stack.pop()
                nodes += 1
                if depth > 32 or nodes > 10_000:
                    raise ValueError("execute context exceeds its depth or node limit")
                if isinstance(item, dict):
                    if any(not isinstance(key, str) for key in item):
                        raise ValueError("execute context object keys must be strings")
                    stack.extend((value, depth + 1) for value in item.values())
                elif isinstance(item, (list, tuple)):
                    stack.extend((value, depth + 1) for value in item)
                elif not (item is None or isinstance(item, (str, bool, int, float))):
                    raise ValueError("execute context must contain only JSON values")
            params["context"] = context
        self._require_advertised("execute")
        return self.call("execute", params)

    def compare(self, members: Sequence[CompareMember | Mapping[str, Any]], *,
                start_frame: int, end_frame: int,
                signal: AnalysisSignal | Mapping[str, Any] = AnalysisSignal(),
                include_reference: bool | None = None, channel: str = "stereo",
                sample_rate: int | None = None, gain_db: float | None = None,
                format: str = "float32", outputs: Sequence[str] | None = None,
                views: Sequence[str] | None = None, taps: Sequence[str] | None = None,
                tap_preview_points: int = 0, analysis: Mapping[str, Any] | None = None,
                width: int | None = None, height: int | None = None,
                seed: int | None = None, match: Mapping[str, Any] | None = None,
                difference: Mapping[str, Any] | None = None,
                idempotency_key: str | None = None) -> Any:
        """Compare 2–3 authorized immutable revisions; never guesses an audition or edit."""
        if isinstance(members, (str, bytes, Mapping)) or not isinstance(members, Sequence) or \
                not 2 <= len(members) <= 3:
            raise ValueError("compare requires 2..3 committed or staged-preview members")
        normalized_members: list[dict[str, str]] = []
        for member in members:
            if isinstance(member, CompareMember):
                normalized_members.append(member.as_params())
                continue
            if not isinstance(member, Mapping) or set(member) - {
                    "branch", "revision", "base_revision", "transaction_id"}:
                raise ValueError("compare members accept branch/revision or branch/base_revision/transaction_id")
            normalized_members.append(CompareMember(
                branch=member.get("branch"),
                revision=member.get("revision"),
                base_revision=member.get("base_revision"),
                transaction_id=member.get("transaction_id"),
            ).as_params())
        _validate_frame_window(start_frame, end_frame, required=True)
        params: dict[str, Any] = {
            "members": normalized_members, "start_frame": start_frame, "end_frame": end_frame,
            "idempotency_key": self._idem(idempotency_key),
        }
        params.update(_offline_options(
            signal=signal, channel=channel, format=format, include_reference=include_reference,
            sample_rate=sample_rate, gain_db=gain_db, outputs=outputs, views=views,
            taps=taps, tap_preview_points=tap_preview_points, analysis=analysis,
            width=width, height=height, seed=seed,
        ))
        _validate_analysis_duration(start_frame, end_frame, sample_rate)
        if match is not None:
            allowed_match = {"enabled", "true_peak_ceiling_dbtp", "silence_gate_lufs", "minimum_window_ms"}
            if not isinstance(match, Mapping) or set(match) - allowed_match or \
                    "enabled" not in match or not isinstance(match["enabled"], bool):
                raise ValueError("match requires a boolean enabled setting and supported options")
            for key in ("true_peak_ceiling_dbtp", "silence_gate_lufs"):
                value = match.get(key)
                if value is not None and (isinstance(value, bool) or
                                          not isinstance(value, (int, float)) or
                                          not math.isfinite(float(value))):
                    raise ValueError(f"match.{key} must be a finite number")
            value = match.get("minimum_window_ms")
            if value is not None and (isinstance(value, bool) or
                                      not isinstance(value, int) or not 1 <= value <= 10_000):
                raise ValueError("match.minimum_window_ms must be in 1..10000")
            params["match"] = dict(match)
        if difference is not None:
            allowed_difference = {
                "reference_index", "candidate_index", "reference_start_frame",
                "candidate_start_frame", "frame_count", "candidate_gain", "sign",
            }
            required_difference = allowed_difference
            if not isinstance(difference, Mapping) or set(difference) - allowed_difference or \
                    required_difference - set(difference):
                raise ValueError("difference requires all supported comparison settings")
            for key in ("reference_index", "candidate_index", "reference_start_frame",
                        "candidate_start_frame", "frame_count"):
                value = difference[key]
                minimum = 1 if key == "frame_count" else 0
                if isinstance(value, bool) or not isinstance(value, int) or value < minimum:
                    raise ValueError(f"difference.{key} is out of range")
            if difference["reference_index"] >= len(normalized_members) or \
                    difference["candidate_index"] >= len(normalized_members) or \
                    difference["reference_index"] == difference["candidate_index"]:
                raise ValueError("difference member indices must select distinct compare members")
            gain = difference["candidate_gain"]
            if isinstance(gain, bool) or not isinstance(gain, (int, float)) or \
                    not math.isfinite(float(gain)) or not 0 <= gain <= 4:
                raise ValueError("difference.candidate_gain must be in 0..4")
            reference_start = difference["reference_start_frame"]
            candidate_start = difference["candidate_start_frame"]
            frame_count = difference["frame_count"]
            if reference_start < start_frame or candidate_start < start_frame or \
                    reference_start > end_frame or candidate_start > end_frame or \
                    frame_count > end_frame - reference_start or frame_count > end_frame - candidate_start:
                raise ValueError("difference offsets and frame_count must fit the selected window")
            if not isinstance(difference["sign"], str) or \
                    difference["sign"] not in {"reference_minus_candidate", "candidate_minus_reference"}:
                raise ValueError("difference.sign must be a supported comparison direction")
            params["difference"] = dict(difference)
        self._require_observation_media(outputs=outputs, views=views)
        self._require_advertised("compare")
        return self.call("compare", params)

    def _require_advertised(self, method: str) -> None:
        if self.supports(method) is False:
            raise DivisiError(f"{method} is not advertised by this gateway",
                              code="METHOD_NOT_AVAILABLE", data={"method": method})
    def request(self, method: str, params: Mapping[str, Any] | None = None) -> Any:
        """Call a method and attach a client-session idempotency key to submissions."""
        request_params = dict(params or {})
        if method in {"branch", "edit", "commit", "merge", "rewind", "undo", "redo",
                      "analyze", "compare", "render", "execute", "tap.start"}:
            key = request_params.get("idempotency_key")
            if key is None:
                request_params["idempotency_key"] = uuid.uuid4().hex
            elif not isinstance(key, str) or not key:
                raise ValueError("idempotency_key must be a non-empty string")
            elif len(key) > 128:
                raise ValueError("idempotency_key must not exceed 128 characters")
        return self.call(method, request_params)

    def raw(self, method: str, params: Mapping[str, Any] | None = None) -> Any:
        """Call another gateway/session method without changing its contract."""
        return self.call(method, params)


Client = DivisiClient
__all__ = [
    "AnalysisSignal", "Client", "CompareMember", "DivisiClient", "DivisiError",
    "MediaArtifactChunk", "MediaReference",
]
