#!/usr/bin/env python3
"""Black-box P4 acceptance: two authorized MCP stdio clients and a live producer.

The C++ fixture owns the private Session/Gateway and exposes a narrow control
pipe on this process's stdin/stdout. Grant contents remain in owner-only files
and are read only by the real Divisi MCP subprocesses.
"""
from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
import math
import os
import struct
import sys
import time
from pathlib import Path
from typing import Any, Mapping


class AcceptanceFailure(RuntimeError):
    pass


def need(condition: bool, message: str) -> None:
    if not condition:
        raise AcceptanceFailure(message)


class HostControl:
    """Serialized JSON-line control channel to the owning C++ fixture thread."""

    def __init__(self) -> None:
        self._lock = asyncio.Lock()
        self._next_id = 1

    async def request(self, operation: str, **params: Any) -> dict[str, Any]:
        async with self._lock:
            request_id = self._next_id
            self._next_id += 1
            request = {"id": request_id, "op": operation, **params}
            sys.stdout.write(json.dumps(request, ensure_ascii=False, separators=(",", ":")) + "\n")
            sys.stdout.flush()
            line = await asyncio.to_thread(sys.stdin.readline)
            if not line:
                raise AcceptanceFailure("private host fixture closed its control channel")
            try:
                response = json.loads(line)
            except json.JSONDecodeError as exc:
                raise AcceptanceFailure("private host fixture returned malformed control JSON") from exc
            need(response.get("id") == request_id, "host control response ID did not match request")
            need(response.get("ok") is True,
                 f"host fixture operation {operation!r} failed: {response.get('error', 'unknown error')}")
            result = response.get("result", {})
            need(isinstance(result, dict), "host control result was not an object")
            return result


class MCPStdio:
    """One actual `python -m divisi.mcp` JSON-RPC stdio process."""

    def __init__(self, args: argparse.Namespace, identity: str, grant_file: str) -> None:
        self.args = args
        self.identity = identity
        self.grant_file = grant_file
        self.process: asyncio.subprocess.Process | None = None
        self._next_id = 1
        self._write_lock = asyncio.Lock()
        self.tools: set[str] = set()

    async def launch(self) -> None:
        environment = dict(os.environ)
        environment["PYTHONPATH"] = self.args.python_root
        environment["PYTHONUNBUFFERED"] = "1"
        environment.pop("GIT_PAT", None)
        command = [
            self.args.python or sys.executable, "-m", "divisi.mcp",
            "--socket", self.args.socket,
            "--client-identity", self.identity,
            "--grant-file", self.grant_file,
            "--accept-audio", "--inline-audio",
        ]
        self.process = await asyncio.create_subprocess_exec(
            *command, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.DEVNULL, env=environment, limit=8 * 1024 * 1024,
        )

    async def initialize(self, *, list_tools: bool = True) -> dict[str, Any]:
        initialized = await self.request("initialize", {
            "protocolVersion": "2025-11-25",
            "capabilities": {"tools": {}},
            "clientInfo": {"name": "p4-duo-acceptance", "version": "1"},
        })
        need("result" in initialized and initialized["result"].get("serverInfo", {}).get("name") == "divisi-local",
             "MCP stdio session did not initialize the production bridge")
        await self.notify("notifications/initialized", {})
        if not list_tools:
            return initialized
        listed = await self.request("tools/list", {})
        need("result" in listed, "MCP bridge did not list authorized tools")
        self.tools = {item["name"] for item in listed["result"].get("tools", [])}
        need({"branch", "edit", "commit", "analyze", "resync"} <= self.tools,
             f"authorized MCP tool list is missing required production tools: {sorted(self.tools)}")

    async def start(self) -> None:
        await self.launch()
        await self.initialize()

    async def request(self, method: str, params: Mapping[str, Any]) -> dict[str, Any]:
        if self.process is None or self.process.stdin is None or self.process.stdout is None:
            raise AcceptanceFailure("MCP stdio client is not running")
        async with self._write_lock:
            request_id = self._next_id
            self._next_id += 1
            body = {"jsonrpc": "2.0", "id": request_id, "method": method, "params": dict(params)}
            self.process.stdin.write((json.dumps(body, ensure_ascii=False, separators=(",", ":")) + "\n").encode())
            await self.process.stdin.drain()
            deadline = asyncio.get_running_loop().time() + 300.0
            while True:
                remaining = deadline - asyncio.get_running_loop().time()
                if remaining <= 0:
                    raise AcceptanceFailure(f"timed out waiting for MCP {method!r}")
                line = await asyncio.wait_for(self.process.stdout.readline(), timeout=remaining)
                if not line:
                    exit_code = await self.process.wait()
                    return {"transport_error": f"MCP stdio process exited ({exit_code})"}
                try:
                    message = json.loads(line)
                except json.JSONDecodeError as exc:
                    raise AcceptanceFailure("MCP stdio emitted invalid JSON") from exc
                if message.get("id") == request_id:
                    return message
                # Progress and server notifications may interleave a response.
                if "method" not in message or "id" in message:
                    raise AcceptanceFailure("MCP stdio emitted an unexpected response ID")

    async def notify(self, method: str, params: Mapping[str, Any]) -> None:
        if self.process is None or self.process.stdin is None:
            raise AcceptanceFailure("MCP stdio client is not running")
        body = {"jsonrpc": "2.0", "method": method, "params": dict(params)}
        self.process.stdin.write((json.dumps(body, ensure_ascii=False, separators=(",", ":")) + "\n").encode())
        await self.process.stdin.drain()

    async def call(self, name: str, arguments: Mapping[str, Any], *, allow_error: bool = False) -> dict[str, Any]:
        response = await self.request("tools/call", {"name": name, "arguments": dict(arguments)})
        if "error" in response:
            result = {"error": response["error"]}
        elif "transport_error" in response:
            result = {"error": {"code": "TRANSPORT_CLOSED", "message": response["transport_error"]}}
        else:
            payload = response.get("result", {})
            result = payload.get("structuredContent", {})
            if payload.get("isError"):
                result = result if isinstance(result, dict) else {"error": {"message": str(result)}}
                if "error" not in result:
                    result = {"error": result}
        need(isinstance(result, dict), f"MCP tool {name!r} returned a non-object")
        if not allow_error:
            need("error" not in result, f"MCP tool {name!r} failed: {result.get('error')}")
        return result

    async def close(self) -> None:
        process = self.process
        self.process = None
        if process is None:
            return
        if process.stdin is not None:
            process.stdin.close()
        try:
            await asyncio.wait_for(process.wait(), timeout=10.0)
        except asyncio.TimeoutError:
            process.terminate()
            try:
                await asyncio.wait_for(process.wait(), timeout=3.0)
            except asyncio.TimeoutError:
                process.kill()
                await process.wait()


