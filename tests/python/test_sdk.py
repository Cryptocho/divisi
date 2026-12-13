from __future__ import annotations

import base64
import hashlib
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))

from divisi.sdk import (
    AnalysisSignal, CompareMember, DivisiClient, DivisiError, read_grant_file,
)  # noqa: E402


class SocketGatewayMock:
    """Real AF_UNIX newline-JSON-RPC peer used by SDK and CLI tests."""

    def __init__(self, handler: Callable[[dict[str, Any]], dict[str, Any]] | None = None,
                 methods: list[str] | None = None, *, expected_identity: str | None = None,
                 expected_grant: str | None = None, scope: dict[str, Any] | None = None):
        self.expected_identity = expected_identity
        self.expected_grant = expected_grant
        self.scope = scope
        self.temp = tempfile.TemporaryDirectory(prefix="divisi-gw-")
        self.path = str(Path(self.temp.name) / "gateway.sock")
        self.methods = methods or ["branch", "edit", "commit", "inspect", "listen",
                                   "observe", "observation.status", "observation.get",
                                   "observation.cancel", "branches", "history"]
        self.handler = handler or (lambda request: {"result": {"ok": True}})
        self.requests: list[dict[str, Any]] = []
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self.cancel_event = threading.Event()
        self._request_events: dict[str, threading.Event] = {}
        self._connections: list[socket.socket] = []
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(self.path)
        self.listener.listen(4)
        self.listener.settimeout(0.1)
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()
    def _record(self, request: dict[str, Any]) -> None:
        method = str(request.get("method"))
        with self._lock:
            self.requests.append(request)
            self._request_events.setdefault(method, threading.Event()).set()

    def wait_for(self, method: str, timeout: float = 2.0) -> bool:
        with self._lock:
            event = self._request_events.setdefault(method, threading.Event())
        return event.wait(timeout)
    def _reply(self, conn: socket.socket, request: dict[str, Any]) -> None:
        self._record(request)
        method = request.get("method")
        if method == "gateway.handshake":
            params = request["params"]
            mismatch = ((self.expected_identity is not None and
                         params.get("client_identity") != self.expected_identity) or
                        (self.expected_grant is not None and params.get("grant") != self.expected_grant))
            if mismatch:
                response = {"jsonrpc": "2.0", "id": request["id"],
                            "error": {"code": -32000, "message": "grant identity mismatch",
                                      "data": {"code": "GRANT_IDENTITY_MISMATCH"}}}
            else:
                result = {
                    "api_version": 1,
                    "protocol": {"name": "divisi.local-jsonrpc", "framing": "newline-delimited-utf8", "version": 1},
                    "session_id": "session-test", "client_id": "client-test",
                    "capabilities": params["capabilities"], "methods": self.methods,
                }
                if self.scope is not None:
                    result["scope"] = self.scope
                response = {"jsonrpc": "2.0", "id": request["id"], "result": result}
        elif method in {"$/cancelRequest", "notifications/cancelled"}:
            self.cancel_event.set()
            original = request.get("params", {}).get("id", request.get("params", {}).get("requestId"))
            response = {"jsonrpc": "2.0", "id": original,
                        "error": {"code": -32800, "message": "request cancelled"}}
        elif "id" not in request:
            return
        else:
            response_data = self.handler(request)
            if method == "slow" and self.cancel_event.is_set():
                return
            response = {"jsonrpc": "2.0", "id": request["id"], **response_data}
        wire = (json.dumps(response, ensure_ascii=False, separators=(",", ":")) + "\n").encode("utf-8")
        try:
            conn.sendall(wire)
        except OSError:
            pass

    def _serve_conn(self, conn: socket.socket) -> None:
        with conn:
            buffer = bytearray()
            while not self._stop.is_set():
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
                    if not line:
                        continue
                    try:
                        request = json.loads(line.decode("utf-8"))
                    except (json.JSONDecodeError, UnicodeError):
                        return
                    threading.Thread(target=self._reply, args=(conn, request), daemon=True).start()

    def _serve(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            self._connections.append(conn)
            threading.Thread(target=self._serve_conn, args=(conn,), daemon=True).start()

    def close(self) -> None:
        self._stop.set()
        try:
            self.listener.close()
        except OSError:
            pass
        for conn in self._connections:
            try:
                conn.shutdown(socket.SHUT_RDWR)
                conn.close()
            except OSError:
                pass
        self.thread.join(timeout=1)
        self.temp.cleanup()

    def __enter__(self) -> "SocketGatewayMock":
        return self

    def __exit__(self, *exc: Any) -> None:
        self.close()


class SDKTests(unittest.TestCase):
    def test_handshake_private_branch_unicode_and_idempotent_edit_on_same_socket(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            method = request["method"]
            if method == "branch":
                return {"result": {"branch": request["params"]["name"], "private": True}}
            if method == "edit":
                return {"result": {"transaction_id": "tx-1"}}
            if method == "listen":
                return {"result": {"observation_id": "obs-1", "state": "queued", "note": "试听候选"}}
            return {"result": {"ok": True}}

        with SocketGatewayMock(handler) as gateway:
            with DivisiClient(gateway.path, client_identity="sdk-test") as client:
                branch = client.branch("候选-甲", from_revision="r42")
                staged = client.edit("候选-甲", "r42", [{"op": "parameter.set", "target": "filter/cutoff",
                                                            "value": 12000, "unit": "Hz"}], label="滤波器微调")
                audition = client.listen(branch="候选-甲", revision="r42", signal="mix")
                self.assertEqual(branch["branch"], "候选-甲")
                self.assertEqual(staged["transaction_id"], "tx-1")
                self.assertEqual(audition["note"], "试听候选")
                self.assertTrue(client.supports("listen"))
                self.assertFalse(client.supports("analyze"))
            methods = [r["method"] for r in gateway.requests]
            self.assertEqual(methods.count("gateway.handshake"), 1)
            self.assertEqual(gateway.requests[0]["params"]["capabilities"], {
                "audio": False, "image": False, "structured_data": True,
                "local_file_refs": True, "inline_media": False,
            })
            branch_request = next(r for r in gateway.requests if r["method"] == "branch")
            edit_request = next(r for r in gateway.requests if r["method"] == "edit")
            self.assertTrue(branch_request["params"]["private"])
            self.assertTrue(branch_request["params"]["idempotency_key"])
            self.assertTrue(edit_request["params"]["idempotency_key"])
            self.assertEqual(edit_request["params"]["label"], "滤波器微调")

    def test_structured_errors_and_inline_media_are_safely_handled(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "bad":
                return {"error": {"code": -32000, "message": "stale", "data": {
                    "code": "STALE_REVISION", "current_head": "r9"}}}
            return {"result": {"media_ref": {"path": "/private/cache/a.wav", "mime_type": "audio/wav"},
                               "audio_base64": "secret", "data_base64": "secret"}}

        with SocketGatewayMock(handler) as gateway:
            with DivisiClient(gateway.path) as client:
                with self.assertRaises(DivisiError) as raised:
                    client.call("bad")
                self.assertEqual(raised.exception.code, "STALE_REVISION")
                self.assertEqual(raised.exception.data["current_head"], "r9")
                media = client.call("media")
                self.assertEqual(media["media_ref"]["path"], "/private/cache/a.wav")
                self.assertNotIn("audio_base64", media)
                self.assertNotIn("data_base64", media)
                self.assertTrue(media["inline_media_omitted"])

    def test_cancel_current_sends_gateway_control_notification(self) -> None:
        entered = threading.Event()
        errors: list[BaseException] = []
        gateway_ref: list[SocketGatewayMock] = []

        def handler(request: dict[str, Any]) -> dict[str, Any]:
            entered.set()
            gateway_ref[0].cancel_event.wait(2)
            return {"result": {"unexpected": True}}

        with SocketGatewayMock(handler) as gateway:
            gateway_ref.append(gateway)
            client = DivisiClient(gateway.path)
            client.connect()
            def invoke() -> None:
                try:
                    client.call("slow")
                except BaseException as exc:
                    errors.append(exc)
            thread = threading.Thread(target=invoke)
            thread.start()
            self.assertTrue(entered.wait(2))
            self.assertTrue(client.cancel_current())
            thread.join(timeout=2)
            self.assertFalse(thread.is_alive())
            self.assertTrue(any(req["method"] == "$/cancelRequest" for req in gateway.requests))
            client.close()
        self.assertTrue(errors)
        self.assertIsInstance(errors[0], DivisiError)
        self.assertEqual(errors[0].rpc_code, -32800)

    def test_cli_grant_file_uses_host_identity_and_rejects_mismatch_without_leaking_token(self) -> None:
        token = "fake-host-grant-never-log"
        with tempfile.TemporaryDirectory(prefix="divisi-grant-") as directory:
            grant_path = Path(directory) / "grant"
            grant_path.write_text(token + "\n", encoding="utf-8")
            grant_path.chmod(0o600)
            self.assertEqual(read_grant_file(grant_path), token)
            env = dict(os.environ)
            env["PYTHONPATH"] = str(ROOT / "python")
            env.pop("DIVISI_GRANT", None)
            with SocketGatewayMock(expected_identity="bound-client", expected_grant=token) as gateway:
                result = subprocess.run([
                    sys.executable, "-m", "divisi.cli", "--socket", gateway.path,
                    "--client-identity", "bound-client", "--grant-file", str(grant_path),
                    "request", "inspect", "--params", "{}",
                ], cwd=ROOT, env=env, text=True, capture_output=True, check=False)
                self.assertEqual(result.returncode, 0, result.stderr)
                handshake = next(r for r in gateway.requests if r["method"] == "gateway.handshake")
                self.assertEqual(handshake["params"]["client_identity"], "bound-client")
                self.assertEqual(handshake["params"]["grant"], token)
                self.assertNotIn(token, result.stdout + result.stderr)
            with SocketGatewayMock(expected_identity="bound-client", expected_grant=token) as gateway:
                result = subprocess.run([
                    sys.executable, "-m", "divisi.cli", "--socket", gateway.path,
                    "--client-identity", "wrong-client", "--grant-file", str(grant_path),
                    "request", "inspect", "--params", "{}",
                ], cwd=ROOT, env=env, text=True, capture_output=True, check=False)
                self.assertEqual(result.returncode, 2)
                self.assertIn("GRANT_IDENTITY_MISMATCH", result.stderr)
                self.assertNotIn(token, result.stdout + result.stderr)
            grant_path.chmod(0o644)
            with self.assertRaisesRegex(ValueError, "permissions"):
                read_grant_file(grant_path)
    def test_cli_help_contains_private_branch_unicode_audition_example(self) -> None:
        env = dict(os.environ)
        env["PYTHONPATH"] = str(ROOT / "python")
        result = subprocess.run([sys.executable, "-m", "divisi.cli", "--help"],
                                cwd=ROOT, env=env, text=True, capture_output=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("branch create", result.stdout)
        self.assertIn("listen --branch", result.stdout)
        self.assertIn("滤波器微调", result.stdout)
        self.assertIn("candidates stay private", result.stdout)
        self.assertIn("transaction-id-from-edit", result.stdout)
        self.assertIn("Keep the shell open through branch/edit/commit", result.stdout)

    def test_cli_request_command_auto_adds_idempotency_key(self) -> None:
        with SocketGatewayMock() as gateway:
            env = dict(os.environ)
            env["PYTHONPATH"] = str(ROOT / "python")
            result = subprocess.run([
                sys.executable, "-m", "divisi.cli", "--socket", gateway.path,
                "request", "edit", "--params", '{"branch":"候选","ops":[]}',
            ], cwd=ROOT, env=env, text=True, capture_output=True, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            request = next(r for r in gateway.requests if r["method"] == "edit")
            self.assertTrue(request["params"]["idempotency_key"])

    def test_cli_shell_keeps_candidate_owner_for_branch_edit_commit_listen(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "edit":
                return {"result": {"transaction_id": "tx-shell"}}
            if request["method"] == "listen":
                return {"result": {"observation_id": "obs-shell", "media_ref": {"path": "/scope/a.wav"}}}
            return {"result": {"ok": True}}

        with SocketGatewayMock(handler) as gateway:
            env = dict(os.environ)
            env["PYTHONPATH"] = str(ROOT / "python")
            commands = "\n".join([
                "branch create take-b --from-revision r42",
                "edit --branch take-b --base-revision r42 --label '滤波器微调' --ops '[{\"op\":\"parameter.set\",\"target\":\"lead-filter/cutoff\",\"value\":12000,\"unit\":\"Hz\"}]'",
                "commit --branch take-b --transaction-id tx-shell --expected-head r42",
                "listen --branch take-b --revision r43 --params '{\"signal\":\"mix\"}'",
                "quit",
                "",
            ])
            completed = subprocess.run([sys.executable, "-m", "divisi.cli", "--socket", gateway.path, "shell"],
                                       cwd=ROOT, env=env, input=commands, text=True,
                                       capture_output=True, timeout=10, check=False)
            self.assertEqual(completed.returncode, 0, completed.stderr)
            methods = [r["method"] for r in gateway.requests]
            self.assertEqual(methods.count("gateway.handshake"), 1)
            self.assertEqual([m for m in methods if m != "gateway.handshake"],
                             ["branch", "edit", "commit", "listen"])
            for method in ("branch", "edit", "commit", "listen"):
                self.assertTrue(any(r["method"] == method for r in gateway.requests))
            edit = next(r for r in gateway.requests if r["method"] == "edit")
            self.assertEqual(edit["params"]["label"], "滤波器微调")
            self.assertIn("/scope/a.wav", completed.stdout)
            self.assertIn("divisi> ", completed.stderr)


    def test_analyze_and_compare_send_tagged_signals_and_offline_taps(self) -> None:
        methods = ["analyze", "compare"]

        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "analyze":
                return {"result": {"heard": False, "seed": request["params"]["seed"],
                                   "modality_activity": {"audio": "metrics_only"}}}
            if request["method"] == "compare":
                return {"result": {"heard": False,
                                   "members": [{"seed": request["params"]["seed"]}]}}
            return {"result": {"ok": True}}

        with SocketGatewayMock(handler, methods=methods) as gateway:
            with DivisiClient(gateway.path) as client:
                analyzed = client.analyze(
                    branch="candidate", revision="r1", start_frame=0, end_frame=48_000,
                    signal=AnalysisSignal.probe("synth/voice/0/out"),
                    taps=["filter/in"], tap_preview_points=4, outputs=["metrics"],
                    seed=0,
                    idempotency_key="analysis-retry",
                )
                compared = client.compare(
                    [CompareMember.committed("candidate", "r1"),
                     CompareMember.staged_preview("candidate", "r1", "tx-1")],
                    start_frame=0, end_frame=48_000,
                    signal=AnalysisSignal.track("lead"), taps=["filter/in"],
                    tap_preview_points=2, outputs=["metrics"],
                    seed=(1 << 64) - 1,
                    difference={"reference_index": 0, "candidate_index": 1,
                                "reference_start_frame": 0, "candidate_start_frame": 0,
                                "frame_count": 48_000, "candidate_gain": 1.0,
                                "sign": "candidate_minus_reference"},
                )
            analyze_params = next(r["params"] for r in gateway.requests if r["method"] == "analyze")
            compare_params = next(r["params"] for r in gateway.requests if r["method"] == "compare")
        self.assertFalse(analyzed["heard"])
        self.assertFalse(compared["heard"])
        self.assertEqual(analyzed["seed"], 0)
        self.assertEqual(compared["members"][0]["seed"], (1 << 64) - 1)
        self.assertEqual(analyze_params["signal"], {"kind": "probe", "probe_id": "synth/voice/0/out"})
        self.assertEqual(analyze_params["taps"], ["filter/in"])
        self.assertEqual(analyze_params["tap_preview_points"], 4)
        self.assertNotIn("track_id", analyze_params)
        self.assertEqual(analyze_params["idempotency_key"], "analysis-retry")
        self.assertTrue(compare_params["idempotency_key"])
        self.assertEqual(compare_params["signal"], {"kind": "track", "track_id": "lead", "solo": False})
        self.assertEqual(compare_params["members"], [
            {"branch": "candidate", "revision": "r1"},
            {"branch": "candidate", "base_revision": "r1", "transaction_id": "tx-1"},
        ])
        self.assertTrue(all("member_id" not in member and "preview" not in member
                            for member in compare_params["members"]))
        self.assertNotIn("analyze.taps", [r["method"] for r in gateway.requests])

    def test_multi_track_solo_uses_track_signal_kind_and_explicit_solo(self) -> None:
        with SocketGatewayMock(methods=["analyze"]) as gateway:
            with DivisiClient(gateway.path) as client:
                client.analyze(
                    branch="candidate", start_frame=0, end_frame=1,
                    signal=AnalysisSignal.solo_group(["lead", "bass"]),
                )
                with self.assertRaisesRegex(ValueError, "unsupported tagged signal"):
                    client.analyze(
                        branch="candidate", start_frame=0, end_frame=1,
                        signal={"kind": "solo", "track_ids": ["lead", "bass"]},
                    )
                with self.assertRaisesRegex(ValueError, "explicit solo"):
                    client.analyze(
                        branch="candidate", start_frame=0, end_frame=1,
                        signal={"kind": "track", "track_id": "lead"},
                    )
        params = next(r["params"] for r in gateway.requests if r["method"] == "analyze")
        self.assertEqual(params["signal"], {
            "kind": "track", "track_ids": ["lead", "bass"], "solo": True,
        })

    def test_analyze_seed_validates_unsigned_64bit_bounds(self) -> None:
        maximum = (1 << 64) - 1
        with SocketGatewayMock(methods=["analyze"]) as gateway:
            with DivisiClient(gateway.path) as client:
                client.analyze(branch="candidate", start_frame=0, end_frame=1, seed=0)
                client.analyze(branch="candidate", start_frame=0, end_frame=1, seed=maximum)
                for invalid in (True, False, -1, maximum + 1, 1.0, "0"):
                    with self.subTest(seed=invalid):
                        with self.assertRaisesRegex(ValueError, "unsigned 64-bit"):
                            client.analyze(branch="candidate", start_frame=0, end_frame=1, seed=invalid)
        seeds = [request["params"]["seed"] for request in gateway.requests
                 if request["method"] == "analyze"]
        self.assertEqual(seeds, [0, maximum])

    def test_idempotency_keys_are_bounded_to_128_characters(self) -> None:
        methods = ["analyze"]
        with SocketGatewayMock(methods=methods) as gateway:
            with DivisiClient(gateway.path) as client:
                client.analyze(
                    branch="candidate", start_frame=0, end_frame=1,
                    idempotency_key="k" * 128,
                )
                with self.assertRaisesRegex(ValueError, "128 characters"):
                    client.analyze(
                        branch="candidate", start_frame=0, end_frame=1,
                        idempotency_key="k" * 129,
                    )
                with self.assertRaisesRegex(ValueError, "128 characters"):
                    client.request("analyze", {"idempotency_key": "k" * 129})
        keys = [request["params"]["idempotency_key"] for request in gateway.requests
                if request["method"] == "analyze"]
        self.assertEqual(keys, ["k" * 128])

    def test_find_and_inspect_accept_owner_scoped_preview_selectors(self) -> None:
        methods = ["find", "inspect"]
        with SocketGatewayMock(methods=methods) as gateway:
            with DivisiClient(gateway.path) as client:
                client.find("cutoff", branch="candidate", base_revision="r1",
                            transaction_id="tx-1", entity="device", offset=3, limit=20)
                client.inspect(
                    branch="candidate", base_revision="r1", transaction_id="tx-1",
                    object="selection",
                    selectors=[{"entity": "track", "id": "lead", "field": "name"}],
                )
        find_params = next(r["params"] for r in gateway.requests if r["method"] == "find")
        inspect_params = next(r["params"] for r in gateway.requests if r["method"] == "inspect")
        self.assertEqual(find_params["entity"], "device")
        self.assertEqual((find_params["base_revision"], find_params["transaction_id"]), ("r1", "tx-1"))
        self.assertEqual(inspect_params["object"], "selection")
        self.assertEqual(inspect_params["selectors"][0]["id"], "lead")

    def test_live_tap_and_focus_use_only_explicit_gated_wire_methods(self) -> None:
        methods = ["tap.start", "tap.poll", "tap.cancel", "gateway.focus"]

        def handler(request: dict[str, Any]) -> dict[str, Any]:
            return {"result": {"tap_id": "tap-1", "accepted": True}}

        with SocketGatewayMock(handler, methods=methods,
                               scope={"shared_monitor": True, "audio_media_allowed": True}) as gateway:
            with DivisiClient(gateway.path, capabilities={"audio": True}) as client:
                client.tap_start(branch="candidate", revision="r2", source_id="voice/0/out",
                                 duration_ms=120, idempotency_key="tap-retry")
                client.tap_poll("tap-1", offset=4, limit=16)
                client.tap_cancel("tap-1")
                with self.assertRaisesRegex(ValueError, "262144"):
                    client.tap_poll("tap-1", offset=262_145)
                client.focus(branch="candidate", revision="r2", start_frame=10, end_frame=20, track_id="lead")
        methods_sent = [r["method"] for r in gateway.requests]
        self.assertEqual(methods_sent, ["gateway.handshake", "tap.start", "tap.poll", "tap.cancel", "gateway.focus"])
        start = next(r["params"] for r in gateway.requests if r["method"] == "tap.start")
        poll = next(r["params"] for r in gateway.requests if r["method"] == "tap.poll")
        focus = next(r["params"] for r in gateway.requests if r["method"] == "gateway.focus")
        self.assertEqual(start, {"branch": "candidate", "revision": "r2",
                                 "source_id": "voice/0/out", "duration_ms": 120,
                                 "idempotency_key": "tap-retry"})
        self.assertEqual(poll, {"tap_id": "tap-1", "offset": 4, "limit": 16})
        self.assertNotIn("idempotency_key", poll)
        self.assertEqual((focus["start_frame"], focus["end_frame"], focus["track_id"]), (10, 20, "lead"))
        with self.assertRaisesRegex(ValueError, "non-empty"):
            DivisiClient("/nonexistent", client_identity="no-connect").focus(
                branch="candidate", revision="r2", start_frame=20, end_frame=20)

    def test_inline_media_chunk_stream_is_opt_in_bounded_and_hash_verified(self) -> None:
        payload = b"private-audio-payload"
        digest = hashlib.sha256(payload).hexdigest()

        def handler(request: dict[str, Any]) -> dict[str, Any]:
            params = request["params"]
            offset = params["offset"]
            data = payload[offset:offset + params["max_bytes"]]
            next_offset = offset + len(data)
            return {"result": {
                "job_id": params["job_id"], "artifact_id": params["artifact_id"],
                "offset": offset, "chunk_bytes": len(data), "total_bytes": len(payload),
                "mime_type": "audio/wav", "sha256": digest,
                "data_base64": base64.b64encode(data).decode("ascii"),
                "done": next_offset == len(payload), "next_offset": next_offset,
            }}

        with SocketGatewayMock(handler, methods=["media.chunk"]) as gateway:
            with DivisiClient(gateway.path, capabilities={"audio": True, "inline_media": True}) as client:
                result = client.read_media_artifact("obs-1", "artifact-1", max_bytes=5)
                single_chunk = client.media_chunk("obs-1", "artifact-1", max_bytes=len(payload))
                self.assertTrue(single_chunk.done)
                self.assertEqual(single_chunk.data, payload)
        self.assertEqual(result, payload)
        chunks = [r for r in gateway.requests if r["method"] == "media.chunk"]
        self.assertEqual([r["params"]["offset"] for r in chunks], [0, 5, 10, 15, 20, 0])
        self.assertTrue(all(r["params"]["max_bytes"] <= 512 * 1024 for r in chunks))
        self.assertTrue(all("idempotency_key" not in request["params"] for request in chunks))

    def test_typed_render_execute_keep_paths_and_commit_out_of_band(self) -> None:
        methods = ["render", "execute"]
        with SocketGatewayMock(methods=methods) as gateway:
            with DivisiClient(gateway.path) as client:
                client.execute(branch="candidate", base_revision="r4",
                               source="propose(parameter='gain', value=-3)",
                               context={"language": "zh"})
                client.render(branch="candidate", revision="r4", start_frame=0,
                              end_frame=48_000, name="候选导出")
                with self.assertRaisesRegex(ValueError, "one-component"):
                    client.render(branch="candidate", start_frame=0, end_frame=1,
                                  name="../unsafe")
        execute_params = next(r["params"] for r in gateway.requests if r["method"] == "execute")
        render_params = next(r["params"] for r in gateway.requests if r["method"] == "render")
        self.assertEqual(execute_params["context"], {"language": "zh"})
        self.assertNotIn("path", execute_params)
        self.assertNotIn("path", render_params)
        self.assertTrue(execute_params["idempotency_key"])
        self.assertTrue(render_params["idempotency_key"])


if __name__ == "__main__":
    unittest.main()
