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

from .sdk import DivisiClient, DivisiError, read_grant_file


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
_JSON = {}
_TOOL_SPECS: dict[str, tuple[str, str, dict[str, Any]]] = {
    "inspect": ("inspect", "Inspect authorized project or object data at a revision.", _schema({
        "branch": _STRING, "revision": _STRING, "object": _STRING, "id": _STRING,
        "fields": {"type": "array", "items": _STRING}, "offset": _INT, "limit": _INT,
    })),
    "find": ("find", "Search project objects (only when the connected host advertises it).", _schema({
        "query": _STRING, "branch": _STRING, "revision": _STRING, "object": _STRING, "limit": _INT,
    }, ("query",))),
    "branch": ("branch", "Create a private candidate branch; never switches the active mix.", _schema({
        "name": _STRING, "from_revision": _STRING, "source_branch": _STRING,
        "idempotency_key": _STRING,
    }, ("name",))),
    "branches": ("branches", "List branches visible to this session.", _schema()),
    "edit": ("edit", "Validate and stage operations on a private candidate branch.", _schema({
        "branch": _STRING, "base_revision": _STRING,
        "ops": {"type": "array", "items": {"type": "object"}},
        "label": _STRING, "idempotency_key": _STRING,
    }, ("branch", "base_revision", "ops"))),
    "commit": ("commit", "Commit a staged candidate transaction on its explicit branch.", _schema({
        "branch": _STRING, "transaction_id": _STRING, "expected_head": _STRING,
        "idempotency_key": _STRING,
    }, ("branch", "transaction_id", "expected_head"))),
    "merge": ("merge", "Merge an authorized candidate revision into an explicit target.", _schema({
        "source_branch": _STRING, "source_revision": _STRING, "target_branch": _STRING,
        "expected_head": _STRING, "base_revision": _STRING,
        "selections": {"type": "array", "items": {"type": "object"}},
        "label": _STRING, "idempotency_key": _STRING,
    }, ("source_branch", "source_revision", "target_branch", "expected_head"))),
    "history": ("history", "List immutable revision metadata for an authorized branch.", _schema({
        "branch": _STRING, "offset": _INT, "limit": _INT,
    })),
    "rewind": ("rewind", "Create a new candidate branch from an older revision; never rewrite history.", _schema({
        "revision": _STRING, "name": _STRING, "idempotency_key": _STRING,
    }, ("revision",))),
    "diff": ("diff", "Compare two authorized immutable revisions.", _schema({
        "branch": _STRING, "base_revision": _STRING, "candidate_revision": _STRING,
        "offset": _INT, "limit": _INT,
    }, ("branch", "base_revision", "candidate_revision"))),
    "undo": ("undo", "Append a reverse commit to an authorized writable branch.", _schema({"branch": _STRING})),
    "redo": ("redo", "Append a forward commit to an authorized writable branch.", _schema({"branch": _STRING})),
    "listen": ("listen", "Request a bounded offline audition for an authorized snapshot.", _schema({
        "branch": _STRING, "revision": _STRING, "signal": _STRING, "device_id": _STRING,
        "stage": _STRING, "duration_ms": {"type": "number", "minimum": 0},
        "start_frame": _INT, "end_frame": _INT, "sample_rate": _INT,
        "format": _STRING, "channels": _STRING, "options": {"type": "object"},
    }, ("branch",), additional=True)),
    "observe": ("observe", "Request an off-screen view of an authorized snapshot.", _schema({
        "branch": _STRING, "revision": _STRING, "view": _STRING, "start": _JSON,
        "end": _JSON, "width": _INT, "height": _INT, "options": {"type": "object"},
    }, ("branch",), additional=True)),
    "analyze": ("analyze", "Request analysis only if the connected host advertises it.", _schema({}, additional=True)),
    "monitor": ("gateway.monitor.poll", "Poll authorized gateway events (requires a shared-monitor grant).", _schema({
        "after_sequence": _INT, "limit": {"type": "integer", "minimum": 1, "maximum": 100},
    })),
    "render": ("render", "Request a render only if the connected host advertises it.", _schema({}, additional=True)),
    "compare": ("compare", "Request a comparison only if the connected host advertises it.", _schema({}, additional=True)),
    "observation.status": ("observation.status", "Get owner-scoped observation job status.", _schema({"observation_id": _STRING}, ("observation_id",))),
    "observation.get": ("observation.get", "Get a completed owner-scoped observation result.", _schema({"observation_id": _STRING}, ("observation_id",))),
    "observation.cancel": ("observation.cancel", "Cancel an owner-scoped observation job.", _schema({"observation_id": _STRING}, ("observation_id",))),
}


