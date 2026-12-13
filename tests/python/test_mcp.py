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


def mcp_process(gateway: SocketGatewayMock, messages: list[dict[str, Any]], *,
                client_identity: str | None = None, grant_file: str | None = None) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["PYTHONPATH"] = str(ROOT / "python")
    command = [sys.executable, "-m", "divisi.mcp", "--socket", gateway.path]
    if client_identity is not None:
        command.extend(["--client-identity", client_identity])
    if grant_file is not None:
        command.extend(["--grant-file", grant_file])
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
                return {"result": {"result": {"media_ref": {"path": "/authorized/cache/listen.wav",
                                                                 "mime_type": "audio/wav"},
                                               "frames": 12000, "audio_base64": "must-not-cross-stdio"}}}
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
                                                                 "signal": "mix"},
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
            self.assertEqual(result["media_ref"]["path"], "/authorized/cache/listen.wav")
            self.assertNotIn("audio_base64", result)
            self.assertTrue(result["inline_media_omitted"])
            self.assertTrue(any(frame.get("method") == "notifications/progress" and
                                frame["params"].get("progressToken") == "listen-progress" for frame in frames))
            caps = next(r for r in gateway.requests if r["method"] == "gateway.handshake")["params"]["capabilities"]
            self.assertFalse(caps["audio"])
            self.assertTrue(caps["local_file_refs"])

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
