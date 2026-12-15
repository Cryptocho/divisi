"""MCP 2025-11-25 stdio bridge over Divisi's local gateway."""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys
import time
from dataclasses import dataclass
from typing import Any, Mapping, Sequence

from .sdk import (
    DivisiClient, DivisiError, _media_modality_allowed, _scope_allows_media,
    _without_inline_media, read_grant_file,
)


MCP_PROTOCOL_VERSION = "2025-11-25"
_SUPPORTED_PROTOCOLS = {"2024-11-05", "2025-03-26", "2025-06-18", MCP_PROTOCOL_VERSION}
_MAX_LINE = 8 * 1024 * 1024
_POLL_INTERVAL = 0.2
_JOB_TIMEOUT = 15 * 60


@dataclass
class _ActiveRequest:
    request_id: Any
    progress_token: str | int | None = None
    cancelled: bool = False
    response_sent: bool = False
    observation_id: str | None = None
    cancel_started: bool = False
    progress_value: float = 0.0


def _id_key(value: Any) -> str:
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def _schema(properties: Mapping[str, Any] | None = None, required: Sequence[str] = (), *,
            additional: bool = False) -> dict[str, Any]:
    return {"type": "object", "properties": dict(properties or {}),
            "required": list(required), "additionalProperties": additional}

_STRING = {"type": "string"}
_INT = {"type": "integer", "minimum": 0}
_UINT64 = {"type": "integer", "minimum": 0, "maximum": 18446744073709551615}
_JSON = {}

