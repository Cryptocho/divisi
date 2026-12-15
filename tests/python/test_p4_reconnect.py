from __future__ import annotations

import json
import socket
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))

from divisi.cli import build_parser
from divisi.mcp import MCPBridge
from divisi.sdk import DivisiClient, DivisiError


class ReconnectGateway:
    """Small Unix-socket Gateway fixture for reconnect/resync contract tests."""

    def __init__(self, *, shared_monitor: bool = True, missing_history: bool = False,
                 lost_events: bool = False, continuous_events: bool = False):
        self.shared_monitor = shared_monitor
        self.missing_history = missing_history
        self.lost_events = lost_events
        self.continuous_events = continuous_events
        self.project_epoch = 7
        self.monitor_epoch = "monitor-a"
        self.temp = tempfile.TemporaryDirectory(prefix="divisi-p4-resync-")
        self.path = str(Path(self.temp.name) / "gateway.sock")
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(self.path)
        self.listener.listen(4)
        self.listener.settimeout(0.1)
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.handshakes: list[dict[str, Any]] = []
        self.requests: list[dict[str, Any]] = []
        self.connections: list[socket.socket] = []
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _reply(self, conn: socket.socket, request: dict[str, Any]) -> None:
        with self.lock:
            self.requests.append(request)
        method = request.get("method")
        if method == "gateway.handshake":
            params = request["params"]
            with self.lock:
                self.handshakes.append(params)
                number = len(self.handshakes)
            granted = bool(params.get("grant"))
            result = {
                "api_version": 1,
                "protocol": {"name": "divisi.local-jsonrpc", "framing": "newline-delimited-utf8", "version": 1},
                "client_id": "grant-client" if granted else f"anonymous-{number}",
                "session_id": f"session-{number}",
                "project_epoch": self.project_epoch,
                "monitor_epoch": self.monitor_epoch,
                "capabilities": params["capabilities"],
                "scope": {"shared_monitor": self.shared_monitor and granted},
                "methods": ["branches", "inspect", "diff"] +
                           (["gateway.monitor.poll"] if self.shared_monitor and granted else []),
            }
            response = {"jsonrpc": "2.0", "id": request["id"], "result": result}
        else:
            params = request.get("params", {})
            if method == "branches":
                response = {"result": {"branches": [{"name": "take-a", "head_revision": "r2"}]}}
            elif method == "inspect":
                if params.get("branch") != "take-a" or params.get("revision") != "r2":
                    response = {"error": {"code": -32004, "message": "not authorized",
                                          "data": {"code": "PERMISSION_DENIED"}}}
                else:
                    response = {"result": {
                        "branch": "take-a", "revision": "r2", "object": "summary",
                        "data": {"id": "project-safe", "name": "Authorized", "revision": "r2", "tracks": 1},
                    }}
            elif method == "diff":
                if (self.missing_history or params.get("base_revision") not in {"r1", "r2"} or
                        params.get("candidate_revision") != "r2"):
                    response = {"error": {"code": -32004, "message": "revision unavailable",
                                          "data": {"code": "PERMISSION_DENIED"}}}
                else:
                    changes = ([{"selector": {"entity": "track", "id": "lead"},
                                 "before": {"name": "Lead"}, "after": {"name": "Lead 2"}}]
                               if params["base_revision"] == "r1" else [])
                    offset = params.get("offset", 0)
                    limit = params.get("limit", 100)
                    page = changes[offset:offset + limit]
                    response = {"result": {
                        "branch": "take-a", "base_revision": params["base_revision"],
                        "candidate_revision": "r2", "offset": offset, "total": len(changes),
                        "has_more": offset + len(page) < len(changes), "changes": page,
                    }}
            elif method == "gateway.monitor.poll":
                after = params.get("after_sequence", 0)
                high_water = None if self.continuous_events else 43
                if high_water is not None and after > high_water:
                    response = {"jsonrpc": "2.0", "id": request["id"], "result": {
                        "events": [], "next_sequence": high_water,
                        "lost_events": False, "cursor_ahead": True,
                        "project_epoch": self.project_epoch, "monitor_epoch": self.monitor_epoch,
                    }}
                    wire = (json.dumps(response, separators=(",", ":")) + "\n").encode()
                    try:
                        conn.sendall(wire)
                    except OSError:
                        pass
                    return
                numbers = (range(after + 1, after + 101) if self.continuous_events
                           else ((42, 43) if after >= 41 else (2, 3)))
                page = [{"sequence": n, "event": {"branch": "take-a", "revision": f"r{n}"}}
                        for n in numbers if n > after]
                response = {"result": {
                    "events": page, "next_sequence": page[-1]["sequence"] if page else after,
                    "lost_events": self.lost_events, "cursor_ahead": False,
                    "project_epoch": self.project_epoch, "monitor_epoch": self.monitor_epoch,
                }}
            else:
                response = {"result": {"ok": True}}
            response = {"jsonrpc": "2.0", "id": request["id"], **response}
        wire = (json.dumps(response, separators=(",", ":")) + "\n").encode()
        try:
            conn.sendall(wire)
        except OSError:
            pass

    def _serve_connection(self, conn: socket.socket) -> None:
        with conn:
            buffer = bytearray()
            while not self.stop.is_set():
                try:
                    chunk = conn.recv(65536)
                except OSError:
                    return
                if not chunk:
                    return
                buffer.extend(chunk)
                while b"\n" in buffer:
                    line, _, remainder = buffer.partition(b"\n")
                    buffer[:] = remainder
                    if line:
                        try:
                            request = json.loads(line.decode("utf-8"))
                        except (json.JSONDecodeError, UnicodeError):
                            return
                        self._reply(conn, request)

    def _serve(self) -> None:
        while not self.stop.is_set():
            try:
                conn, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            self.connections.append(conn)
            threading.Thread(target=self._serve_connection, args=(conn,), daemon=True).start()

    def close(self) -> None:
        self.stop.set()
        try:
            self.listener.close()
        except OSError:
            pass
        for conn in self.connections:
            try:
                conn.shutdown(socket.SHUT_RDWR)
                conn.close()
            except OSError:
                pass
        self.thread.join(timeout=1)
        self.temp.cleanup()

    def __enter__(self) -> "ReconnectGateway":
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()


