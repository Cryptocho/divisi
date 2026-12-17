#!/usr/bin/env python3
"""Small isolated black-box proof for the live MCP listen/observe media path."""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import math
import os
import selectors
import struct
import subprocess
import sys
import time
import traceback
import wave
from datetime import datetime, timezone
from io import BytesIO
from pathlib import Path
from typing import Any

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "tests" / "workflow") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests" / "workflow"))

from access import AccessHarness, require  # noqa: E402


class MCPStdio:
    """Drive a real `python -m divisi.mcp` child without exposing its media output."""

    def __init__(self, harness: AccessHarness, identity: str, grant_file: Path):
        env = os.environ.copy()
        env.update({
            "PYTHONPATH": str(ROOT / "python"),
            "PYTHONDONTWRITEBYTECODE": "1",
            "HOME": str(harness.private / "home"),
            "XDG_CONFIG_HOME": str(harness.private / "xdg" / "config"),
            "XDG_DATA_HOME": str(harness.private / "xdg" / "data"),
            "XDG_CACHE_HOME": str(harness.private / "xdg" / "cache"),
            "XDG_STATE_HOME": str(harness.private / "xdg" / "state"),
        })
        for key in ("GIT_PAT", "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DIVISI_GRANT"):
            env.pop(key, None)
        command = [
            sys.executable, "-m", "divisi.mcp", "--socket", str(harness.gateway_socket),
            "--client-identity", identity, "--grant-file", str(grant_file),
            "--inline-audio", "--inline-images",
        ]
        self.process = subprocess.Popen(
            command, cwd=ROOT, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, bufsize=0, start_new_session=True)
        require(self.process.stdin is not None and self.process.stdout is not None,
                "MCP stdio pipes were not created")
        self.selector = selectors.DefaultSelector()
        self.selector.register(self.process.stdout, selectors.EVENT_READ)
        self.buffer = bytearray()
        self.next_id = 0

    def request(self, method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
        require(self.process.stdin is not None and self.process.stdout is not None,
                "MCP stdio is unavailable")
        self.next_id += 1
        request_id = self.next_id
        wire = {"jsonrpc": "2.0", "id": request_id, "method": method,
                "params": params or {}}
        self.process.stdin.write((json.dumps(wire, ensure_ascii=False) + "\n").encode("utf-8"))
        self.process.stdin.flush()
        deadline = time.monotonic() + 150
        while time.monotonic() < deadline:
            newline = self.buffer.find(b"\n")
            if newline >= 0:
                line = bytes(self.buffer[:newline])
                del self.buffer[:newline + 1]
                try:
                    response = json.loads(line.decode("utf-8"))
                except (UnicodeError, json.JSONDecodeError):
                    continue
                if isinstance(response, dict) and response.get("id") == request_id:
                    return response
                continue
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not self.selector.select(remaining):
                break
            chunk = os.read(self.process.stdout.fileno(), 65536)
            if not chunk:
                break
            self.buffer.extend(chunk)
        raise AssertionError("MCP stdio response timed out or exited early")

    def notify(self, method: str, params: dict[str, Any] | None = None) -> None:
        require(self.process.stdin is not None, "MCP stdio is unavailable")
        wire = {"jsonrpc": "2.0", "method": method, "params": params or {}}
        self.process.stdin.write((json.dumps(wire, ensure_ascii=False) + "\n").encode("utf-8"))
        self.process.stdin.flush()

    def call(self, tool: str, arguments: dict[str, Any]) -> dict[str, Any]:
        return self.request("tools/call", {"name": tool, "arguments": arguments})

    @staticmethod
    def payload(reply: dict[str, Any]) -> dict[str, Any]:
        result = reply.get("result")
        require(isinstance(result, dict) and result.get("isError") is not True and
                "error" not in reply, "MCP tool call failed")
        data = result.get("structuredContent")
        require(isinstance(data, dict), "MCP tool returned no structured object")
        return data

    def close(self) -> None:
        self.selector.close()
        if self.process.poll() is None:
            if self.process.stdin is not None and not self.process.stdin.closed:
                self.process.stdin.close()
            try:
                self.process.communicate(timeout=30)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.communicate()
        elif self.process.stdin is not None and not self.process.stdin.closed:
            self.process.stdin.close()


def collect_inline_media(mcp: MCPStdio, job_id: str, descriptor: dict[str, Any]) -> bytes:
    artifact_id = descriptor.get("artifact_id")
    expected_bytes = descriptor.get("bytes")
    expected_sha = descriptor.get("sha256")
    require(isinstance(artifact_id, str) and artifact_id and
            isinstance(expected_bytes, int) and 0 < expected_bytes <= 2 * 1024 * 1024 and
            isinstance(expected_sha, str) and len(expected_sha) == 64,
            "MCP media descriptor omitted bounded artifact metadata")
    content = bytearray()
    offset = 0
    for _ in range(128):
        chunk = mcp.payload(mcp.call("media.chunk", {
            "job_id": job_id, "artifact_id": artifact_id, "offset": offset,
            "max_bytes": 32768,
        }))
        encoded = chunk.get("data_base64")
        require(chunk.get("job_id") == job_id and chunk.get("artifact_id") == artifact_id and
                chunk.get("offset") == offset and chunk.get("mime_type") == descriptor.get("mime_type") and
                isinstance(encoded, str), "MCP media chunk did not match its requested artifact")
        try:
            data = base64.b64decode(encoded, validate=True)
        except (ValueError, TypeError):
            raise AssertionError("MCP media chunk was not valid inline base64") from None
        require(data and len(data) <= 32768 and chunk.get("next_offset") == offset + len(data),
                "MCP media chunk exceeded its bound or skipped bytes")
        content.extend(data)
        offset += len(data)
        if chunk.get("done") is True:
            break
    require(offset == expected_bytes and hashlib.sha256(content).hexdigest() == expected_sha,
            "MCP inline artifact did not match the server descriptor")
    return bytes(content)


def completed_job(mcp: MCPStdio, observation_id: str) -> dict[str, Any]:
    status = mcp.payload(mcp.call("observation.status", {"observation_id": observation_id}))
    require(status.get("state") == "completed", "MCP job status did not reach completed")
    fetched = mcp.payload(mcp.call("observation.get", {"observation_id": observation_id}))
    require(fetched.get("observation_id") == observation_id and
            fetched.get("job_id") == observation_id and
            isinstance(fetched.get("result"), dict),
            "MCP observation.get did not retrieve the requested completed result")
    return fetched["result"]

def verify_image_delivery_activity(harness: AccessHarness, identity: str) -> None:
    index, event = harness.event_for(identity, "media.chunk", source_method="observe",
                                     stage="resultDelivered")
    require(event.get("hasImage") is True and event.get("imageDelivery") == "chunks_delivered" and
            event.get("heard") is False,
            "trusted activity did not attribute inline image chunks without a hearing claim")
    operation = harness.read(f"access.operation:{index}", "text").get("text", "")
    delivery = harness.read(f"access.delivery:{index}", "text").get("text", "")
    require("observe → media.chunk" in operation and "结果交付" in operation and
            "已提供图像分块" in delivery,
            "trusted activity UI did not visibly identify successful image chunk delivery")
    harness.record("mcp_observe_image_delivery_activity", {
        "source_method": "observe", "method": "media.chunk",
        "image_delivery": "chunks_delivered", "heard": False,
        "visible_result_delivery": True, "visible_image_chunk_delivery": True,
    })


def run_media(harness: AccessHarness) -> None:
    harness.phase = "trusted_ui_mcp_media"
    harness.start_desktop()
    harness.open_access()
    require(harness.access_state() == "已关闭", "trusted gateway must start disabled")
    harness.select_policy("grantsOnly")
    harness.start_access()

    identity = "mcp-media-" + harness.run_id.replace("-", "")[-12:]
    _grant_id, grant_file, caps = harness.issue_grant(
        identity, reads=["main"], observe=True, audio=True, image=True,
        inline_media=True, label="mcp-media")
    require(caps.get("observe") is True and caps.get("audio") is True and
            caps.get("image") is True and caps.get("inlineMedia") is True and
            caps.get("localFileRefs") is False,
            "trusted UI did not issue the intended inline-only media grant")

    client = MCPStdio(harness, identity, grant_file)
    try:
        initialized = client.request("initialize", {
            "protocolVersion": "2025-03-26", "capabilities": {},
            "clientInfo": {"name": "mcp-media-workflow", "version": "1"},
        })
        require(isinstance(initialized.get("result"), dict), "MCP initialize did not succeed")
        client.notify("notifications/initialized")
        listing = client.request("tools/list")
        tools = listing.get("result", {}).get("tools") if isinstance(listing.get("result"), dict) else None
        require(isinstance(tools, list), "MCP tools/list returned no tool array")
        by_name = {tool.get("name"): tool for tool in tools if isinstance(tool, dict)}
        require({"inspect", "listen", "observe", "observation.status", "observation.get",
                 "media.chunk"} <= set(by_name),
                "live MCP omitted a required media or job tool")
        listen_schema = by_name["listen"].get("inputSchema", {}).get("properties", {})
        observe_schema = by_name["observe"].get("inputSchema", {}).get("properties", {})
        require({"signal", "bus_id", "start_frame", "duration_seconds", "sample_rate",
                 "format", "channel"} <= set(listen_schema) and
                {"view", "width", "height", "start_beat", "duration_beats", "sample_rate"} <=
                set(observe_schema),
                "live MCP media schemas omitted canonical request fields")

        summary = client.payload(client.call("inspect", {"branch": "main", "object": "summary"}))
        summary_data = summary.get("data")
        revision = summary_data.get("revision") if isinstance(summary_data, dict) else None
        require(isinstance(revision, str) and revision, "MCP inspect returned no main revision")

        wrong_key = client.request("tools/call", {"name": "listen", "arguments": {
            "branch": "main", "revision": revision, "signal": "bus",
            "bus": "demo.chord_bus", "start_frame": 4096,
            "duration_seconds": 0.125, "sample_rate": 32000,
        }})
        wrong_result = wrong_key.get("result")
        require("error" in wrong_key or (isinstance(wrong_result, dict) and
                wrong_result.get("isError") is True),
                "MCP accepted a stale bus selector key instead of rejecting the request")

        listen_args = {
            "branch": "main", "revision": revision, "signal": "bus",
            "bus_id": "demo.chord_bus", "start_frame": 32000,
            "duration_seconds": 0.25, "sample_rate": 32000,
            "format": "pcm16", "channel": "mono", "gain_db": -3.0,
        }
        listen = client.payload(client.call("listen", listen_args))
        listen_id = listen.get("observation_id")
        require(isinstance(listen_id, str) and listen_id and
                listen.get("sample_rate") == 32000 and listen.get("frame_start") == 32000 and
                listen.get("frame_end") == 40000 and listen.get("frame_count") == 8000 and
                listen.get("signal_point") == "demo.chord_bus" and
                listen.get("channel") == "mono" and listen.get("channel_layout") == "dual_mono" and
                listen.get("channels") == 2 and listen.get("format") == "pcm16" and
                listen.get("gain_db") == -3.0 and listen.get("listening_claim") is False,
                "MCP listen result did not preserve its exact selected bus/window/format")
        listen_media = listen.get("media")
        require(isinstance(listen_media, dict) and listen_media.get("mime_type") == "audio/wav" and
                "path" not in listen_media,
                "MCP listen did not return a path-free authorized WAV descriptor")
        listen_job = completed_job(client, listen_id)
        require(listen_job.get("media", {}).get("artifact_id") == listen_media.get("artifact_id") and
                "path" not in listen_job.get("media", {}) and
                listen_job.get("frame_start") == 32000 and listen_job.get("frame_end") == 40000,
                "MCP observation.get did not return the exact listen job")
        listen_activity = listen_job.get("modality_activity")
        require(isinstance(listen_activity, dict) and
                listen_activity.get("audio") == "generated_not_delivered" and
                listen_activity.get("heard") is False and
                listen_activity.get("listening_confirmed") is False,
                "MCP job result falsely claimed audio delivery or listening before chunk retrieval")
        wav_bytes = collect_inline_media(client, listen_id, listen_media)
        require(wav_bytes[:4] == b"RIFF" and wav_bytes[8:12] == b"WAVE",
                "MCP audio artifact was not a RIFF/WAVE stream")
        with wave.open(BytesIO(wav_bytes), "rb") as wav:
            require(wav.getframerate() == 32000 and wav.getnframes() == 8000 and
                    wav.getnchannels() == 2 and wav.getsampwidth() == 2,
                    "MCP WAV header did not match requested sample rate, duration, or PCM16 format")
            pcm16_bytes = wav.readframes(wav.getnframes())
        require(len(pcm16_bytes) == 8000 * 2 * 2,
                "MCP WAV PCM payload length did not match its exact stereo frame range")
        pcm_frames = list(struct.iter_unpack("<hh", pcm16_bytes))
        require(len(pcm_frames) == 8000 and all(left == right for left, right in pcm_frames),
                "requested mono mix was not emitted as identical dual-mono PCM16 channels")
        pcm_peak = max(abs(left) for left, _right in pcm_frames)
        pcm_nonzero_frames = sum(left != 0 for left, _right in pcm_frames)
        pcm_rms = math.sqrt(sum(left * left for left, _right in pcm_frames) /
                             (len(pcm_frames) * (32768 ** 2)))
        require(pcm_peak > 0 and pcm_nonzero_frames > 400 and pcm_rms > 0.001,
                "selected Chord Bus PCM16 window was silent")
        harness.verify_activity_capability(
            identity, "media.chunk", expected_audio=True, expected_delivery="chunks_delivered",
            source_method="listen", expected_stage="resultDelivered")

        observe_args = {
            "branch": "main", "revision": revision, "view": "arrangement",
            "width": 640, "height": 360, "start_beat": 2.5, "duration_beats": 3.25,
            "sample_rate": 32_000,
        }
        observation = client.payload(client.call("observe", observe_args))
        observe_id = observation.get("observation_id")
        transform = observation.get("coordinate_transform")
        image = observation.get("media")
        musical_range = observation.get("musical_range")
        projected_start = musical_range.get("start") if isinstance(musical_range, dict) else None
        projected_end = musical_range.get("end") if isinstance(musical_range, dict) else None
        require(isinstance(observe_id, str) and observe_id and observation.get("view") == "arrangement" and
                observation.get("sample_rate") == 32_000 and
                observation.get("frame_start") == 40_000 and observation.get("frame_end") == 92_000 and
                isinstance(transform, dict) and transform.get("sample_rate") == 32_000 and
                transform.get("frame_start") == 40_000 and transform.get("frame_end") == 92_000 and
                transform.get("start") == 2.5 and transform.get("end") == 5.75 and
                isinstance(musical_range, dict) and musical_range.get("sample_rate") == 32_000 and
                musical_range.get("frame_start") == 40_000 and musical_range.get("frame_end") == 92_000 and
                isinstance(projected_start, dict) and projected_start.get("qn") == 2.5 and
                isinstance(projected_end, dict) and projected_end.get("qn") == 5.75 and
                isinstance(image, dict) and image.get("mime_type") == "image/png" and
                image.get("width") == 640 and image.get("height") == 360 and "path" not in image,
                "MCP observe result did not preserve 32 kHz PNG projection and beat/frame metadata")
        observe_job = completed_job(client, observe_id)
        require(observe_job.get("view") == "arrangement" and
                "path" not in observe_job.get("media", {}) and
                observe_job.get("sample_rate") == 32_000 and
                observe_job.get("frame_start") == 40_000 and observe_job.get("frame_end") == 92_000 and
                observe_job.get("media", {}).get("width") == 640 and
                observe_job.get("media", {}).get("height") == 360,
                "MCP observation.get did not return the exact 32 kHz image job and frame range")
        observe_activity = observe_job.get("modality_activity")
        require(isinstance(observe_activity, dict) and
                observe_activity.get("image") == "generated_not_delivered" and
                observe_activity.get("heard") is False,
                "MCP image job result falsely claimed delivery before image chunk retrieval")
        png_bytes = collect_inline_media(client, observe_id, image)
        require(png_bytes[:8] == b"\x89PNG\r\n\x1a\n" and len(png_bytes) >= 24 and
                png_bytes[12:16] == b"IHDR" and struct.unpack(">II", png_bytes[16:24]) == (640, 360),
                "MCP image artifact did not contain the requested PNG dimensions")
        verify_image_delivery_activity(harness, identity)

        harness.record("mcp_stdio_actual_listen_wav_verified", {
            "tools_list_and_call": True, "job_status_and_get": True,
            "wrong_bus_key_rejected": True, "selected_bus": "demo.chord_bus",
            "frame_range": [32000, 40000], "sample_rate": 32000, "frames": 8000,
            "duration_seconds": 0.25, "requested_channel": "mono", "wav_channels": 2,
            "wav_channel_layout": "dual_mono", "format": "pcm16", "gain_db": -3.0,
            "wav_magic_verified": True, "wav_header_matches_request": True,
            "non_silent_bus_audio_verified": True, "pcm_peak": pcm_peak,
            "nonzero_frames": pcm_nonzero_frames, "pcm_rms": pcm_rms,
            "actual_human_listening_claim": False,
        })
        harness.record("mcp_stdio_actual_observe_png_verified", {
            "tools_list_and_call": True, "job_status_and_get": True,
            "view": "arrangement", "dimensions": [640, 360],
            "sample_rate": 32_000, "frame_range": [40_000, 92_000],
            "beat_range": [2.5, 5.75], "png_magic_and_ihdr_verified": True,
        })
    finally:
        client.close()


def main() -> int:
    parser = argparse.ArgumentParser(description="Isolated MCP listen/observe inline-media proof")
    parser.add_argument("--screen", help="private Xvfb screen; at least 2560x1440x16")
    args = parser.parse_args()
    if sys.prefix == sys.base_prefix:
        parser.error("use the project's uv-managed Python environment; do not run with system Python")
    harness = AccessHarness(args.screen)
    harness.evidence["harness"] = "tests/workflow/mcp_media.py"
    harness.evidence["suite"] = "Isolated MCP listen/observe black-box media contract proof"
    harness.flush()
    outcome = 1
    try:
        run_media(harness)
        harness.evidence["status"] = "passed"
        outcome = 0
    except Exception as error:
        harness.evidence["status"] = "failed"
        harness.evidence["failure"] = {
            "phase": harness.phase, "type": type(error).__name__,
            "source": [{"file": Path(frame.filename).name, "function": frame.name,
                        "line": frame.lineno}
                       for frame in traceback.extract_tb(error.__traceback__)[-3:]],
        }
    finally:
        harness.close()
    if harness.evidence.get("cleanup_errors"):
        outcome = 1
        harness.evidence["status"] = "failed_cleanup"
    harness.evidence["finished_utc"] = datetime.now(timezone.utc).isoformat()
    harness.flush()
    print(f"MCP media workflow status: {harness.evidence['status']}")
    print(f"Evidence: {harness.evidence_path}")
    if outcome:
        print(f"Stopped in phase: {harness.phase}", file=sys.stderr)
    return outcome


if __name__ == "__main__":
    raise SystemExit(main())