_NONEMPTY = {"type": "string", "minLength": 1}
_IDEMPOTENCY_KEY = {"type": "string", "minLength": 1, "maxLength": 128}
_PROBE_ID = {"type": "string", "minLength": 1, "maxLength": 256}
_ANALYSIS_SIGNAL = {"oneOf": [
    _schema({"kind": {"const": "master"}}, ("kind",)),
    _schema({"kind": {"const": "track"}, "track_id": _NONEMPTY,
             "solo": {"type": "boolean"}}, ("kind", "track_id", "solo")),
    _schema({"kind": {"const": "track"},
             "track_ids": {"type": "array", "minItems": 1, "maxItems": 64,
                           "uniqueItems": True, "items": _NONEMPTY},
             "solo": {"const": True}}, ("kind", "track_ids", "solo")),
    _schema({"kind": {"const": "bus"}, "bus_id": _NONEMPTY,
             "solo": {"type": "boolean"}}, ("kind", "bus_id", "solo")),
    _schema({"kind": {"const": "device"}, "device_id": _NONEMPTY,
             "stage": {"type": "string", "enum": ["before", "after"]},
             "solo": {"type": "boolean"}}, ("kind", "device_id", "stage", "solo")),
    _schema({"kind": {"const": "probe"}, "probe_id": _PROBE_ID}, ("kind", "probe_id")),
]}
_ANALYSIS_PROPERTIES: dict[str, Any] = {
    "signal": _ANALYSIS_SIGNAL,
    "idempotency_key": _IDEMPOTENCY_KEY,
    "start_frame": _INT, "end_frame": _INT,
    "include_reference": {"type": "boolean"},
    "channel": {"type": "string", "enum": ["stereo", "left", "right", "mid", "side"]},
    "sample_rate": {"type": "integer", "minimum": 8000, "maximum": 96000},
    "gain_db": {"type": "number", "minimum": -60, "maximum": 12},
    "format": {"type": "string", "enum": ["float32", "pcm16", "pcm24", "pcm32"]},
    "outputs": {"type": "array", "items": {"type": "string",
        "enum": ["audio", "metrics", "routing", "envelope", "midi", "automation"]}},
    "views": {"type": "array", "items": {"type": "string",
        "enum": ["waveform", "spectrum", "spectrogram", "phase", "piano_roll",
                 "automation", "device_chain", "mixer"]}},
    "taps": {"type": "array", "maxItems": 16, "items": _PROBE_ID},
    "tap_preview_points": {"type": "integer", "minimum": 0, "maximum": 512},
    "analysis": _schema({
        "fft_size": {"type": "integer", "minimum": 256, "maximum": 32768},
        "fft_hop_size": {"type": "integer", "minimum": 1, "maximum": 32768},
        "level_window_ms": {"type": "integer", "minimum": 1, "maximum": 10000},
    }),
    "width": {"type": "integer", "minimum": 320, "maximum": 4096},
    "height": {"type": "integer", "minimum": 200, "maximum": 4096},
    "seed": _UINT64,
}
_COMPARE_MEMBER = {"oneOf": [
    _schema({"branch": _NONEMPTY, "revision": _NONEMPTY}, ("branch", "revision")),
    _schema({"branch": _NONEMPTY, "base_revision": _NONEMPTY,
             "transaction_id": _NONEMPTY}, ("branch", "base_revision", "transaction_id")),
]}
_COMPARE_PROPERTIES = dict(_ANALYSIS_PROPERTIES)
_COMPARE_PROPERTIES.update({
    "members": {"type": "array", "minItems": 2, "maxItems": 3, "items": _COMPARE_MEMBER},
    "match": _schema({
        "enabled": {"type": "boolean"},
        "true_peak_ceiling_dbtp": {"type": "number"},
        "silence_gate_lufs": {"type": "number"},
        "minimum_window_ms": {"type": "integer", "minimum": 1, "maximum": 10000},
    }, ("enabled",)),
    "difference": _schema({
        "reference_index": _INT, "candidate_index": _INT,
        "reference_start_frame": _INT, "candidate_start_frame": _INT,
        "frame_count": {"type": "integer", "minimum": 1},
        "candidate_gain": {"type": "number", "minimum": 0, "maximum": 4},
        "sign": {"type": "string", "enum": ["reference_minus_candidate", "candidate_minus_reference"]},
    }, ("reference_index", "candidate_index", "reference_start_frame",
        "candidate_start_frame", "frame_count", "candidate_gain", "sign")),
})
_RENDER_SCHEMA = _schema({
    "branch": _NONEMPTY, "revision": _NONEMPTY, "idempotency_key": _IDEMPOTENCY_KEY,
    "start_frame": _INT, "end_frame": _INT, "name": _NONEMPTY,
    "mix": {"type": "boolean"}, "stems": {"type": "string", "enum": ["dry", "wet", "both"]},
    "buses": {"type": "boolean"}, "returns": {"type": "boolean"}, "midi": {"type": "boolean"},
    "track_ids": {"type": "array", "items": _NONEMPTY},
    "tail": _schema({
        "mode": {"type": "string", "enum": ["none", "fixed_frames", "below_threshold"]},
        "frames": _INT, "max_frames": _INT, "threshold_db": {"type": "number"},
        "quiet_frames": _INT,
    }, ("mode",)),
}, ("branch", "start_frame", "end_frame", "name"))
_LISTEN_PROPERTIES = {
    "branch": _NONEMPTY, "revision": _NONEMPTY,
    "signal": {"type": "string", "enum": ["master", "track", "tracks", "solo", "bus", "device", "tap"]},
    "track_id": _NONEMPTY, "track_ids": {"type": "array", "minItems": 1, "maxItems": 64,
                                           "uniqueItems": True, "items": _NONEMPTY},
    "solo": {"type": "boolean"}, "bus_id": _NONEMPTY, "device_id": _NONEMPTY,
    "tap_id": _NONEMPTY, "stage": {"type": "string", "enum": ["before", "after"]},
    "start_frame": {"type": "integer", "minimum": 0, "maximum": 57600000},
    "start_seconds": {"type": "number", "minimum": 0, "maximum": 600},
    "duration_seconds": {"type": "number", "exclusiveMinimum": 0, "maximum": 30},
    "sample_rate": {"type": "integer", "minimum": 8000, "maximum": 96000},
    "gain_db": {"type": "number", "minimum": -60, "maximum": 12},
    "format": {"type": "string", "enum": ["float32", "pcm16", "pcm24", "pcm32"]},
    "include_reference": {"type": "boolean"},
    "channel": {"type": "string", "enum": ["stereo", "left", "right", "mid", "side", "mono"]},
    "duration_ms": {"type": "number", "exclusiveMinimum": 0, "maximum": 30000, "deprecated": True,
                    "description": "Legacy alias for duration_seconds; do not combine both."},
    "end_frame": {"type": "integer", "minimum": 0, "deprecated": True,
                  "description": "Legacy alias; requires start_frame and explicit sample_rate."},
    "channels": {"oneOf": [
        {"type": "string", "enum": ["stereo", "left", "right", "mid", "side", "mono"]},
        {"type": "array", "minItems": 1, "maxItems": 1,
         "items": {"type": "string", "enum": ["stereo", "left", "right", "mid", "side", "mono"]}},
    ], "deprecated": True, "description": "Legacy alias; exactly one value maps to channel."},
}
_OBSERVE_PROPERTIES = {
    "branch": _NONEMPTY, "revision": _NONEMPTY,
    "view": {"type": "string", "enum": ["arrangement"]},
    "width": {"type": "integer", "minimum": 320, "maximum": 4096},
    "height": {"type": "integer", "minimum": 200, "maximum": 4096},
    "start_beat": {"type": "number", "minimum": 0},
    "duration_beats": {"type": "number", "exclusiveMinimum": 0, "maximum": 1024},
    "sample_rate": {"type": "integer", "minimum": 8000, "maximum": 96000},
    "start": {"type": "number", "minimum": 0, "deprecated": True,
              "description": "Legacy beat-position alias; requires end and conflicts with canonical timing."},
    "end": {"type": "number", "exclusiveMinimum": 0, "deprecated": True,
            "description": "Legacy beat-position alias; requires start and conflicts with canonical timing."},
}
_LISTEN_SELECTOR_FIELDS = ("track_id", "track_ids", "bus_id", "device_id", "tap_id", "solo", "stage")


def _listen_selector_guard(signal: str, required: Sequence[str],
                           permitted: Sequence[str]) -> dict[str, Any]:
    forbidden = [key for key in _LISTEN_SELECTOR_FIELDS if key not in permitted]
    then: dict[str, Any] = {"required": list(required)}
    if forbidden:
        then["not"] = {"anyOf": [{"required": [key]} for key in forbidden]}
    return {
        "if": {"properties": {"signal": {"const": signal}}, "required": ["signal"]},
        "then": then,
    }