def tool_error(result: Mapping[str, Any]) -> Mapping[str, Any]:
    error = result.get("error")
    need(isinstance(error, Mapping), f"expected a structured MCP tool error, got {result!r}")
    return error


def error_code(result: Mapping[str, Any]) -> str | None:
    error = tool_error(result)
    code = error.get("code")
    if code is None and isinstance(error.get("data"), Mapping):
        code = error["data"].get("code")
    return str(code) if code is not None else None


def _identity_value(identity: Mapping[str, Any], *names: str) -> str:
    for name in names:
        value = identity.get(name)
        if isinstance(value, str) and value:
            return value
    raise AcceptanceFailure(f"resync identity omitted {names[0]}")


def _events(resync: Mapping[str, Any]) -> list[Mapping[str, Any]]:
    events = resync.get("events")
    need(isinstance(events, list), "authorized reconnect did not return its event stream")
    need(all(isinstance(item, Mapping) for item in events), "resync returned malformed event records")
    return events


def _contains_marker(events: list[Mapping[str, Any]], marker: str) -> bool:
    for item in events:
        event = item.get("event")
        if isinstance(event, Mapping) and event.get("marker") == marker:
            return True
    return False


def _parse_float_wav(data: bytes) -> tuple[int, int, list[float]]:
    need(len(data) >= 44 and data[:4] == b"RIFF" and data[8:12] == b"WAVE",
         "rendered artifact is not a RIFF/WAVE file")
    offset = 12
    fmt: tuple[int, int, int, int] | None = None
    samples: list[float] | None = None
    while offset + 8 <= len(data):
        chunk_id = data[offset:offset + 4]
        chunk_size = struct.unpack_from("<I", data, offset + 4)[0]
        start = offset + 8
        end = start + chunk_size
        need(end <= len(data), "WAV chunk exceeds fetched artifact length")
        if chunk_id == b"fmt ":
            need(chunk_size >= 16, "WAV fmt chunk is truncated")
            audio_format, channels, sample_rate = struct.unpack_from("<HHI", data, start)
            bits = struct.unpack_from("<H", data, start + 14)[0]
            fmt = (audio_format, channels, sample_rate, bits)
        elif chunk_id == b"data":
            need(chunk_size % 4 == 0, "float WAV data byte count is misaligned")
            count = chunk_size // 4
            samples = list(struct.unpack_from(f"<{count}f", data, start))
        offset = end + (chunk_size & 1)
    need(fmt == (3, 2, 48_000, 32), f"unexpected rendered WAV format: {fmt!r}")
    need(samples is not None and len(samples) > 0, "rendered WAV has no PCM data")
    need(all(math.isfinite(value) for value in samples), "rendered audio contains a non-finite sample")
    return fmt[2], fmt[1], samples