def _dump(value: Any) -> str:
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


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
        tools: list[dict[str, Any]] = []
        for name, (method, description, schema) in _TOOL_SPECS.items():
            if method not in supported:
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
                    "instructions": "Use private candidate branches for experiments. listen/observe use an authorized immutable snapshot; media stays in scoped local references.",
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
            return self.client.branch(str(args["name"]), from_revision=args.get("from_revision"),
                                      source_branch=args.get("source_branch"), private=True,
                                      idempotency_key=args.get("idempotency_key"))
        if name == "edit":
            return self.client.edit(str(args["branch"]), str(args["base_revision"]), args["ops"],
                                    label=args.get("label", "Agent edit"),
                                    idempotency_key=args.get("idempotency_key"))
        if name == "commit":
            return self.client.commit(str(args["branch"]), str(args["transaction_id"]),
                                      str(args["expected_head"]), idempotency_key=args.get("idempotency_key"))
        if name == "merge":
            return self.client.merge(str(args["source_branch"]), str(args["source_revision"]),
                                     str(args["target_branch"]), str(args["expected_head"]),
                                     base_revision=args.get("base_revision"), selections=args.get("selections"),
                                     label=args.get("label"), idempotency_key=args.get("idempotency_key"))
        if name == "rewind":
            return self.client.rewind(str(args["revision"]), name=args.get("name"),
                                      idempotency_key=args.get("idempotency_key"))
        if name == "history":
            return self.client.history(args.get("branch"), offset=args.get("offset", 0), limit=args.get("limit", 100))
        if name == "inspect":
            return self.client.inspect(branch=args.get("branch"), revision=args.get("revision"),
                                       object=args.get("object"), id=args.get("id"), fields=args.get("fields"),
                                       offset=args.get("offset", 0), limit=args.get("limit", 100))
        if name == "find":
            return self.client.find(str(args["query"]), branch=args.get("branch"), revision=args.get("revision"),
                                    object=args.get("object"), limit=args.get("limit", 100))
        if name == "branches":
            return self.client.branches()
        if name == "diff":
            return self.client.diff(str(args["branch"]), str(args["base_revision"]),
                                    str(args["candidate_revision"]), offset=args.get("offset", 0),
                                    limit=args.get("limit", 100))
        if name in {"undo", "redo"}:
            return getattr(self.client, name)(args.get("branch"))
        if name == "listen":
            branch = args.pop("branch")
            revision = args.pop("revision", None)
            return self.client.listen(branch=branch, revision=revision, **args)
        if name == "observe":
            branch = args.pop("branch")
            revision = args.pop("revision", None)
            return self.client.observe(branch=branch, revision=revision, **args)
        if name == "analyze":
            return self.client.analyze(branch=args.get("branch", ""), revision=args.get("revision"),
                                       **{k: v for k, v in args.items() if k not in {"branch", "revision"}})
        if name == "monitor":
            return self.client.monitor(after_sequence=args.get("after_sequence"), limit=args.get("limit", 100))
        if name in {"render", "compare"}:
            return getattr(self.client, name)(**dict(args))
        if name.startswith("observation."):
            observation_id = str(args["observation_id"])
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
                if isinstance(final, dict) and "result" in final:
                    return final["result"]
                return final
            if state_name in {"failed", "error"}:
                details = status.get("error", status) if isinstance(status, dict) else status
                raise DivisiError("observation failed", code="OBSERVATION_FAILED", data=details)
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


async def _run(socket_path: str | None, grant: str | None, client_identity: str | None) -> None:
    client = DivisiClient(socket_path, client_identity=client_identity, grant=grant,
                          capabilities={"audio": False, "image": False,
                                        "structured_data": True, "local_file_refs": True})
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
    args = parser.parse_args(argv)
    try:
        grant = read_grant_file(args.grant_file) if args.grant_file else None
        asyncio.run(_run(args.socket, grant, args.client_identity))
        return 0
    except (ValueError, OSError) as exc:
        print(f"divisi.mcp: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