_LISTEN_SCHEMA = _schema(_LISTEN_PROPERTIES, ("branch",))
_LISTEN_SCHEMA["allOf"] = [
    _listen_selector_guard("master", (), ()),
    _listen_selector_guard("track", ("track_id",), ("track_id", "solo")),
    _listen_selector_guard("tracks", ("track_ids",), ("track_ids", "solo")),
    _listen_selector_guard("solo", ("track_ids",), ("track_ids", "solo")),
    _listen_selector_guard("bus", ("bus_id",), ("bus_id", "solo")),
    _listen_selector_guard("device", ("device_id",), ("device_id", "solo", "stage")),
    _listen_selector_guard("tap", ("tap_id",), ("tap_id", "stage")),
    {"if": {"not": {"required": ["signal"]}},
     "then": {"not": {"anyOf": [{"required": [key]} for key in _LISTEN_SELECTOR_FIELDS]}}},
    {"if": {"properties": {"signal": {"enum": ["tracks", "solo"]}}, "required": ["signal"]},
     "then": {"properties": {"solo": {"const": True}}}},
    {"not": {"required": ["start_frame", "start_seconds"]}},
    {"not": {"required": ["channel", "channels"]}},
    {"not": {"required": ["duration_ms", "duration_seconds"]}},
    {"if": {"required": ["end_frame"]},
     "then": {"required": ["start_frame", "sample_rate"],
              "not": {"anyOf": [{"required": ["duration_ms"]},
                                {"required": ["duration_seconds"]}]}}},
]
_OBSERVE_SCHEMA = _schema(_OBSERVE_PROPERTIES, ("branch",))
_OBSERVE_SCHEMA["allOf"] = [
    {"if": {"anyOf": [{"required": ["start"]}, {"required": ["end"]}]},
     "then": {"required": ["start", "end"],
              "not": {"anyOf": [{"required": ["start_beat"]},
                                {"required": ["duration_beats"]}]}}},
]