def audio_artifact(result: Mapping[str, Any], label: str) -> Mapping[str, Any]:
    artifacts = result.get("artifacts")
    need(isinstance(artifacts, list), f"{label} analysis result omitted its artifact list")
    matches = [item for item in artifacts if isinstance(item, Mapping) and
               item.get("mime_type") == "audio/wav"]
    need(len(matches) == 1, f"{label} analysis did not produce exactly one WAV artifact")
    return matches[0]


async def fetch_wav(client: MCPStdio, job_id: str, media: Mapping[str, Any], label: str) -> bytes:
    artifact_id = media.get("artifact_id")
    byte_count = media.get("bytes")
    expected_sha = media.get("sha256")
    need(isinstance(artifact_id, str) and artifact_id, f"{label} media artifact omitted its identity")
    need(isinstance(byte_count, int) and byte_count > 44, f"{label} media artifact has invalid size")
    need(isinstance(expected_sha, str) and expected_sha, f"{label} media artifact omitted its digest")
    content = bytearray()
    offset = 0
    while offset < byte_count:
        chunk = await client.call("media.chunk", {
            "job_id": job_id, "artifact_id": artifact_id,
            "offset": offset, "max_bytes": 262_144,
        })
        encoded = chunk.get("data_base64")
        need(isinstance(encoded, str), f"{label} media chunk omitted inline bytes")
        import base64
        block = base64.b64decode(encoded, validate=True)
        need(block and chunk.get("offset") == offset, f"{label} media chunk offset is not contiguous")
        need(chunk.get("sha256") == expected_sha, f"{label} media chunk digest changed")
        content.extend(block)
        offset = chunk.get("next_offset", -1)
        need(isinstance(offset, int) and offset <= byte_count, f"{label} media chunk exceeded artifact size")
    need(len(content) == byte_count, f"{label} fetched byte count differs from media descriptor")
    need(hashlib.sha256(content).hexdigest() == expected_sha, f"{label} rendered audio digest is invalid")
    return bytes(content)


async def resync(client: MCPStdio, branch: str, known_revision: str, *,
                 after_sequence: int = 0, pending: list[dict[str, str]] | None = None,
                 previous_client_id: str | None = None,
                 previous_session_id: str | None = None,
                 previous_project_epoch: int | None = None,
                 previous_monitor_epoch: str | None = None) -> dict[str, Any]:
    args: dict[str, Any] = {
        "branch": branch, "known_revision": known_revision,
        "after_sequence": after_sequence,
        "pending_transactions": pending or [],
    }
    if previous_client_id:
        args["previous_client_id"] = previous_client_id
    if previous_session_id:
        args["previous_session_id"] = previous_session_id
    if previous_project_epoch is not None:
        args["previous_project_epoch"] = previous_project_epoch
    if previous_monitor_epoch:
        args["previous_monitor_epoch"] = previous_monitor_epoch
    return await client.call("resync", args)