class P4ReconnectTests(unittest.TestCase):
    def test_grant_reconnect_reads_diff_and_resumes_cursor_across_new_session(self) -> None:
        with ReconnectGateway() as gateway:
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            try:
                client.connect()
                previous_client = client.client_id
                previous_session = client.session_id
                client.reconnect()
                result = client.resync(
                    "take-a", "r1", after_sequence=41,
                    pending_transactions=[{"branch": "take-a", "base_revision": "r1",
                                          "transaction_id": "tx-old"}],
                )
                self.assertEqual(result["head_revision"], "r2")
                self.assertTrue(result["head_changed"])
                self.assertEqual(result["summary"]["revision"], "r2")
                self.assertEqual(result["diff"]["changes"], [{
                    "selector": {"entity": "track", "id": "lead"},
                    "before": {"name": "Lead"}, "after": {"name": "Lead 2"},
                }])
                self.assertFalse(result["diff"]["has_more"])
                self.assertTrue(result["history_available"])
                self.assertTrue(result["event_stream_available"])
                self.assertTrue(result["event_continuous"])
                self.assertTrue(result["event_batch_complete"])
                self.assertFalse(result["lost_events"])
                self.assertEqual(result["event_cursor"], 43)
                self.assertEqual([item["sequence"] for item in result["events"]], [42, 43])
                self.assertEqual(result["identity"]["client_id"], previous_client)
                self.assertEqual(result["identity"]["previous_session_id"], previous_session)
                self.assertFalse(result["identity"]["client_changed"])
                self.assertTrue(result["identity"]["session_changed"])
                self.assertEqual(result["transactions"][0]["status"], "stale")
                self.assertTrue(all(item["client_identity"] == "producer-a" and
                                    item["grant"] == "host-grant" for item in gateway.handshakes))
                polls = [item for item in gateway.requests if item["method"] == "gateway.monitor.poll"]
                self.assertEqual(polls[0]["params"]["after_sequence"], 41)
                followup = client.resync("take-a", "r2", after_sequence=result["event_cursor"])
                self.assertFalse(followup["identity"]["session_changed"])
                self.assertTrue(followup["event_continuous"])
                self.assertTrue(followup["event_batch_complete"])
                self.assertFalse(any(item["method"] in {"edit", "commit", "branch", "merge"}
                                     for item in gateway.requests))
                bridge = MCPBridge(client)
                tools = bridge._tools()
                self.assertIn("resync", {tool["name"] for tool in tools})
                resync_tool = next(tool for tool in tools if tool["name"] == "resync")
                properties = resync_tool["inputSchema"]["properties"]
                self.assertIn("previous_project_epoch", properties)
                self.assertIn("previous_monitor_epoch", properties)
                routed: dict[str, Any] = {}
                original_resync = client.resync

                def capture_resync(branch: str, known_revision: str, **kwargs: Any) -> dict[str, Any]:
                    routed.update(kwargs)
                    return {}

                client.resync = capture_resync  # type: ignore[method-assign]
                bridge._invoke_sync("resync", {
                    "branch": "take-a", "known_revision": "r2",
                    "after_sequence": 43, "previous_project_epoch": 7,
                    "previous_monitor_epoch": "monitor-a",
                })
                client.resync = original_resync  # type: ignore[method-assign]
                self.assertEqual(routed["previous_project_epoch"], 7)
                self.assertEqual(routed["previous_monitor_epoch"], "monitor-a")
            finally:
                client.close()

    def test_resync_serializes_connection_state_against_concurrent_close(self) -> None:
        with ReconnectGateway() as gateway:
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            entered = threading.Event()
            continue_resync = threading.Event()
            closed = threading.Event()
            errors: list[BaseException] = []
            original_heads = client._resync_branch_heads

            def blocked_heads() -> dict[str, str]:
                entered.set()
                if not continue_resync.wait(2):
                    raise RuntimeError("test did not release the blocked resync")
                return original_heads()

            client._resync_branch_heads = blocked_heads  # type: ignore[method-assign]

            def run_resync() -> None:
                try:
                    client.resync("take-a", "r1")
                except BaseException as error:
                    errors.append(error)

            client.connect()
            resync_thread = threading.Thread(target=run_resync)
            resync_thread.start()
            self.assertTrue(entered.wait(1))
            close_thread = threading.Thread(target=lambda: (client.close(), closed.set()))
            close_thread.start()
            self.assertFalse(closed.wait(0.05))
            continue_resync.set()
            resync_thread.join(timeout=2)
            close_thread.join(timeout=2)
            self.assertFalse(resync_thread.is_alive())
            self.assertFalse(close_thread.is_alive())
            self.assertEqual(errors, [])
            self.assertTrue(closed.is_set())

    def test_anonymous_reconnect_is_not_identity_or_event_resume(self) -> None:
        with ReconnectGateway() as gateway:
            client = DivisiClient(gateway.path, client_identity="anonymous-client")
            try:
                client.connect()
                previous_client = client.client_id
                client.reconnect()
                result = client.resync(
                    "take-a", "r2", after_sequence=41,
                    pending_transactions=[{"branch": "take-a", "base_revision": "r2",
                                          "transaction_id": "tx-old"}],
                )
                self.assertNotEqual(result["identity"]["client_id"], previous_client)
                self.assertTrue(result["identity"]["client_changed"])
                self.assertTrue(result["identity"]["session_changed"])
                self.assertFalse(result["event_stream_available"])
                self.assertFalse(result["event_continuous"])
                self.assertIsNone(result["events"])
                self.assertIsNone(result["event_cursor"])
                self.assertEqual(result["transactions"][0]["status"], "unverified")
                self.assertTrue(result["transactions"][0]["owner_changed"])
                self.assertFalse(any(item["method"] == "gateway.monitor.poll" for item in gateway.requests))
                self.assertIn("resync", {tool["name"] for tool in MCPBridge(client)._tools()})
                before = len(gateway.requests)
                with self.assertRaises(DivisiError) as raised:
                    client.resync("foreign-branch", "r1")
                self.assertEqual(raised.exception.code, "PERMISSION_DENIED")
                self.assertFalse(any(item["method"] in {"inspect", "diff"} for item in gateway.requests[before:]))
            finally:
                client.close()

    def test_session_epoch_resets_stale_high_cursor_and_reports_new_epoch(self) -> None:
        with ReconnectGateway() as gateway:
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            try:
                result = client.resync(
                    "take-a", "r1", after_sequence=99999,
                    previous_client_id="grant-client", previous_session_id="old-session",
                    previous_project_epoch=7, previous_monitor_epoch="monitor-a",
                )
                self.assertFalse(result["identity"]["client_changed"])
                self.assertTrue(result["identity"]["session_changed"])
                self.assertEqual(result["event_cursor"], 3)
                self.assertFalse(result["event_continuous"])
                self.assertTrue(result["cursor_ahead"])
                self.assertTrue(result["event_batch_complete"])
                polls = [item for item in gateway.requests if item["method"] == "gateway.monitor.poll"]
                self.assertEqual(polls[0]["params"]["after_sequence"], 99999)
                self.assertEqual(polls[1]["params"]["after_sequence"], 0)
            finally:
                client.close()

    def test_explicit_old_session_does_not_inherit_cached_new_stream_epoch(self) -> None:
        with ReconnectGateway() as gateway:
            gateway.monitor_epoch = "monitor-new"
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            try:
                # Cache the current stream identity, then supply a stale cursor
                # belonging to an older session without its monitor epoch.
                client.resync("take-a", "r1")
                result = client.resync(
                    "take-a", "r1", after_sequence=41,
                    previous_session_id="old-session",
                )

                self.assertEqual(result["identity"]["previous_session_id"], "old-session")
                self.assertEqual(result["event_cursor"], 3)
                self.assertEqual([event["sequence"] for event in result["events"]], [2, 3])
                self.assertFalse(result["event_continuous"])
                polls = [item for item in gateway.requests if item["method"] == "gateway.monitor.poll"]
                self.assertEqual(polls[2]["params"]["after_sequence"], 0)
            finally:
                client.close()

    def test_project_and_monitor_epoch_change_resets_persisted_cursor(self) -> None:
        with ReconnectGateway() as gateway:
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            try:
                client.connect()
                client.close()
                gateway.project_epoch = 8
                gateway.monitor_epoch = "monitor-b"
                client.connect()
                result = client.resync(
                    "take-a", "r1", after_sequence=41,
                    previous_project_epoch=7, previous_monitor_epoch="monitor-a",
                )
                self.assertEqual(result["project_epoch"], 8)
                self.assertEqual(result["monitor_epoch"], "monitor-b")
                self.assertFalse(result["event_continuous"])
                polls = [item for item in gateway.requests if item["method"] == "gateway.monitor.poll"]
                self.assertEqual(polls[0]["params"]["after_sequence"], 0)
            finally:
                client.close()

    def test_event_loss_is_explicit_and_monitor_drain_is_bounded(self) -> None:
        with ReconnectGateway(lost_events=True) as gateway:
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            try:
                result = client.resync(
                    "take-a", "r1", after_sequence=1,
                    previous_project_epoch=7, previous_monitor_epoch="monitor-a",
                )
                self.assertTrue(result["lost_events"])
                self.assertFalse(result["event_continuous"])
            finally:
                client.close()
        with ReconnectGateway(continuous_events=True) as gateway:
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            try:
                result = client.resync("take-a", "r2")
                self.assertEqual(len(result["events"]), 2000)
                self.assertEqual(result["event_cursor"], 2000)
                self.assertFalse(result["event_batch_complete"])
                self.assertEqual(
                    len([item for item in gateway.requests if item["method"] == "gateway.monitor.poll"]),
                    20,
                )
            finally:
                client.close()

    def test_missing_history_and_cli_resume_arguments(self) -> None:
        with ReconnectGateway(missing_history=True) as gateway:
            client = DivisiClient(gateway.path, client_identity="producer-a", grant="host-grant")
            try:
                result = client.resync("take-a", "old-unavailable")
                self.assertFalse(result["history_available"])
                self.assertIsNone(result["diff"])
                self.assertEqual(result["history_error"], "base_revision_unavailable")
                self.assertEqual(result["summary"]["revision"], "r2")
            finally:
                client.close()
        args = build_parser().parse_args([
            "resync", "--branch", "take-a", "--known-revision", "r1",
            "--after-sequence", "7", "--previous-client-id", "client-a",
            "--previous-project-epoch", "7", "--previous-monitor-epoch", "monitor-a",
            "--pending-transactions", '[{"branch":"take-a","base_revision":"r1","transaction_id":"tx"}]',
        ])
        self.assertEqual(args.command, "resync")
        self.assertEqual(args.after_sequence, 7)
        self.assertEqual(args.previous_client_id, "client-a")
        self.assertEqual(args.previous_project_epoch, 7)
        self.assertEqual(args.previous_monitor_epoch, "monitor-a")


if __name__ == "__main__":
    unittest.main()