_TOOL_SPECS: dict[str, tuple[str, str, dict[str, Any]]] = {
    "inspect": ("inspect", "Inspect authorized snapshot/object data or explicit History selections.", _schema({
        "branch": _NONEMPTY, "revision": _NONEMPTY, "base_revision": _NONEMPTY,
        "transaction_id": _NONEMPTY, "object": _STRING, "id": _STRING,
        "fields": {"type": "array", "items": _NONEMPTY},
        "selectors": {"type": "array", "maxItems": 1000, "items": _schema({
            "entity": _NONEMPTY, "id": _NONEMPTY, "field": _NONEMPTY,
            "key": _STRING, "parent_id": _STRING, "interval_start": _JSON,
            "interval_end": _JSON,
        }, ("entity", "id", "field"))},
        "offset": _INT, "limit": {"type": "integer", "minimum": 1, "maximum": 1000},
    })),
    "find": ("find", "Search stable object IDs/names in an authorized committed or staged preview.", _schema({
        "branch": _NONEMPTY, "revision": _NONEMPTY, "base_revision": _NONEMPTY,
        "transaction_id": _NONEMPTY, "query": _STRING, "entity": _NONEMPTY,
        "offset": _INT, "limit": {"type": "integer", "minimum": 1, "maximum": 1000},
    }, ("branch",))),
    "branch": ("branch", "Create a private candidate branch; never switches the active mix.", _schema({
        "name": _NONEMPTY, "from_revision": _NONEMPTY, "source_branch": _NONEMPTY,
        "idempotency_key": _IDEMPOTENCY_KEY,
    }, ("name",))),
    "branches": ("branches", "List branches visible to this session.", _schema()),
    "edit": (
        "edit",
        "Stage structural edits on a private candidate branch; "
        "time-map ops do not directly control live transport or clock.",
        _schema({
            "branch": _NONEMPTY, "base_revision": _NONEMPTY,
            "ops": {
                "type": "array",
                "description": (
                    "Canonical tempo/time-signature map ops: tempo.set, tempo.point.add, "
                    "tempo.point.update, tempo.point.remove, time_signature.set, "
                    "time_signature.point.add, time_signature.point.update, "
                    "time_signature.point.remove. at is a non-negative QN integer or "
                    "rational {numerator, denominator}; it defaults to zero for set/add/update "
                    "and is required for remove. bpm (or legacy value) is 10..1000. "
                    "Time-signature numerator is 1..255 and denominator is a power of two "
                    "in 1..256. Initial points at QN zero cannot be removed."
                ),
                "items": {"type": "object"},
            },
            "label": _STRING, "idempotency_key": _IDEMPOTENCY_KEY,
        }, ("branch", "base_revision", "ops"))),
    "commit": ("commit", "Commit a staged candidate transaction on its explicit branch.", _schema({
        "branch": _NONEMPTY, "transaction_id": _NONEMPTY, "expected_head": _NONEMPTY,
        "idempotency_key": _IDEMPOTENCY_KEY,
    }, ("branch", "transaction_id", "expected_head"))),
    "merge": ("merge", "Merge an authorized candidate revision into an explicit target.", _schema({
        "source_branch": _NONEMPTY, "source_revision": _NONEMPTY, "target_branch": _NONEMPTY,
        "expected_head": _NONEMPTY, "base_revision": _NONEMPTY,
        "selections": {"type": "array", "items": {"type": "object"}},
        "label": _STRING, "idempotency_key": _IDEMPOTENCY_KEY,
    }, ("source_branch", "source_revision", "target_branch", "expected_head"))),
    "history": ("history", "List immutable revision metadata for an authorized branch.", _schema({
        "branch": _NONEMPTY, "offset": _INT, "limit": {"type": "integer", "minimum": 1, "maximum": 1000},
    })),
    "rewind": ("rewind", "Create a candidate branch from an older revision; never rewrite history.", _schema({
        "revision": _NONEMPTY, "name": _NONEMPTY, "idempotency_key": _IDEMPOTENCY_KEY,
    }, ("revision",))),
    "diff": ("diff", "Compare two authorized immutable revisions.", _schema({
        "branch": _NONEMPTY, "base_revision": _NONEMPTY, "candidate_revision": _NONEMPTY,
        "offset": _INT, "limit": {"type": "integer", "minimum": 1, "maximum": 1000},
    }, ("branch", "base_revision", "candidate_revision"))),
    "resync": (
        "inspect",
        "Reconnect safely: returns an authorized branch summary and typed diff, drains monitor events with a resumable cursor, and reports lost/incomplete batches and identity changes. Persist event_cursor with project_epoch and monitor_epoch and pass them as after_sequence, previous_project_epoch, and previous_monitor_epoch on reconnect. A changed session ID alone does not reset a cursor; an epoch change or missing legacy epoch does. Staged transactions are only reported, never replayed.",
        _schema({
            "branch": _NONEMPTY, "known_revision": _NONEMPTY, "after_sequence": _UINT64,
            "previous_client_id": _NONEMPTY, "previous_session_id": _NONEMPTY,
            "previous_project_epoch": _UINT64, "previous_monitor_epoch": _NONEMPTY,
            "pending_transactions": {"type": "array", "maxItems": 1000, "items": _schema({
                "branch": _NONEMPTY, "base_revision": _NONEMPTY, "transaction_id": _NONEMPTY,
            }, ("branch", "base_revision", "transaction_id"))},
            "diff_page_size": {"type": "integer", "minimum": 1, "maximum": 1000},
        }, ("branch", "known_revision")),
    ),

    "undo": ("undo", "Append a reverse commit to an authorized writable branch.", _schema({"branch": _NONEMPTY})),
    "redo": ("redo", "Append a forward commit to an authorized writable branch.", _schema({"branch": _NONEMPTY})),
    "listen": ("listen", "Request a bounded offline audition for an authorized snapshot.", _LISTEN_SCHEMA),
    "observe": ("observe", "Request an off-screen arrangement view of an authorized snapshot.", _OBSERVE_SCHEMA),
    "analyze": ("analyze", "Analyze one immutable snapshot/window with a caller idempotency key and offline Graph taps.",
                _schema({"branch": _NONEMPTY, "revision": _NONEMPTY, **_ANALYSIS_PROPERTIES},
                        ("branch", "start_frame", "end_frame"))),
    "monitor": ("gateway.monitor.poll", "Poll authorized gateway events (requires a shared-monitor grant).", _schema({
        "after_sequence": _INT, "limit": {"type": "integer", "minimum": 1, "maximum": 100},
    })),
    "render": ("render", "Request an authorized export without client-provided paths.", _RENDER_SCHEMA),
    "execute": ("execute", "Request idempotent sandbox proposals only; this never stages or commits.", _schema({
        "branch": _NONEMPTY, "base_revision": _NONEMPTY, "idempotency_key": _IDEMPOTENCY_KEY,
        "source": {"type": "string", "maxLength": 16384},
        "context": _schema({}, additional=True),
    }, ("branch", "base_revision", "source"))),
    "compare": ("compare", "Compare 2–3 authorized immutable branches/previews in one aligned window.",
                _schema(_COMPARE_PROPERTIES, ("members", "start_frame", "end_frame"))),
    "tap.start": ("tap.start", "Start a bounded idempotent Live tap on the exact shared-monitor branch/revision.", _schema({
        "branch": _NONEMPTY, "revision": _NONEMPTY, "source_id": _NONEMPTY,
        "duration_ms": {"type": "integer", "minimum": 1, "maximum": 5000},
        "idempotency_key": _IDEMPOTENCY_KEY,
    }, ("branch", "revision", "source_id", "duration_ms"))),
    "tap.poll": ("tap.poll", "Read an owner-scoped bounded Live tap sample page.", _schema({
        "tap_id": _NONEMPTY, "offset": {"type": "integer", "minimum": 0, "maximum": 262144},
        "limit": {"type": "integer", "minimum": 1, "maximum": 4096},
    }, ("tap_id",))),
    "tap.cancel": ("tap.cancel", "Cancel an owner-scoped Live tap.", _schema({"tap_id": _NONEMPTY}, ("tap_id",))),
    "focus": ("gateway.focus", "Publish an explicit focus range to a shared monitor; never moves transport.", _schema({
        "branch": _NONEMPTY, "revision": _NONEMPTY, "start_frame": _INT,
        "end_frame": _INT, "track_id": _NONEMPTY,
    }, ("branch", "revision", "start_frame", "end_frame"))),
    "media.chunk": ("media.chunk", "Fetch one bounded inline artifact chunk after capability opt-in.", _schema({
        "job_id": _NONEMPTY, "artifact_id": _NONEMPTY, "offset": _INT,
        "max_bytes": {"type": "integer", "minimum": 1, "maximum": 524288},
    }, ("job_id", "artifact_id", "offset", "max_bytes"))),
    "observation.status": ("observation.status", "Get owner-scoped observation job status.", _schema({"observation_id": _NONEMPTY}, ("observation_id",))),
    "observation.get": ("observation.get", "Get a completed owner-scoped observation result.", _schema({"observation_id": _NONEMPTY}, ("observation_id",))),
    "observation.cancel": ("observation.cancel", "Cancel an owner-scoped observation job.", _schema({"observation_id": _NONEMPTY}, ("observation_id",))),
}


