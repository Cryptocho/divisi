"""Stdlib client for the local Divisi JSON-RPC gateway (API v1)."""
from __future__ import annotations

import json
import os
import socket
import threading
import uuid
import stat
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping, Sequence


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


_DEFAULT_CAPABILITIES = {
    "audio": False,
    "image": False,
    "structured_data": True,
    "local_file_refs": True,
}
_INLINE_MEDIA_KEYS = frozenset({"base64", "data_base64", "audio_base64", "image_base64"})


def _without_inline_media(value: Any, *, allow_inline_media: bool = False) -> Any:
    """Defensively keep media out of control JSON unless explicitly requested."""
    if allow_inline_media:
        return value
    if isinstance(value, list):
        return [_without_inline_media(item) for item in value]
    if isinstance(value, dict):
        omitted = False
        result: dict[str, Any] = {}
        for key, item in value.items():
            if str(key).lower() in _INLINE_MEDIA_KEYS:
                omitted = True
            else:
                result[key] = _without_inline_media(item)
        if omitted:
            result["inline_media_omitted"] = True
        return result
    return value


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
        if capabilities:
            unknown = set(capabilities) - self.capabilities.keys()
            if unknown:
                raise ValueError(f"unknown gateway capabilities: {', '.join(sorted(unknown))}")
            self.capabilities.update({key: bool(value) for key, value in capabilities.items()})
        if allow_inline_media:
            self.capabilities["audio"] = True
            self.capabilities["image"] = True
        self.timeout = timeout
        self.max_frame_bytes = max_frame_bytes
        self.allow_inline_media = allow_inline_media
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
        self.negotiated_capabilities: dict[str, Any] = {}
        self._methods: set[str] | None = None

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
                if not isinstance(result.get("capabilities"), dict):
                    raise DivisiError("gateway handshake capabilities must be an object", code="INVALID_HANDSHAKE")
                self.handshake = result
                self.client_id = result.get("client_id")
                self.session_id = result.get("session_id")
                self.negotiated_capabilities = dict(result.get("capabilities", {}))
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
                return self
            except BaseException:
                self.close()
                raise

    def close(self) -> None:
        with self._lock:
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
            self.negotiated_capabilities = {}
            self._methods = None
            self._inflight_id = None
            self._cancelled_id = None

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
                data = error.get("data") if isinstance(error, dict) else None
                domain_code = data.get("code") if isinstance(data, dict) else None
                raise DivisiError(
                    str(error.get("message", "JSON-RPC error")) if isinstance(error, dict) else "JSON-RPC error",
                    code=domain_code if domain_code is not None else (error.get("code") if isinstance(error, dict) else None),
                    data=data,
                    rpc_code=error.get("code") if isinstance(error, dict) and isinstance(error.get("code"), int) else None,
                )
            return _without_inline_media(response.get("result"), allow_inline_media=self.allow_inline_media)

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
        return key or uuid.uuid4().hex

    def inspect(self, *, branch: str | None = None, revision: str | None = None,
                object: str | None = None, id: str | None = None,
                fields: Sequence[str] | None = None, offset: int = 0, limit: int = 100) -> Any:
        p: dict[str, Any] = {"offset": offset, "limit": limit}
        for key, value in (("branch", branch), ("revision", revision), ("object", object), ("id", id)):
            if value is not None: p[key] = value
        if fields is not None: p["fields"] = list(fields)
        return self.call("inspect", p)

    def find(self, query: str, *, branch: str | None = None, revision: str | None = None,
             object: str | None = None, limit: int = 100) -> Any:
        p: dict[str, Any] = {"query": query, "limit": limit}
        if branch is not None: p["branch"] = branch
        if revision is not None: p["revision"] = revision
        if object is not None: p["object"] = object
        return self.call("find", p)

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

    def analyze(self, *, branch: str, revision: str | None = None, **options: Any) -> Any:
        return self._observe("analyze", branch=branch, revision=revision, options=options)

    def tap(self, *, branch: str, device_id: str, stage: str = "after",
            revision: str | None = None, **options: Any) -> Any:
        """Request a device tap through the supported `listen` observation method."""
        return self._observe("listen", branch=branch, revision=revision,
                             options={"signal": "device", "device_id": device_id,
                                      "stage": stage, **options})

    def _observe(self, method: str, *, branch: str, revision: str | None,
                 options: Mapping[str, Any]) -> Any:
        if not branch:
            raise ValueError(f"{method} requires an explicit branch")
        params = {"branch": branch, **dict(options)}
        if revision is not None:
            params["revision"] = revision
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

    def render(self, **options: Any) -> Any:
        return self.call("render", options)

    def compare(self, **options: Any) -> Any:
        return self.call("compare", options)
    def request(self, method: str, params: Mapping[str, Any] | None = None) -> Any:
        """Call a method and attach a session idempotency key to known mutations."""
        request_params = dict(params or {})
        if method in {"branch", "edit", "commit", "merge", "rewind", "undo", "redo"}:
            request_params.setdefault("idempotency_key", uuid.uuid4().hex)
        return self.call(method, request_params)

    def raw(self, method: str, params: Mapping[str, Any] | None = None) -> Any:
        """Call another gateway/session method without changing its contract."""
        return self.call(method, params)


Client = DivisiClient
__all__ = ["Client", "DivisiClient", "DivisiError", "MediaReference"]
