from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
from test_sdk import SocketGatewayMock  # noqa: E402


MCP_METHODS = [
    "branch", "edit", "commit", "merge", "rewind", "history", "inspect", "branches", "diff",
    "undo", "redo", "listen", "observe", "observation.status", "observation.cancel",
    "observation.get", "gateway.monitor.poll",
]
P2_METHODS = MCP_METHODS + [
    "find", "analyze", "compare", "render", "execute", "media.chunk", "gateway.focus",
    "tap.start", "tap.poll", "tap.cancel",
]

def mcp_process(gateway: SocketGatewayMock, messages: list[dict[str, Any]], *,
                client_identity: str | None = None, grant_file: str | None = None,
                extra_args: list[str] | None = None) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["PYTHONPATH"] = str(ROOT / "python")
    command = [sys.executable, "-m", "divisi.mcp", "--socket", gateway.path]
    if client_identity is not None:
        command.extend(["--client-identity", client_identity])
    if grant_file is not None:
        command.extend(["--grant-file", grant_file])
    if extra_args:
        command.extend(extra_args)
    process = subprocess.Popen(command, cwd=ROOT, env=env, stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
    assert process.stdin is not None and process.stdout is not None and process.stderr is not None
    output: list[str] = []
    for message in messages:
        process.stdin.write(json.dumps(message, ensure_ascii=False) + "\n")
        process.stdin.flush()
        if "id" not in message:
            continue
        while True:
            line = process.stdout.readline()
            if not line:
                break
            output.append(line)
            if json.loads(line).get("id") == message["id"]:
                break
    process.stdin.close()
    returncode = process.wait(timeout=15)
    output.append(process.stdout.read())
    stderr = process.stderr.read()
    process.stdout.close()
    process.stderr.close()
    return subprocess.CompletedProcess(command, returncode, "".join(output), stderr)


def parse_frames(text: str) -> list[dict[str, Any]]:
    return [json.loads(line) for line in text.splitlines() if line]


class MCPStdioTests(unittest.TestCase):
    def test_initialize_tools_list_call_progress_and_scoped_media_result(self) -> None:
        status_count = 0

        def handler(request: dict[str, Any]) -> dict[str, Any]:
            nonlocal status_count
            method = request["method"]
            if method == "listen":
                self.assertEqual(request["params"]["branch"], "candidate-a")
                self.assertEqual(request["params"]["revision"], "r5")
                return {"result": {"accepted": True, "observation_id": "obs-7",
                                   "job_id": "obs-7", "state": "queued", "progress": 0}}
            if method == "observation.status":
                status_count += 1
                if status_count == 1:
                    return {"result": {"observation_id": "obs-7", "job_id": "obs-7",
                                       "state": "running", "progress": 50}}
                return {"result": {"observation_id": "obs-7", "job_id": "obs-7",
                                   "state": "completed", "progress": 100}}
            if method == "observation.get":
                return {"result": {
                    "result": {"media_ref": {"path": "/authorized/cache/listen.wav",
                                              "mime_type": "audio/wav"},
                               "untyped": {"path": "/private/untyped.wav"},
                               "modality_activity": {
                                   "audio": "generated", "taps": {"filter/in": {"peak": 0.25}},
                                   "metrics": "not_requested",
                                   "analysis_detail": {"rms": 0.1},
                               },
                               "frames": 12000, "audio_base64": "must-not-cross-stdio",
                               "data_base64": "must-not-cross-stdio"},
                    "modality_activity": {
                        "audio": "generated_not_delivered", "heard": False,
                        "listening_confirmed": False,
                        "metrics": "metrics_only",
                        "taps": {"gateway-stale": {"peak": 9.0}},
                    },
                }}
            return {"result": {"ok": True}}

        with SocketGatewayMock(handler, methods=MCP_METHODS) as gateway:
            env = dict(os.environ)
            env["PYTHONPATH"] = str(ROOT / "python")
            process = subprocess.Popen(
                [sys.executable, "-m", "divisi.mcp", "--socket", gateway.path],
                cwd=ROOT, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, text=True, bufsize=1,
            )
            assert process.stdin is not None and process.stdout is not None
            frames: list[dict[str, Any]] = []

            def send(message: dict[str, Any]) -> None:
                process.stdin.write(json.dumps(message, ensure_ascii=False) + "\n")
                process.stdin.flush()

            send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                  "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                             "clientInfo": {"name": "test", "version": "1"}}})
            frames.append(json.loads(process.stdout.readline()))
            send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            send({"jsonrpc": "2.0", "id": 2, "method": "tools/list"})
            frames.append(json.loads(process.stdout.readline()))
            send({"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                  "params": {"name": "listen", "arguments": {"branch": "candidate-a", "revision": "r5",
                                                                 "signal": "master", "start_seconds": 0.25,
                                                                 "duration_seconds": 1.5, "sample_rate": 48000,
                                                                 "channel": "mono"},
                             "_meta": {"progressToken": "listen-progress"}}})
            while True:
                frame = json.loads(process.stdout.readline())
                frames.append(frame)
                if frame.get("id") == 3:
                    break
            process.stdin.close()
            self.assertEqual(process.wait(timeout=15), 0)
            assert process.stderr is not None
            stderr = process.stderr.read()
            frames.extend(parse_frames(process.stdout.read()))
            process.stdout.close()
            process.stderr.close()
            self.assertEqual(stderr, "")
            by_id = {frame.get("id"): frame for frame in frames if "id" in frame}
            initialize = by_id[1]["result"]
            self.assertEqual(initialize["protocolVersion"], "2025-11-25")
            self.assertIn("tools", initialize["capabilities"])
            tools = by_id[2]["result"]["tools"]
            names = {tool["name"] for tool in tools}
            self.assertIn("listen", names)
            self.assertNotIn("analyze", names)
            self.assertNotIn("find", names)
            self.assertEqual(next(t for t in tools if t["name"] == "edit")["inputSchema"]["required"],
                             ["branch", "base_revision", "ops"])
            call = by_id[3]["result"]
            self.assertFalse(call["isError"])
            result = call["structuredContent"]
            self.assertNotIn("path", result["media_ref"])
            self.assertTrue(result["media_ref"]["media_ref_omitted"])
            self.assertNotIn("path", result["untyped"])
            self.assertTrue(result["untyped"]["media_ref_omitted"])
            self.assertNotIn("audio_base64", result)
            self.assertTrue(result["inline_media_omitted"])
            self.assertNotIn("data_base64", result)
            self.assertEqual(result["modality_activity"]["audio"], "generated_not_delivered")
            self.assertEqual(result["modality_activity"]["metrics"], "metrics_only")
            self.assertFalse(result["modality_activity"]["heard"])
            self.assertFalse(result["modality_activity"]["listening_confirmed"])
            self.assertEqual(result["modality_activity"]["taps"]["filter/in"]["peak"], 0.25)
            self.assertNotIn("gateway-stale", result["modality_activity"]["taps"])
            self.assertEqual(result["modality_activity"]["analysis_detail"]["rms"], 0.1)
            self.assertTrue(any(frame.get("method") == "notifications/progress" and
                                frame["params"].get("progressToken") == "listen-progress" for frame in frames))
            caps = next(r for r in gateway.requests if r["method"] == "gateway.handshake")["params"]["capabilities"]
            self.assertFalse(caps["audio"])
            self.assertTrue(caps["local_file_refs"])
            self.assertFalse(caps["inline_media"])
            listen_params = next(r["params"] for r in gateway.requests if r["method"] == "listen")
            self.assertEqual(listen_params["signal"], "master")
            self.assertEqual(listen_params["start_seconds"], 0.25)
            self.assertEqual(listen_params["duration_seconds"], 1.5)
            self.assertEqual(listen_params["sample_rate"], 48000)
            self.assertEqual(listen_params["channel"], "mono")

    def test_completed_observation_keeps_only_mime_authorized_local_media_paths(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            method = request["method"]
            if method == "listen":
                return {"result": {"accepted": True, "observation_id": "obs-local",
                                   "job_id": "obs-local", "state": "queued"}}
            if method == "observation.status":
                return {"result": {"observation_id": "obs-local", "state": "completed"}}
            if method == "observation.get":
                return {"result": {
                    "result": {
                        "media": {"path": "/authorized/cache/listen.wav", "artifact_id": "listen-audio",
                                  "mime_type": "audio/wav"},
                        "untyped": {"path": "/private/untyped.wav"},
                        "modality_activity": {"audio": "generated"},
                        "audio_base64": "must-not-cross-stdio",
                    },
                    "modality_activity": {"audio": "local_reference_provided", "heard": False},
                }}
            return {"result": {"ok": True}}

        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "method": "notifications/initialized"},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {
                "name": "listen", "arguments": {"branch": "main"},
            }},
        ]
        scope = {"audio_media_allowed": True, "local_file_refs_allowed": True,
                 "inline_media_allowed": False}
        with SocketGatewayMock(handler, methods=MCP_METHODS, scope=scope) as gateway:
            completed = mcp_process(gateway, messages,
                                    extra_args=["--accept-audio", "--accept-local-file-refs"])
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(completed.stderr, "")
        frames = parse_frames(completed.stdout)
        result = next(frame["result"]["structuredContent"] for frame in frames
                      if frame.get("id") == 2)
        self.assertEqual(result["media"]["path"], "/authorized/cache/listen.wav")
        self.assertNotIn("path", result["untyped"])
        self.assertTrue(result["untyped"]["media_ref_omitted"])
        self.assertNotIn("audio_base64", result)
        self.assertEqual(result["modality_activity"]["audio"], "local_reference_provided")
        self.assertFalse(result["modality_activity"]["heard"])

    def test_direct_observation_get_merges_gateway_delivery_with_provider_taps(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "observation.get":
                return {"result": {
                    "observation_id": "obs-direct",
                    "result": {
                        "metrics": {"peak": 0.5, "rms": 0.1},
                        "untyped": {"path": "/private/direct-untyped.wav"},
                        "modality_activity": {
                            "audio": "generated", "taps": {"filter/in": {"peak": 0.3}},
                            "metrics": "not_requested",
                            "analysis_detail": {"window_frames": 128},
                        },
                    },
                    "modality_activity": {
                        "audio": "generated_not_delivered", "image": "not_requested",
                        "metrics": "metrics_only", "metrics_delivered": True,
                        "heard": False, "listening_confirmed": False,
                        "taps": {"gateway-stale": {"peak": 9.0}},
                    },
                }}
            return {"result": {"ok": True}}

        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {
                "name": "observation.get", "arguments": {"observation_id": "obs-direct"},
            }},
        ]
        with SocketGatewayMock(handler, methods=MCP_METHODS) as gateway:
            completed = mcp_process(gateway, messages)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(completed.stderr, "")
        frames = parse_frames(completed.stdout)
        result = next(frame["result"]["structuredContent"] for frame in frames
                      if frame.get("id") == 2)
        inner = result["result"]
        self.assertEqual(inner["metrics"], {"peak": 0.5, "rms": 0.1})
        self.assertNotIn("path", inner["untyped"])
        self.assertTrue(inner["untyped"]["media_ref_omitted"])
        self.assertEqual(inner["modality_activity"]["audio"], "generated_not_delivered")
        self.assertEqual(inner["modality_activity"]["taps"]["filter/in"]["peak"], 0.3)
        self.assertNotIn("gateway-stale", inner["modality_activity"]["taps"])
        self.assertEqual(inner["modality_activity"]["analysis_detail"]["window_frames"], 128)
        self.assertTrue(inner["modality_activity"]["metrics_delivered"])
        self.assertFalse(inner["modality_activity"]["heard"])

    def test_auto_poll_preserves_unresolved_dependency_code_and_object_details(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "listen":
                return {"result": {"accepted": True, "job_id": "obs-missing",
                                   "observation_id": "obs-missing", "state": "queued"}}
            if request["method"] == "observation.status":
                return {"result": {
                    "job_id": "obs-missing", "state": "failed",
                    "error": {
                        "code": "UNRESOLVED_DEPENDENCY",
                        "message": "external plugin is unavailable",
                        "affected_device_ids": ["device-missing"],
                        "affected_track_ids": ["track-missing"],
                    },
                }}
            return {"result": {"ok": True}}

        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {
                "name": "listen", "arguments": {"branch": "main"},
            }},
        ]
        with SocketGatewayMock(handler, methods=MCP_METHODS) as gateway:
            completed = mcp_process(gateway, messages)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(completed.stderr, "")
        frames = parse_frames(completed.stdout)
        call = next(frame["result"] for frame in frames if frame.get("id") == 2)
        self.assertTrue(call["isError"])
        error = call["structuredContent"]["error"]
        self.assertEqual(error["code"], "UNRESOLVED_DEPENDENCY")
        self.assertEqual(error["message"], "external plugin is unavailable")
        self.assertEqual(error["data"]["affected_device_ids"], ["device-missing"])
        self.assertEqual(error["data"]["affected_track_ids"], ["track-missing"])

    def test_p2_tools_have_contract_schemas_and_analyze_call_uses_stdio(self) -> None:

        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "analyze":
                return {"result": {"heard": False, "modality_activity": {"audio": "metrics_only"}}}
            return {"result": {"ok": True}}

        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "method": "notifications/initialized"},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
            {"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {
                "name": "analyze", "arguments": {
                    "branch": "candidate", "start_frame": 0, "end_frame": 48_000,
                    "signal": {"kind": "probe", "probe_id": "synth/voice/0/out"},
                    "outputs": ["metrics"], "taps": ["filter/in"], "tap_preview_points": 3,
                    "idempotency_key": "stdio-analyze-retry",
                },
            }},
        ]
        with SocketGatewayMock(handler, methods=P2_METHODS,
                               scope={"shared_monitor": True, "audio_media_allowed": True}) as gateway:
            completed = mcp_process(gateway, messages, extra_args=["--inline-audio"])
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(completed.stderr, "")
        frames = parse_frames(completed.stdout)
        by_id = {frame.get("id"): frame for frame in frames if "id" in frame}
        tools = {tool["name"]: tool for tool in by_id[2]["result"]["tools"]}
        for name in ("find", "analyze", "compare", "render", "execute", "tap.start",
                     "tap.poll", "tap.cancel", "focus", "media.chunk"):
            self.assertIn(name, tools)
        self.assertNotIn("tap", tools)
        self.assertNotIn("analyze.taps", tools)
        listen_schema = tools["listen"]["inputSchema"]
        self.assertFalse(listen_schema["additionalProperties"])
        for key in ("signal", "track_id", "track_ids", "bus_id", "device_id", "tap_id",
                    "start_frame", "start_seconds", "duration_seconds", "sample_rate",
                    "gain_db", "format", "include_reference", "channel"):
            self.assertIn(key, listen_schema["properties"])
        self.assertEqual(set(listen_schema["properties"]["channel"]["enum"]),
                         {"stereo", "left", "right", "mid", "side", "mono"})
        observe_schema = tools["observe"]["inputSchema"]
        self.assertFalse(observe_schema["additionalProperties"])
        for key in ("view", "width", "height", "start_beat", "duration_beats", "sample_rate"):
            self.assertIn(key, observe_schema["properties"])
        self.assertEqual(observe_schema["properties"]["view"]["enum"], ["arrangement"])
        self.assertEqual(observe_schema["properties"]["sample_rate"]["type"], "integer")
        self.assertEqual(observe_schema["properties"]["sample_rate"]["minimum"], 8000)
        self.assertEqual(observe_schema["properties"]["sample_rate"]["maximum"], 96000)
        self.assertTrue(listen_schema["allOf"])
        self.assertTrue(observe_schema["allOf"])
        self.assertEqual(listen_schema["properties"]["end_frame"]["deprecated"], True)
        self.assertEqual(observe_schema["properties"]["start"]["deprecated"], True)
        analyze_schema = tools["analyze"]["inputSchema"]
        self.assertEqual(analyze_schema["required"], ["branch", "start_frame", "end_frame"])
        self.assertIn("oneOf", analyze_schema["properties"]["signal"])
        self.assertEqual(set(analyze_schema["properties"]["channel"]["enum"]),
                         {"stereo", "left", "right", "mid", "side"})
        signal_variants = analyze_schema["properties"]["signal"]["oneOf"]
        self.assertFalse(any(variant["properties"]["kind"].get("const") == "solo"
                             for variant in signal_variants))
        track_group = next(variant for variant in signal_variants
                           if "track_ids" in variant["properties"])
        self.assertEqual(track_group["properties"]["solo"]["const"], True)
        seed_schema = analyze_schema["properties"]["seed"]
        self.assertEqual(seed_schema["minimum"], 0)
        self.assertEqual(seed_schema["maximum"], (1 << 64) - 1)
        self.assertIn("idempotency_key", analyze_schema["properties"])
        self.assertEqual(analyze_schema["properties"]["idempotency_key"]["maxLength"], 128)
        self.assertEqual(tools["render"]["inputSchema"]["properties"]["idempotency_key"]["maxLength"], 128)
        self.assertEqual(tools["execute"]["inputSchema"]["properties"]["idempotency_key"]["maxLength"], 128)
        self.assertEqual(tools["tap.start"]["inputSchema"]["properties"]["idempotency_key"]["maxLength"], 128)
        self.assertIn("idempotency_key", tools["render"]["inputSchema"]["properties"])
        self.assertIn("idempotency_key", tools["execute"]["inputSchema"]["properties"])
        self.assertIn("idempotency_key", tools["tap.start"]["inputSchema"]["properties"])
        compare_members = tools["compare"]["inputSchema"]["properties"]["members"]
        self.assertEqual((compare_members["minItems"], compare_members["maxItems"]), (2, 3))
        compare_properties = tools["compare"]["inputSchema"]["properties"]
        self.assertEqual(compare_properties["match"]["required"], ["enabled"])
        self.assertEqual(compare_properties["difference"]["properties"]["candidate_gain"]["maximum"], 4)
        self.assertEqual(set(compare_properties["difference"]["properties"]["sign"]["enum"]),
                         {"reference_minus_candidate", "candidate_minus_reference"})
        self.assertEqual(analyze_schema["properties"]["sample_rate"]["minimum"], 8000)
        self.assertEqual(analyze_schema["properties"]["gain_db"]["maximum"], 12)
        self.assertEqual(tools["tap.poll"]["inputSchema"]["properties"]["offset"]["maximum"], 262_144)
        media_schema = tools["media.chunk"]["inputSchema"]["properties"]["max_bytes"]
        self.assertEqual(media_schema["maximum"], 524_288)
        self.assertNotIn("path", tools["render"]["inputSchema"]["properties"])
        call = by_id[3]["result"]
        self.assertFalse(call["isError"])
        self.assertFalse(call["structuredContent"]["heard"])
        params = next(r["params"] for r in gateway.requests if r["method"] == "analyze")
        self.assertEqual(params["signal"], {"kind": "probe", "probe_id": "synth/voice/0/out"})
        self.assertEqual(params["taps"], ["filter/in"])
        self.assertEqual(params["idempotency_key"], "stdio-analyze-retry")
        self.assertNotIn("analyze.taps", [r["method"] for r in gateway.requests])
        caps = next(r["params"]["capabilities"] for r in gateway.requests
                    if r["method"] == "gateway.handshake")
        self.assertFalse(caps["local_file_refs"])

    def test_observe_sample_rate_is_forwarded_and_invalid_rates_are_rejected(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "observe":
                return {"result": {"sample_rate": request["params"]["sample_rate"],
                                   "frame_start": 40_000, "frame_end": 92_000}}
            return {"result": {"ok": True}}

        base = {"branch": "main", "start_beat": 2.5, "duration_beats": 3.25}
        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
            {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
             "params": {"name": "observe", "arguments": {**base, "sample_rate": 32_000}}},
        ]
        messages.extend(
            {"jsonrpc": "2.0", "id": request_id, "method": "tools/call",
             "params": {"name": "observe", "arguments": {**base, "sample_rate": rate}}}
            for request_id, rate in enumerate((True, 32_000.5, 7_999, 96_001), start=4)
        )
        with SocketGatewayMock(handler, methods=MCP_METHODS) as gateway:
            completed = mcp_process(gateway, messages)

        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(completed.stderr, "")
        by_id = {frame.get("id"): frame for frame in parse_frames(completed.stdout)}
        self.assertEqual(by_id[3]["result"]["structuredContent"], {
            "sample_rate": 32_000, "frame_start": 40_000, "frame_end": 92_000,
        })
        for request_id in range(4, 8):
            with self.subTest(request_id=request_id):
                self.assertEqual(by_id[request_id]["error"]["code"], -32602)
        observe_requests = [request for request in gateway.requests if request["method"] == "observe"]
        self.assertEqual(len(observe_requests), 1)
        self.assertEqual(observe_requests[0]["params"], {
            **base, "sample_rate": 32_000,
        })

    def test_edit_time_map_ops_are_discoverable_and_forwarded(self) -> None:
        ops = [
            {"op": "tempo.set", "at": {"numerator": 3, "denominator": 2}, "bpm": 120},
            {"op": "time_signature.set", "at": {"numerator": 7, "denominator": 2},
             "numerator": 7, "denominator": 8},
        ]
        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
            {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
             "params": {"name": "edit", "arguments": {
                 "branch": "candidate", "base_revision": "r1", "ops": ops,
             }}},
        ]
        with SocketGatewayMock(methods=MCP_METHODS) as gateway:
            completed = mcp_process(gateway, messages)

        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(completed.stderr, "")
        by_id = {frame.get("id"): frame for frame in parse_frames(completed.stdout)}
        edit_tool = next(tool for tool in by_id[2]["result"]["tools"] if tool["name"] == "edit")
        edit_schema = edit_tool["inputSchema"]
        ops_schema = edit_schema["properties"]["ops"]
        description = edit_tool["description"] + " " + ops_schema["description"]
        for operation in (
            "tempo.set", "tempo.point.add", "tempo.point.update", "tempo.point.remove",
            "time_signature.set", "time_signature.point.add",
            "time_signature.point.update", "time_signature.point.remove",
            "numerator", "denominator", "bpm", "10..1000", "1..255", "1..256",
            "non-negative", "rational", "zero", "structural", "live transport",
        ):
            with self.subTest(operation=operation):
                self.assertIn(operation, description)
        self.assertEqual(ops_schema["type"], "array")
        self.assertEqual(ops_schema["items"], {"type": "object"})
        self.assertFalse(by_id[3]["result"]["isError"])
        edit_request = next(request for request in gateway.requests if request["method"] == "edit")
        self.assertEqual(edit_request["params"]["branch"], "candidate")
        self.assertEqual(edit_request["params"]["base_revision"], "r1")
        self.assertEqual(edit_request["params"]["ops"], ops)

    def test_mcp_modality_opt_in_keeps_local_reference_transport_without_inline_bytes(self) -> None:
        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
        ]
        with SocketGatewayMock(methods=MCP_METHODS) as gateway:
            completed = mcp_process(gateway, messages, extra_args=["--accept-audio"])
        self.assertEqual(completed.returncode, 0, completed.stderr)
        capabilities = next(r["params"]["capabilities"] for r in gateway.requests
                            if r["method"] == "gateway.handshake")
        self.assertTrue(capabilities["audio"])
        self.assertTrue(capabilities["local_file_refs"])
        self.assertFalse(capabilities["inline_media"])

    def test_mcp_grant_file_identity_binding_and_mismatch(self) -> None:
        token = "mcp-fake-grant-do-not-log"
        with tempfile.TemporaryDirectory(prefix="divisi-mcp-grant-") as directory:
            grant_path = Path(directory) / "grant"
            grant_path.write_text(token + "\n", encoding="utf-8")
            grant_path.chmod(0o600)
            messages = [
                {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                 "params": {"protocolVersion": "2025-11-25"}},
                {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
            ]
            with SocketGatewayMock(methods=MCP_METHODS, expected_identity="mcp-bound",
                                   expected_grant=token) as gateway:
                completed = mcp_process(gateway, messages, client_identity="mcp-bound",
                                        grant_file=str(grant_path))
                self.assertEqual(completed.returncode, 0, completed.stderr)
                handshake = next(r for r in gateway.requests if r["method"] == "gateway.handshake")
                self.assertEqual(handshake["params"]["client_identity"], "mcp-bound")
                self.assertEqual(handshake["params"]["grant"], token)
                self.assertNotIn(token, completed.stdout + completed.stderr)
            with SocketGatewayMock(methods=MCP_METHODS, expected_identity="mcp-bound",
                                   expected_grant=token) as gateway:
                completed = mcp_process(gateway, messages, client_identity="wrong-mcp",
                                        grant_file=str(grant_path))
                self.assertEqual(completed.returncode, 0, completed.stderr)
                mismatch = next(frame for frame in parse_frames(completed.stdout) if frame.get("id") == 2)
                self.assertEqual(mismatch["error"]["code"], -32000)
                self.assertNotIn(token, completed.stdout + completed.stderr)

    def test_cancelled_stdio_tool_cancels_owner_scoped_observation(self) -> None:
        def handler(request: dict[str, Any]) -> dict[str, Any]:
            if request["method"] == "listen":
                return {"result": {"accepted": True, "job_id": "obs-cancel", "state": "queued", "progress": 0}}
            if request["method"] == "observation.cancel":
                return {"result": {"job_id": "obs-cancel", "cancelled": True}}
            if request["method"] == "observation.status":
                return {"result": {"job_id": "obs-cancel", "state": "queued", "progress": 0}}
            return {"result": {"ok": True}}

        with SocketGatewayMock(handler, methods=MCP_METHODS) as gateway:
            env = dict(os.environ)
            env["PYTHONPATH"] = str(ROOT / "python")
            process = subprocess.Popen(
                [sys.executable, "-m", "divisi.mcp", "--socket", gateway.path],
                cwd=ROOT, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, text=True, bufsize=1,
            )
            assert process.stdin is not None and process.stdout is not None
            process.stdin.write(json.dumps({
                "jsonrpc": "2.0", "id": 1, "method": "initialize",
                "params": {"protocolVersion": "2025-11-25"},
            }) + "\n")
            process.stdin.flush()
            initialize = json.loads(process.stdout.readline())
            self.assertEqual(initialize["result"]["protocolVersion"], "2025-11-25")
            process.stdin.write(json.dumps({
                "jsonrpc": "2.0", "id": 7, "method": "tools/call",
                "params": {"name": "listen", "arguments": {"branch": "candidate-a"}},
            }) + "\n")
            process.stdin.flush()
            self.assertTrue(gateway.wait_for("observation.status"), "listen job never entered its status poll")
            process.stdin.write(json.dumps({
                "jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": 7},
            }) + "\n")
            process.stdin.flush()
            process.stdin.close()
            self.assertEqual(process.wait(timeout=15), 0)
            remaining_stdout = process.stdout.read()
            assert process.stderr is not None
            stderr = process.stderr.read()
            process.stdout.close()
            process.stderr.close()
            frames = [initialize, *parse_frames(remaining_stdout)]
            self.assertEqual(process.returncode, 0, stderr)
            self.assertEqual(stderr, "")
            responses = [frame for frame in frames if frame.get("id") == 7]
            self.assertEqual(len(responses), 1)
            self.assertEqual(responses[0]["error"]["code"], -32800)
            self.assertTrue(any(r["method"] == "observation.cancel" for r in gateway.requests))
            self.assertNotIn("must-not-cross-stdio", remaining_stdout)


if __name__ == "__main__":
    unittest.main()