def _dump(value: Any) -> str:
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def _merge_observation_activity(value: Any) -> Any:
    """Merge host delivery facts without discarding provider analysis detail."""
    if not isinstance(value, dict) or not isinstance(value.get("result"), dict):
        return value
    outer_activity = value.get("modality_activity")
    if not isinstance(outer_activity, dict):
        return value
    inner_result = dict(value["result"])
    inner_activity = inner_result.get("modality_activity")
    merged_activity = dict(inner_activity) if isinstance(inner_activity, dict) else {}
    delivery_fields = {
        "audio", "image", "metrics", "metrics_delivered", "heard", "listening_confirmed",
    }
    for key, item in outer_activity.items():
        if key in delivery_fields or key not in merged_activity:
            merged_activity[key] = item
    inner_result["modality_activity"] = merged_activity
    merged = dict(value)
    merged["result"] = inner_result
    return merged


class MCPBridge:
    def __init__(self, client: DivisiClient):
        self.client = client
        self._write_lock = asyncio.Lock()
        self._gateway_lock = asyncio.Lock()
        self._gateway_owner: _ActiveRequest | None = None
        self._active: dict[str, _ActiveRequest] = {}
        self._tasks: set[asyncio.Task[Any]] = set()
        self.protocol_version = MCP_PROTOCOL_VERSION

    async def _send(self, message: Mapping[str, Any]) -> None:
        data = (_dump(dict(message)) + "\n").encode("utf-8")
        async with self._write_lock:
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()

    async def _response(self, request_id: Any, result: Any) -> None:
        await self._send({"jsonrpc": "2.0", "id": request_id, "result": result})

    async def _error(self, request_id: Any, code: int, message: str, data: Any = None) -> None:
        error: dict[str, Any] = {"code": code, "message": message}
        if data is not None:
            error["data"] = data
        await self._send({"jsonrpc": "2.0", "id": request_id, "error": error})

    async def _ensure_gateway(self) -> None:
        await asyncio.to_thread(self.client.connect)

    def _tools(self) -> list[dict[str, Any]]:
        supported = self.client._methods
        if supported is None:
            return []
        caps = self.client.negotiated_capabilities
        scope = self.client.scope
        shared_monitor = bool(scope.get("shared_monitor", False))
        audio_tap = bool(_media_modality_allowed(caps, scope, "audio/wav") and shared_monitor and
                         scope.get("audio_media_allowed", False))
        inline_media = bool(caps.get("inline_media", False) and
                            _scope_allows_media(scope, "inline_media_allowed") and
                            (_media_modality_allowed(caps, scope, "audio/wav") or
                             _media_modality_allowed(caps, scope, "image/png")))
        tools: list[dict[str, Any]] = []
        for name, (method, description, schema) in _TOOL_SPECS.items():
            if name == "resync" and not {"branches", "inspect", "diff"}.issubset(supported):
                continue

            if method not in supported:
                continue
            if name.startswith("tap.") and not audio_tap:
                continue
            if name == "media.chunk" and not inline_media:
                continue
            if method in {"gateway.focus", "gateway.monitor.poll"} and not shared_monitor:
                continue
            tools.append({"name": name, "description": description, "inputSchema": schema})
        return tools

    async def _handle(self, request: Mapping[str, Any], state: _ActiveRequest | None = None) -> None:
        request_id = request.get("id")
        method = request.get("method")
        params = request.get("params", {})
        if not isinstance(method, str) or not isinstance(params, dict):
            await self._error(request_id, -32600, "invalid MCP JSON-RPC request")
            return
        try:
            if method == "initialize":
                offered = params.get("protocolVersion")
                self.protocol_version = offered if offered in _SUPPORTED_PROTOCOLS else MCP_PROTOCOL_VERSION
                result = {
                    "protocolVersion": self.protocol_version,
                    "capabilities": {"tools": {"listChanged": False}},
                    "serverInfo": {"name": "divisi-local", "version": "0.1.0"},
                    "instructions": (
                        "Use private candidate branches for experiments. After reconnect, call resync "
                        "with the branch and last known revision; persist project_epoch, monitor_epoch, "
                        "event_cursor, and identity.session_id. Pass previous_project_epoch, "
                        "previous_monitor_epoch, and after_sequence on reconnect. A changed session ID "
                        "alone does not reset the event cursor; an epoch change or missing legacy epoch "
                        "does. Inspect event_continuous, event_batch_complete, cursor_ahead, lost_events, "
                        "history_available, and transaction statuses. Staged writes are never replayed. "
                        "listen/observe use an authorized immutable snapshot; media is omitted unless both "
                        "modality and transport are explicitly negotiated."
                    ),
                }
                await self._response(request_id, result)
                return
            if method == "ping":
                await self._response(request_id, {})
                return
            if method == "tools/list":
                await self._ensure_gateway()
                await self._response(request_id, {"tools": self._tools()})
                return
            if method == "tools/call":
                name = params.get("name")
                args = params.get("arguments", {})
                if not isinstance(name, str) or not isinstance(args, dict):
                    await self._error(request_id, -32602, "tools/call requires a tool name and object arguments")
                    return
                await self._ensure_gateway()
                tool = next((item for item in self._tools() if item["name"] == name), None)
                if tool is None:
                    await self._error(request_id, -32602, f"tool is not available from this gateway: {name}")
                    return
                if state is None:
                    state = _ActiveRequest(request_id)
                result = await self._invoke_tool(name, args, state)
                if state.cancelled:
                    if state.observation_id:
                        await self._cancel_job(state)
                    if not state.response_sent:
                        await self._error(request_id, -32800, "request cancelled")
                        state.response_sent = True
                    return
                payload = {
                    "content": [{"type": "text", "text": json.dumps(result, ensure_ascii=False, indent=2)}],
                    "structuredContent": result if isinstance(result, dict) else {"result": result},
                    "isError": False,
                }
                await self._response(request_id, payload)
                return
            if method == "notifications/initialized" or method == "notifications/cancelled":
                return
            await self._error(request_id, -32601, f"method not found: {method}")
        except asyncio.CancelledError:
            if state is not None and state.observation_id:
                await self._cancel_job(state)
            if request_id is not None and (state is None or not state.response_sent):
                await self._error(request_id, -32800, "request cancelled")
                if state is not None:
                    state.response_sent = True
        except DivisiError as exc:
            if exc.rpc_code == -32800 or (state is not None and state.cancelled):
                if state is None or not state.response_sent:
                    await self._error(request_id, -32800, "request cancelled")
                    if state is not None:
                        state.response_sent = True
            elif state is None or not state.response_sent:
                details = exc.as_dict()
                if method != "tools/call":
                    await self._error(request_id, exc.rpc_code or -32000, str(exc), details)
                else:
                    payload = {"content": [{"type": "text", "text": json.dumps({"error": details}, ensure_ascii=False, indent=2)}],
                               "structuredContent": {"error": details}, "isError": True}
                    await self._response(request_id, payload)
        except (ValueError, TypeError) as exc:
            if state is None or not state.response_sent:
                await self._error(request_id, -32602, str(exc))
        except Exception as exc:  # Keep stdio protocol valid; diagnostics never go to stdout.
            if state is None or not state.response_sent:
                payload = {"content": [{"type": "text", "text": json.dumps({"error": {"message": str(exc)}}, ensure_ascii=False)}],
                           "structuredContent": {"error": {"message": str(exc)}}, "isError": True}
                await self._response(request_id, payload)

    def _invoke_sync(self, name: str, args: Mapping[str, Any]) -> Any:
        method, _, _ = _TOOL_SPECS[name]
        if name == "branch":
            return self.client.branch(args["name"], from_revision=args.get("from_revision"),
                                      source_branch=args.get("source_branch"), private=True,
                                      idempotency_key=args.get("idempotency_key"))
        if name == "edit":
            return self.client.edit(args["branch"], args["base_revision"], args["ops"],
                                    label=args.get("label", "Agent edit"),
                                    idempotency_key=args.get("idempotency_key"))
        if name == "commit":
            return self.client.commit(args["branch"], args["transaction_id"], args["expected_head"],
                                      idempotency_key=args.get("idempotency_key"))
        if name == "merge":
            return self.client.merge(args["source_branch"], args["source_revision"],
                                     args["target_branch"], args["expected_head"],
                                     base_revision=args.get("base_revision"), selections=args.get("selections"),
                                     label=args.get("label"), idempotency_key=args.get("idempotency_key"))
        if name == "rewind":
            return self.client.rewind(args["revision"], name=args.get("name"),
                                      idempotency_key=args.get("idempotency_key"))
        if name == "resync":
            return self.client.resync(
                args["branch"], args["known_revision"],
                after_sequence=args.get("after_sequence"),
                pending_transactions=args.get("pending_transactions", ()),
                previous_client_id=args.get("previous_client_id"),
                previous_session_id=args.get("previous_session_id"),
                previous_project_epoch=args.get("previous_project_epoch"),
                previous_monitor_epoch=args.get("previous_monitor_epoch"),
                diff_page_size=args.get("diff_page_size", 1000),
            )
        if name == "history":
            return self.client.history(args.get("branch"), offset=args.get("offset", 0), limit=args.get("limit", 100))
        if name == "inspect":
            return self.client.inspect(
                branch=args.get("branch"), revision=args.get("revision"),
                base_revision=args.get("base_revision"), transaction_id=args.get("transaction_id"),
                object=args.get("object"), id=args.get("id"), fields=args.get("fields"),
                selectors=args.get("selectors"), offset=args.get("offset", 0),
                limit=args.get("limit", 100),
            )
        if name == "find":
            return self.client.find(
                args.get("query"), branch=args["branch"], revision=args.get("revision"),
                base_revision=args.get("base_revision"), transaction_id=args.get("transaction_id"),
                entity=args.get("entity"), offset=args.get("offset", 0), limit=args.get("limit", 100),
            )
        if name == "branches":
            return self.client.branches()
        if name == "diff":
            return self.client.diff(args["branch"], args["base_revision"], args["candidate_revision"],
                                    offset=args.get("offset", 0), limit=args.get("limit", 100))
        if name in {"undo", "redo"}:
            return getattr(self.client, name)(args.get("branch"))
        if name == "listen":
            options = dict(args)
            branch = options.pop("branch")
            revision = options.pop("revision", None)
            return self.client.listen(branch=branch, revision=revision, **options)
        if name == "observe":
            options = dict(args)
            branch = options.pop("branch")
            revision = options.pop("revision", None)
            return self.client.observe(branch=branch, revision=revision, **options)
        if name == "analyze":
            options = {key: value for key, value in args.items() if key not in {"branch", "revision"}}
            return self.client.analyze(branch=args["branch"], revision=args.get("revision"), **options)
        if name == "monitor":
            return self.client.monitor(after_sequence=args.get("after_sequence"), limit=args.get("limit", 100))
        if name == "render":
            return self.client.render(**dict(args))
        if name == "execute":
            return self.client.execute(branch=args["branch"], base_revision=args["base_revision"],
                                       source=args["source"], context=args.get("context"),
                                       idempotency_key=args.get("idempotency_key"))
        if name == "compare":
            return self.client.compare(**dict(args))
        if name == "tap.start":
            return self.client.tap_start(branch=args["branch"], revision=args["revision"],
                                         source_id=args["source_id"], duration_ms=args["duration_ms"],
                                         idempotency_key=args.get("idempotency_key"))
        if name == "tap.poll":
            return self.client.tap_poll(args["tap_id"], offset=args.get("offset", 0),
                                        limit=args.get("limit", 1024))
        if name == "tap.cancel":
            return self.client.tap_cancel(args["tap_id"])
        if name == "focus":
            return self.client.focus(branch=args["branch"], revision=args["revision"],
                                     start_frame=args["start_frame"], end_frame=args["end_frame"],
                                     track_id=args.get("track_id"))
        if name == "media.chunk":
            return self.client.media_chunk(args["job_id"], args["artifact_id"],
                                           offset=args["offset"], max_bytes=args["max_bytes"]).as_json()
        if name.startswith("observation."):
            observation_id = args["observation_id"]
            return {"status": self.client.observation_status, "get": self.client.observation_get,
                    "cancel": self.client.observation_cancel}[name.split(".", 1)[1]](observation_id)
        return self.client.raw(method, args)

    async def _invoke_tool(self, name: str, arguments: Mapping[str, Any], state: _ActiveRequest) -> Any:
        async with self._gateway_lock:
            if state.cancelled:
                raise asyncio.CancelledError
            self._gateway_owner = state
            try:
                return await self._invoke_tool_serial(name, arguments, state)
            finally:
                if self._gateway_owner is state:
                    self._gateway_owner = None

    async def _invoke_tool_serial(self, name: str, arguments: Mapping[str, Any], state: _ActiveRequest) -> Any:
        # Copy the JSON arguments: the listen/observe adapters consume branch/revision.
        args = dict(arguments)
        result = await asyncio.to_thread(self._invoke_sync, name, args)
        if not isinstance(result, dict):
            return result
        if name == "observation.get":
            result = _merge_observation_activity(result)
            result = _without_inline_media(
                result, self.client.negotiated_capabilities,
                scope=self.client.scope, media_context=True)
        observation_id = result.get("observation_id") or result.get("job_id") or result.get("task_id")
        if isinstance(observation_id, str):
            state.observation_id = observation_id
        if state.cancelled:
            if state.observation_id:
                await self._cancel_job(state)
            raise asyncio.CancelledError
        state_name = str(result.get("state", "")).lower()
        if state.observation_id and (result.get("accepted") is True or state_name in {"queued", "pending", "running"}):
            return await self._wait_observation(state)
        return result

    async def _wait_observation(self, state: _ActiveRequest) -> Any:
        started = time.monotonic()
        last_progress: Any = object()
        while True:
            if state.cancelled:
                await self._cancel_job(state)
                raise asyncio.CancelledError
            if time.monotonic() - started > _JOB_TIMEOUT:
                await self._cancel_job(state)
                raise DivisiError("observation exceeded the MCP job timeout", code="TIMEOUT")
            status = await asyncio.to_thread(self.client.observation_status, state.observation_id)
            state_name = str(status.get("state", "")).lower() if isinstance(status, dict) else ""
            progress = status.get("progress") if isinstance(status, dict) else None
            if progress is not None and progress != last_progress:
                last_progress = progress
                if isinstance(progress, (int, float)) and not isinstance(progress, bool):
                    state.progress_value = max(state.progress_value, float(progress))
                await self._progress(state, progress, state_name)
            if state_name in {"completed", "complete", "succeeded", "success", "done"}:
                final = await asyncio.to_thread(self.client.observation_get, state.observation_id)
                final = _merge_observation_activity(final)
                if isinstance(final, dict) and "result" in final:
                    flattened = final["result"]
                    # observation.get's outer wrapper is stripped at this adapter boundary;
                    # classify the payload as media-capable so an untyped nested path cannot
                    # escape merely because its MIME descriptor was outside the wrapper.
                    return _without_inline_media(
                        flattened, self.client.negotiated_capabilities,
                        scope=self.client.scope, media_context=True)
                return final
            if state_name in {"failed", "error"}:
                error = status.get("error", status) if isinstance(status, dict) else status
                code: str | int = "OBSERVATION_FAILED"
                message = "observation failed"
                details: Any = error
                if isinstance(error, dict):
                    reported_code = error.get("code")
                    if isinstance(reported_code, (str, int)) and not isinstance(reported_code, bool):
                        code = reported_code
                    reported_message = error.get("message")
                    if isinstance(reported_message, str) and reported_message:
                        message = reported_message
                    details = {key: value for key, value in error.items()
                               if key not in {"code", "message"}}
                raise DivisiError(message, code=code, data=details or None)
            if state_name in {"cancelled", "canceled"}:
                raise DivisiError("observation cancelled", code="CANCELLED", data=status)
            await asyncio.sleep(_POLL_INTERVAL)

    async def _progress(self, state: _ActiveRequest, value: Any, state_name: str) -> None:
        if state.progress_token is None:
            return
        progress: float
        total: float | None = None
        if isinstance(value, (int, float)) and not isinstance(value, bool):
            progress = float(value)
            total = 100.0 if progress > 1 else 1.0
        else:
            progress = state.progress_value
            total = 1.0
        payload: dict[str, Any] = {"progressToken": state.progress_token,
                                   "progress": progress, "message": state_name or "working"}
        if total is not None:
            payload["total"] = total
        await self._send({"jsonrpc": "2.0", "method": "notifications/progress", "params": payload})

    async def _cancel_job(self, state: _ActiveRequest) -> None:
        if not state.observation_id or state.cancel_started:
            return
        state.cancel_started = True
        try:
            await asyncio.to_thread(self.client.observation_cancel, state.observation_id)
        except DivisiError:
            # The owner-scoped job may already be terminal; preserve cancellation response.
            pass

    async def _cancel_notification(self, params: Mapping[str, Any]) -> None:
        request_id = params.get("requestId", params.get("id"))
        if request_id is None:
            return
        state = self._active.get(_id_key(request_id))
        if state is None:
            return
        state.cancelled = True
        # Only cancel the dispatch owned by this MCP request. Calls on this persistent
        # gateway client are serialized so one notification cannot cancel another tool.
        if self._gateway_owner is state:
            try:
                await asyncio.to_thread(self.client.cancel_current)
            except (DivisiError, OSError):
                pass
        if state.observation_id:
            asyncio.create_task(self._cancel_job(state))
        if not state.response_sent:
            await self._error(state.request_id, -32800, "request cancelled")
            state.response_sent = True

    async def _dispatch(self, request: Any) -> None:
        if not isinstance(request, dict) or request.get("jsonrpc") != "2.0" or not isinstance(request.get("method"), str):
            await self._send({"jsonrpc": "2.0", "id": request.get("id") if isinstance(request, dict) else None,
                              "error": {"code": -32600, "message": "invalid JSON-RPC request"}})
            return
        method = request["method"]
        if method == "notifications/cancelled":
            params = request.get("params", {})
            if isinstance(params, dict):
                await self._cancel_notification(params)
            return
        if method == "notifications/initialized" or "id" not in request:
            return
        state = _ActiveRequest(request["id"])
        meta = request.get("params", {}).get("_meta", {}) if isinstance(request.get("params"), dict) else {}
        token = meta.get("progressToken") if isinstance(meta, dict) else None
        if isinstance(token, (str, int)) and not isinstance(token, bool):
            state.progress_token = token
        key = _id_key(state.request_id)
        self._active[key] = state
        task = asyncio.create_task(self._handle(request, state))
        self._tasks.add(task)
        task.add_done_callback(self._tasks.discard)
        task.add_done_callback(lambda _task, k=key: self._active.pop(k, None))

    async def run(self) -> None:
        reader = asyncio.create_task(asyncio.to_thread(sys.stdin.buffer.readline))
        while True:
            line = await reader
            if not line:
                break
            if len(line) > _MAX_LINE:
                await self._send({"jsonrpc": "2.0", "id": None,
                                  "error": {"code": -32600, "message": "MCP frame exceeds 8 MiB"}})
            else:
                try:
                    request = json.loads(line.decode("utf-8"))
                except (UnicodeError, json.JSONDecodeError) as exc:
                    await self._send({"jsonrpc": "2.0", "id": None,
                                      "error": {"code": -32700, "message": f"parse error: {exc}"}})
                else:
                    await self._dispatch(request)
            reader = asyncio.create_task(asyncio.to_thread(sys.stdin.buffer.readline))
        for state in list(self._active.values()):
            state.cancelled = True
            try:
                await asyncio.to_thread(self.client.cancel_current)
            except Exception:
                pass
        if self._tasks:
            await asyncio.gather(*self._tasks, return_exceptions=True)