async def run(args: argparse.Namespace) -> dict[str, Any]:
    host = HostControl()
    evidence: dict[str, Any] = {"scenario": "two authorized MCP stdio clients with simulated live producer"}
    first_a: MCPStdio | None = None
    client_a_mirror: MCPStdio | None = None
    client_a: MCPStdio | None = None
    client_b: MCPStdio | None = None
    revoked_reconnect: MCPStdio | None = None
    pressure_armed = False
    analysis_tasks: list[asyncio.Task[dict[str, Any]]] = []
    try:
        first_a = MCPStdio(args, args.identity_a, args.grant_a)
        client_a_mirror = MCPStdio(args, args.identity_a, args.grant_a)
        client_b = MCPStdio(args, args.identity_b, args.grant_b)
        await asyncio.gather(first_a.start(), client_a_mirror.start(), client_b.start())
        initial_a, mirror_initial, initial_b = await asyncio.gather(
            resync(first_a, "main", args.base_revision),
            resync(client_a_mirror, "main", args.base_revision),
            resync(client_b, "main", args.base_revision),
        )
        need(initial_a.get("known_revision") == args.base_revision and
             initial_b.get("known_revision") == args.base_revision,
             "initial resync did not preserve the common immutable source")
        need(isinstance(initial_a.get("summary"), Mapping) and
             isinstance(initial_b.get("summary"), Mapping),
             "initial resync omitted the authorized branch summary")
        need(isinstance(initial_a.get("event_cursor"), int) and
             isinstance(initial_b.get("event_cursor"), int),
             "shared-monitor resync did not return a resumable event cursor")
        identity_a = initial_a.get("identity")
        identity_b = initial_b.get("identity")
        need(isinstance(identity_a, Mapping) and isinstance(identity_b, Mapping),
             "initial resync omitted the authenticated client identities")
        previous_a_client = _identity_value(identity_a, "client_id")
        mirror_initial_identity = mirror_initial.get("identity")
        need(isinstance(mirror_initial_identity, Mapping),
             "parallel client did not return its authenticated identity")
        mirror_identity = _identity_value(mirror_initial_identity, "client_id")
        need(mirror_identity == previous_a_client,
             "parallel connections under one grant did not share the Session client id")
        previous_a_session = _identity_value(identity_a, "session_id")
        previous_a_project_epoch = initial_a.get("project_epoch")
        previous_a_monitor_epoch = initial_a.get("monitor_epoch")
        need(isinstance(previous_a_project_epoch, int) and
             isinstance(previous_a_monitor_epoch, str) and previous_a_monitor_epoch,
             "initial resync omitted epochs needed to resume the monitor cursor")
        parallel_connections = await host.request(
            "await_connection_state", client_id=previous_a_client,
            active_connections=2)
        need(parallel_connections.get("completed") is True and
             parallel_connections.get("active_connections") == 2 and
             parallel_connections.get("generation", 0) > 0,
             "gateway did not register two concurrent connections for A's shared client ID")
        transient_resource = await host.request("arm_transient_resource")
        need(transient_resource.get("armed") is True and
             isinstance(transient_resource.get("generation"), int) and
             transient_resource.get("generation", 0) > 0,
             "fixture did not arm a real client-owned transient gesture")
        evidence["same_client_parallel_connections"] = {
            "active_connections": parallel_connections.get("active_connections"),
            "connection_generation": parallel_connections.get("generation"),
            "transient_gesture_generation": transient_resource.get("generation"),
        }
        previous_b_client = _identity_value(identity_b, "client_id")
        need(previous_a_client != previous_b_client, "distinct grants shared a client identity")
        evidence["common_source_revision"] = args.base_revision
        evidence["distinct_client_ids"] = True
        evidence["initial_event_stream_available"] = initial_a.get("event_stream_available") is True
        created_a, created_b = await asyncio.gather(
            first_a.call("branch", {"name": "p4-duo-a", "from_revision": args.base_revision,
                                     "idempotency_key": "p4-duo-a-create"}),
            client_b.call("branch", {"name": "p4-duo-b", "from_revision": args.base_revision,
                                      "idempotency_key": "p4-duo-b-create"}),
        )
        need(created_a.get("from_revision") == args.base_revision and
             created_b.get("from_revision") == args.base_revision,
             "candidate branches did not share the same immutable source")
        head_a = created_a.get("head_revision")
        head_b = created_b.get("head_revision")
        need(isinstance(head_a, str) and isinstance(head_b, str), "branch creation omitted a head")
        edit_a, edit_b = await asyncio.gather(
            first_a.call("edit", {
                "branch": "p4-duo-a", "base_revision": head_a,
                "label": "P4 A private filter candidate",
                "idempotency_key": "p4-duo-a-edit-1",
                "ops": [{"op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
                         "value": 2400.0, "unit": "Hz"}],
            }),
            client_b.call("edit", {
                "branch": "p4-duo-b", "base_revision": head_b,
                "label": "P4 B private filter candidate",
                "idempotency_key": "p4-duo-b-edit-1",
                "ops": [{"op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
                         "value": 11000.0, "unit": "Hz"}],
            }),
        )
        transaction_a = edit_a.get("transaction_id")
        need(isinstance(transaction_a, str) and transaction_a, "client A edit omitted transaction ID")
        transaction_b = edit_b.get("transaction_id")
        need(isinstance(transaction_b, str) and transaction_b, "client B edit omitted transaction ID")
        committed_a, committed_b = await asyncio.gather(
            first_a.call("commit", {"branch": "p4-duo-a", "transaction_id": transaction_a,
                                     "expected_head": head_a, "idempotency_key": "p4-duo-a-commit-1"}),
            client_b.call("commit", {"branch": "p4-duo-b", "transaction_id": transaction_b,
                                      "expected_head": head_b, "idempotency_key": "p4-duo-b-commit-1"}),
        )
        revision_a = committed_a.get("revision")
        revision_b = committed_b.get("revision")
        need(isinstance(revision_a, str) and isinstance(revision_b, str) and revision_a != revision_b,
             "two independent candidate commits did not produce separate revisions")
        evidence["private_branch_commits"] = [
            {"branch": "p4-duo-a", "revision": revision_a},
            {"branch": "p4-duo-b", "revision": revision_b},
        ]

        # Submit actual asynchronous offline audio work on both candidate snapshots
        # while the fixture's synthetic LiveRuntime callback is continuously running.
        producer_before = await host.request("stats")
        await host.request("pressure", value=True)
        pressure_armed = True
        analysis_tasks.extend((
            asyncio.create_task(first_a.call("analyze", {
                "branch": "p4-duo-a", "revision": revision_a,
                "start_frame": 768000, "end_frame": 1152000, "sample_rate": 48000,
                "signal": {"kind": "master"}, "outputs": ["audio"], "format": "float32",
                "idempotency_key": "p4-duo-a-render",
            })),
            asyncio.create_task(client_b.call("analyze", {
                "branch": "p4-duo-b", "revision": revision_b,
                "start_frame": 768000, "end_frame": 1152000, "sample_rate": 48000,
                "signal": {"kind": "master"}, "outputs": ["audio"], "format": "float32",
                "idempotency_key": "p4-duo-b-render",
            })),
        ))
        queued_snapshot: dict[str, Any] | None = None
        queue_deadline = asyncio.get_running_loop().time() + 8.0
        while asyncio.get_running_loop().time() < queue_deadline:
            queued_snapshot = await host.request("stats")
            if queued_snapshot.get("queued_jobs", 0) >= 1 and queued_snapshot.get("running_jobs", 0) >= 1:
                break
            await asyncio.sleep(0.02)
        need(queued_snapshot is not None and queued_snapshot.get("queued_jobs", 0) >= 1 and
             queued_snapshot.get("active_jobs") == 1 and queued_snapshot.get("running_jobs") == 1 and
             queued_snapshot.get("realtime_pressure") is True and
             queued_snapshot.get("observation_worker_count") == 2 and
             queued_snapshot.get("effective_concurrency") == 1,
             f"pressure did not reduce the two-worker pool to one active job plus queued work: {queued_snapshot!r}")
        need(queued_snapshot.get("producer_playing") is True and
             queued_snapshot.get("producer_process_calls", 0) > producer_before.get("producer_process_calls", 0) and
             queued_snapshot.get("producer_nonzero_samples", 0) >
             producer_before.get("producer_nonzero_samples", 0),
             "LiveRuntime::process did not produce audio while offline work was queued")
        need(queued_snapshot.get("producer_rejected_blocks") == 0,
             "LiveRuntime::process rejected a block while offline work was queued")
        need(queued_snapshot.get("max_queued_jobs") == 4,
             "fixture did not exercise its configured bounded observation queue")
        await host.request("pressure", value=False)
        pressure_armed = False
        restored_snapshot = await host.request("stats")
        need(restored_snapshot.get("realtime_pressure") is False and
             restored_snapshot.get("observation_worker_count") == 2 and
             restored_snapshot.get("effective_concurrency") == 2,
             "observation concurrency did not return to two workers after pressure cleared")
        evidence["producer_during_queued_audio"] = {
            "queued_jobs": queued_snapshot.get("queued_jobs"),
            "active_jobs": queued_snapshot.get("active_jobs"),
            "running_jobs": queued_snapshot.get("running_jobs"),
            "effective_concurrency_under_pressure": queued_snapshot.get("effective_concurrency"),
            "configured_workers": queued_snapshot.get("observation_worker_count"),
            "producer_process_calls": queued_snapshot.get("producer_process_calls"),
            "producer_frames": queued_snapshot.get("producer_frames"),
            "producer_nonzero_samples": queued_snapshot.get("producer_nonzero_samples"),
            "producer_rejected_blocks": queued_snapshot.get("producer_rejected_blocks"),
            "effective_concurrency_after_pressure": restored_snapshot.get("effective_concurrency"),
            "queue_capacity": queued_snapshot.get("max_queued_jobs"),
        }
        completed_a, completed_b = await asyncio.gather(*analysis_tasks)
        analysis_tasks.clear()
        media_a = audio_artifact(completed_a, "branch A")
        media_b = audio_artifact(completed_b, "branch B")
        job_a = completed_a.get("observation_id") or completed_a.get("job_id")
        job_b = completed_b.get("observation_id") or completed_b.get("job_id")
        audio_a, audio_b = await asyncio.gather(
            fetch_wav(first_a, str(job_a), media_a, "branch A"),
            fetch_wav(client_b, str(job_b), media_b, "branch B"),
        )
        rate_a, channels_a, pcm_a = _parse_float_wav(audio_a)
        rate_b, channels_b, pcm_b = _parse_float_wav(audio_b)
        need(rate_a == rate_b == 48000 and channels_a == channels_b == 2 and len(pcm_a) == len(pcm_b),
             "candidate renders were not aligned to the same audio window")
        rms_a = math.sqrt(sum(value * value for value in pcm_a) / len(pcm_a))
        rms_b = math.sqrt(sum(value * value for value in pcm_b) / len(pcm_b))
        residual = math.sqrt(sum((left - right) ** 2 for left, right in zip(pcm_a, pcm_b)) / len(pcm_a))
        need(rms_a > 1e-5 and rms_b > 1e-5, "one candidate render was silent")
        need(residual > 1e-5, "different branch parameter edits produced indistinguishable rendered audio")
        evidence["rendered_audio"] = {
            "sample_rate": rate_a, "channels": channels_a, "frames": len(pcm_a) // channels_a,
            "branch_a_rms": rms_a, "branch_b_rms": rms_b, "difference_rms": residual,
            "media_bytes_retained_on_disk": 0,
        }
        del audio_a, audio_b, pcm_a, pcm_b

        # Stage a second A edit, and prove B cannot enumerate, inspect, or commit it.
        staged_a = await first_a.call("edit", {
            "branch": "p4-duo-a", "base_revision": revision_a,
            "label": "P4 A staged edit before human takeover",
            "idempotency_key": "p4-duo-a-edit-stale",
            "ops": [{"op": "parameter.set", "target": "demo.chord_bus.filter/cutoff",
                     "value": 4800.0, "unit": "Hz"}],
        })
        stale_transaction = staged_a.get("transaction_id")
        need(isinstance(stale_transaction, str) and stale_transaction,
             "staged A transaction omitted its identity")
        visible_b = await client_b.call("branches", {})
        visible_names_b = {item.get("name") for item in visible_b.get("branches", [])
                           if isinstance(item, Mapping)}
        need("p4-duo-a" not in visible_names_b, "B's branch listing exposed A's private branch")
        denied_read = await client_b.call("inspect", {"branch": "p4-duo-a", "revision": revision_a},
                                          allow_error=True)
        denied_preview = await client_b.call("inspect", {
            "branch": "p4-duo-a", "base_revision": revision_a,
            "transaction_id": stale_transaction,
        }, allow_error=True)
        denied_commit = await client_b.call("commit", {
            "branch": "p4-duo-a", "transaction_id": stale_transaction,
            "expected_head": revision_a, "idempotency_key": "p4-duo-b-foreign-commit",
        }, allow_error=True)
        need(error_code(denied_read) == "PERMISSION_DENIED" and
             error_code(denied_preview) == "PERMISSION_DENIED" and
             error_code(denied_commit) == "PERMISSION_DENIED",
             "cross-client branch/preview/commit access was not denied")
        evidence["cross_client_isolation"] = {
            "foreign_branch_hidden": True, "branch_read_denied": True,
            "staged_preview_denied": True, "foreign_transaction_commit_denied": True,
        }

        await first_a.close()
        first_a = None
        first_disconnect = await host.request(
            "await_connection_state", client_id=previous_a_client,
            active_connections=1,
            after_generation=parallel_connections["generation"])
        need(first_disconnect.get("completed") is True and
             first_disconnect.get("generation", 0) > parallel_connections["generation"] and
             first_disconnect.get("cleanup_performed") is False,
             "closing one of A's parallel connections incorrectly triggered zero-connection cleanup")
        retained_resource = await host.request("probe_transient_resource")
        need(retained_resource.get("active") is True and
             retained_resource.get("generation") == transient_resource.get("generation") and
             retained_resource.get("expected_generation") == transient_resource.get("generation"),
             "A's transient gesture was not retained while its mirror connection remained active")

        await client_a_mirror.close()
        client_a_mirror = None
        offline_cleanup = await host.request(
            "await_disconnect_cleanup", client_id=previous_a_client,
            after_generation=first_disconnect["generation"])
        need(offline_cleanup.get("completed") is True and
             offline_cleanup.get("active_connections") == 0 and
             offline_cleanup.get("generation", 0) > first_disconnect["generation"] and
             offline_cleanup.get("cleanup_generation") == offline_cleanup.get("generation") and
             offline_cleanup.get("cleanup_ok") is True and
             offline_cleanup.get("cleanup_code") == "",
             "A's final parallel disconnect did not successfully clean its exact zero-connection generation")
        released_resource = await host.request("probe_transient_resource")
        need(released_resource.get("active") is False and
             released_resource.get("code") == "NOT_FOUND",
             "A's final disconnect did not release its transient gesture")
        marker = "p4-duo-a-reconnect-gap-check"
        await host.request("publish_marker", marker=marker)
        takeover = await host.request("takeover", branch="p4-duo-a", value=9600.0)
        human_revision = takeover.get("revision")
        need(isinstance(human_revision, str) and human_revision != revision_a,
             "trusted human takeover did not commit a new candidate head")
        need(takeover.get("cutoff_hz") == 9600.0 and takeover.get("main_head") == args.base_revision,
             "human gesture changed the wrong value or advanced main")

        client_a = MCPStdio(args, args.identity_a, args.grant_a)
        await client_a.start()
        reconnected_state = await host.request(
            "await_connection_state", client_id=previous_a_client,
            active_connections=1,
            after_generation=offline_cleanup["generation"])
        need(reconnected_state.get("completed") is True and
             reconnected_state.get("generation", 0) > offline_cleanup["generation"],
             "A's authenticated reconnect did not create a fresh connection generation")
        pending = [{"branch": "p4-duo-a", "base_revision": revision_a,
                    "transaction_id": stale_transaction}]
        resumed = await resync(
            client_a, "p4-duo-a", revision_a,
            after_sequence=int(initial_a.get("event_cursor", 0)), pending=pending,
            previous_client_id=previous_a_client, previous_session_id=previous_a_session,
            previous_project_epoch=previous_a_project_epoch,
            previous_monitor_epoch=previous_a_monitor_epoch,
        )
        need(resumed.get("head_revision") == human_revision and resumed.get("head_changed") is True,
             "resync did not report the human-updated branch head")
        need(resumed.get("history_available") is True and isinstance(resumed.get("diff"), Mapping),
             "resync omitted the typed authorized diff from the known revision")
        identity_after = resumed.get("identity")
        need(isinstance(identity_after, Mapping), "resync omitted reconnect identity comparison")
        current_client = _identity_value(identity_after, "client_id", "current_client_id")
        need(current_client == previous_a_client and identity_after.get("client_changed") is False,
             "the same grant did not restore A's stable client identity")
        need(identity_after.get("session_changed") is True,
             "fresh MCP process did not disclose its changed gateway session identity")
        need(resumed.get("event_stream_available") is True and
             resumed.get("event_continuous") is True and
             resumed.get("event_batch_complete") is True and
             resumed.get("lost_events") is False and
             _contains_marker(_events(resumed), marker),
             "reconnect resync failed to resume the same monitor epoch or dropped the offline event")
        transactions = resumed.get("transactions")
        need(isinstance(transactions, list), "resync omitted pending-transaction status")
        matching = [item for item in transactions if isinstance(item, Mapping) and
                    item.get("transaction_id", item.get("id")) == stale_transaction]
        need(len(matching) == 1 and matching[0].get("status") == "stale",
             "resync did not mark the old staged transaction stale")
        evidence["grant_reconnect"] = {
            "client_identity_stable": True, "new_gateway_session_disclosed": True,
            "same_client_parallel_disconnect_safe": True,
            "head_changed": True, "typed_diff_changes": len(resumed["diff"].get("changes", [])),
            "pending_transaction": matching[0].get("status"),
            "event_cursor_resumed_across_new_session": resumed.get("event_continuous") is True,
            "event_batch_complete": resumed.get("event_batch_complete"),
            "disconnect_event_recovered": True,
        }
        stale_commit = await client_a.call("commit", {
            "branch": "p4-duo-a", "transaction_id": stale_transaction,
            "expected_head": revision_a, "idempotency_key": "p4-duo-a-stale-commit",
        }, allow_error=True)
        need(error_code(stale_commit) == "STALE_REVISION",
             "stale staged edit was not rejected after authenticated reconnect")
        still_current = await resync(client_a, "p4-duo-a", human_revision,
                                     after_sequence=int(resumed.get("event_cursor", 0)))
        need(still_current.get("head_revision") == human_revision,
             "stale agent commit overwrote the human-taken-over value")
        evidence["stale_commit_rejected"] = True

        # Explicit revocation must close B's existing connection and reject a new one.
        revoke = await host.request("revoke_b")
        need(revoke.get("revoked") is True and revoke.get("release_processed") is True,
             "host did not revoke B and process its terminal client-scope cleanup")
        existing_b = await client_b.call("branches", {}, allow_error=True)
        need("error" in existing_b, "B continued using an already-revoked connection")
        await client_b.close()
        client_b = None
        revoked_reconnect = MCPStdio(args, args.identity_b, args.grant_b)
        await revoked_reconnect.launch()
        await revoked_reconnect.initialize(list_tools=False)
        denied_handshake = await revoked_reconnect.request("tools/list", {})
        need("error" in denied_handshake or "result" not in denied_handshake,
             "revoked B grant established a new MCP connection")
        await revoked_reconnect.close()
        revoked_reconnect = None
        await client_a.close()
        client_a = None
        disconnect_cleanup = await host.request(
            "await_disconnect_cleanup", client_id=previous_a_client,
            after_generation=reconnected_state["generation"])
        need(disconnect_cleanup.get("completed") is True and
             disconnect_cleanup.get("active_connections") == 0 and
             disconnect_cleanup.get("generation", 0) > reconnected_state["generation"] and
             disconnect_cleanup.get("cleanup_generation") == disconnect_cleanup.get("generation") and
             disconnect_cleanup.get("cleanup_ok") is True and
             disconnect_cleanup.get("cleanup_code") == "",
             "ordinary final A disconnect did not successfully clean its new zero-connection generation")
        cleanup = await host.request("cleanup")
        need(cleanup.get("all_grants_revoked") is True and cleanup.get("released_clients", 0) >= 2,
             "final grant revocation did not run client-scope cleanup for both agents")
        evidence["revocation_and_cleanup"] = {
            "existing_connection_rejected": True, "reconnect_rejected": True,
            "transient_disconnect_cleanup": True,
            "parallel_disconnect_generation": offline_cleanup.get("generation"),
            "parallel_cleanup_ok": offline_cleanup.get("cleanup_ok"),
            "transient_resource_retained_after_one_close": retained_resource.get("active"),
            "transient_resource_released_at_zero_connections": released_resource.get("active") is False,
            "final_reconnect_disconnect_generation": disconnect_cleanup.get("generation"),
            "final_reconnect_cleanup_ok": disconnect_cleanup.get("cleanup_ok"),
            "released_client_scopes": cleanup.get("released_clients"),
        }
        final_stats = await host.request("stats")
        need(final_stats.get("producer_process_calls", 0) > 0,
             "simulated producer stopped before acceptance completed")
        need(final_stats.get("producer_nonzero_samples", 0) > 0,
             "simulated LiveRuntime producer never emitted nonzero output")
        need(final_stats.get("producer_rejected_blocks") == 0,
             "simulated LiveRuntime producer rejected one or more processing blocks")
        evidence["producer_final"] = {
            "process_calls": final_stats.get("producer_process_calls"),
            "frames": final_stats.get("producer_frames"),
            "nonzero_samples": final_stats.get("producer_nonzero_samples"),
            "rejected_blocks": final_stats.get("producer_rejected_blocks"),
            "main_head_unchanged": final_stats.get("main_head") == args.base_revision,
        }
        need(evidence["producer_final"]["main_head_unchanged"],
             "candidate work or human takeover changed the main branch")
        evidence["status"] = "passed"
        await host.request("finish", report=evidence)
        return evidence
    finally:
        if pressure_armed:
            try:
                await host.request("pressure", value=False)
            except Exception:
                pass
        for task in analysis_tasks:
            if not task.done():
                task.cancel()
        if analysis_tasks:
            await asyncio.gather(*analysis_tasks, return_exceptions=True)
        for client in (revoked_reconnect, client_b, client_a, client_a_mirror, first_a):
            if client is not None:
                await client.close()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--python", help="Python interpreter for MCP subprocesses (defaults to this driver's interpreter)")
    parser.add_argument("--python-root", required=True, help="Divisi SDK package root for MCP subprocesses")
    parser.add_argument("--socket", required=True)
    parser.add_argument("--grant-a", required=True)
    parser.add_argument("--grant-b", required=True)
    parser.add_argument("--identity-a", required=True)
    parser.add_argument("--identity-b", required=True)
    parser.add_argument("--base-revision", required=True)
    return parser.parse_args()


async def async_main(args: argparse.Namespace) -> int:
    try:
        await run(args)
        return 0
    except Exception as exc:
        failure = {"status": "failed", "error": f"{type(exc).__name__}: {exc}"}
        try:
            await HostControl().request("finish", report=failure)
        except Exception:
            pass
        print(failure["error"], file=sys.stderr)
        return 1


def main() -> int:
    args = parse_args()
    return asyncio.run(async_main(args))


if __name__ == "__main__":
    raise SystemExit(main())