async def _run(socket_path: str | None, grant: str | None, client_identity: str | None, *,
               accept_audio: bool = False, accept_images: bool = False,
               accept_local_file_refs: bool = False,
               inline_audio: bool = False, inline_images: bool = False) -> None:
    capabilities = {
        "audio": accept_audio or inline_audio,
        "image": accept_images or inline_images,
        "structured_data": True,
        "local_file_refs": accept_local_file_refs or not (inline_audio or inline_images),
        "inline_media": inline_audio or inline_images,
    }
    client = DivisiClient(socket_path, client_identity=client_identity, grant=grant,
                          capabilities=capabilities)
    bridge = MCPBridge(client)
    try:
        await bridge.run()
    finally:
        client.close()


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Divisi MCP stdio server (JSON-RPC 2.0)")
    parser.add_argument("--socket", default=os.environ.get("DIVISI_SOCKET"),
                        help="absolute gateway.sock path (default: DIVISI_SOCKET)")
    parser.add_argument("--client-identity", help="host-issued identity bound to a grant; omitted identities are random")
    parser.add_argument("--grant-file", help="read a host-issued grant from an owner-only UTF-8 file (mode 0600)")
    parser.add_argument("--accept-audio", action="store_true",
                        help="declare ability to receive authorized audio media")
    parser.add_argument("--accept-images", action="store_true",
                        help="declare ability to receive authorized image media")
    parser.add_argument("--accept-local-file-refs", action="store_true",
                        help="explicitly allow authorized MIME-matched local media references")
    parser.add_argument("--inline-audio", action="store_true",
                        help="explicitly negotiate inline audio chunks; local references need --accept-local-file-refs")
    parser.add_argument("--inline-images", action="store_true",
                        help="explicitly negotiate inline image chunks; local references need --accept-local-file-refs")
    args = parser.parse_args(argv)
    try:
        grant = read_grant_file(args.grant_file) if args.grant_file else None
        asyncio.run(_run(args.socket, grant, args.client_identity,
                         accept_audio=args.accept_audio, accept_images=args.accept_images,
                         accept_local_file_refs=args.accept_local_file_refs,
                         inline_audio=args.inline_audio, inline_images=args.inline_images))
        return 0
    except (ValueError, OSError) as exc:
        print(f"divisi.mcp: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
