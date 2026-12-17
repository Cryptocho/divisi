#!/usr/bin/env python3
"""Small manual launcher/debug client for the integrated desktop build."""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "tests/workflow") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests/workflow"))

from paths import OUTPUT_DIR  # noqa: E402


def default_manual_directory() -> Path:
    runtime_override = os.environ.get("DIVISI_WORKFLOW_RUNTIME_DIR")
    if runtime_override:
        manual = Path(runtime_override).expanduser()
        if not manual.is_absolute():
            manual = ROOT / manual
        manual = Path(os.path.abspath(manual))
        return manual
    manual = Path(os.path.abspath(OUTPUT_DIR / "manual"))
    socket_paths = (manual / "debug.sock", manual / "gateway-runtime" / "gateway.sock")
    if any(len(os.fsencode(path)) >= 108 for path in socket_paths):
        identity = f"{os.getuid()}\0{manual}".encode("utf-8")
        digest = hashlib.sha256(identity).hexdigest()[:24]
        return Path("/tmp") / f"divisi-workflow-manual-{os.getuid()}-{digest}"
    return manual


DEFAULT_MANUAL_DIRECTORY = default_manual_directory()
DEFAULT_SOCKET = DEFAULT_MANUAL_DIRECTORY / "debug.sock"


class DebugBridgeClient:
    """Read-only inspection plus real QtTest mouse/key events over DebugBridge."""

    def __init__(self, socket_path: str | os.PathLike[str], timeout: float = 8.0):
        self.path = os.fspath(socket_path)
        self.timeout = timeout
        self._socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._socket.settimeout(timeout)
        self._buffer = bytearray()
        self._id = 0
        self._socket.connect(self.path)

    def close(self) -> None:
        self._socket.close()

    def request(self, operation: str, **params: Any) -> dict[str, Any]:
        self._id += 1
        request = {"id": self._id, "op": operation, **params}
        payload = json.dumps(request, ensure_ascii=False, separators=(",", ":")).encode("utf-8") + b"\n"
        self._socket.sendall(payload)
        while b"\n" not in self._buffer:
            chunk = self._socket.recv(65536)
            if not chunk:
                raise RuntimeError("DebugBridge closed the connection before replying")
            self._buffer.extend(chunk)
        line, _, rest = self._buffer.partition(b"\n")
        self._buffer = bytearray(rest)
        response = json.loads(line.decode("utf-8"))
        if response.get("id") != self._id:
            raise RuntimeError(f"DebugBridge response id mismatch: {response!r}")
        if "error" in response:
            error = response["error"]
            raise RuntimeError(f"DebugBridge {operation}: {error.get('code')}: {error.get('message')}")
        result = response.get("result")
        if not isinstance(result, dict):
            raise RuntimeError(f"DebugBridge {operation} returned no result object")
        return result


def main() -> int:
    parser = argparse.ArgumentParser(
        description="在隔离 Xvfb/PipeWire 中运行集成桌面，或向 DebugBridge 发送只读/真实输入请求。",
        epilog=(
            "examples:\n"
            "  tests/workflow/workflowctl.py desktop\n"
            "  tests/workflow/workflowctl.py debug tree\n"
            "  tests/workflow/workflowctl.py debug stats\n"
            "  tests/workflow/workflowctl.py debug bounds --params '{\"objectName\":\"transport.play\"}'\n"
            "  tests/workflow/workflowctl.py debug click --params '{\"objectName\":\"transport.play\"}'\n"
            f"  tests/workflow/workflowctl.py debug screenshot --output {DEFAULT_MANUAL_DIRECTORY}/window.png\n"
            "Debug operations are limited to the running product's read/screenshot and real Qt input protocol."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = parser.add_subparsers(dest="command", required=True)
    desktop = sub.add_parser("desktop", help="launch integrated desktop under private HOME/XDG, Xvfb and PipeWire")
    desktop.add_argument("args", nargs=argparse.REMAINDER, help="extra application arguments after --")
    debug = sub.add_parser("debug", help="send one DebugBridge request to an already-running desktop")
    debug.add_argument("operation", help="tree, bounds, read, stats, screenshot, click, drag, key, ...")
    debug.add_argument("--socket", default=str(DEFAULT_SOCKET), help=f"bridge socket (default: {DEFAULT_SOCKET})")
    debug.add_argument("--params", default="{}", help="JSON object of operation-specific DebugBridge fields")
    debug.add_argument("--output", help="save screenshot PNG here and omit base64 image from stdout")
    args = parser.parse_args()

    if args.command == "desktop":
        forwarded = args.args
        if forwarded and forwarded[0] == "--":
            forwarded = forwarded[1:]
        launcher = ROOT / "tests/workflow/desktop.sh"
        return subprocess.run([str(launcher), *forwarded], check=False).returncode

    try:
        params = json.loads(args.params)
    except json.JSONDecodeError as error:
        parser.error(f"--params is not valid JSON: {error}")
    if not isinstance(params, dict):
        parser.error("--params must decode to a JSON object")

    try:
        client = DebugBridgeClient(args.socket)
        try:
            result = client.request(args.operation, **params)
        finally:
            client.close()
        if args.operation == "screenshot":
            image = result.pop("image", None)
            if image is not None:
                destination = Path(args.output) if args.output else DEFAULT_MANUAL_DIRECTORY / "window.png"
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_bytes(base64.b64decode(image, validate=True))
                result["saved_png"] = str(destination)
            elif args.output:
                raise RuntimeError("screenshot response contained no PNG image")
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return 0
    except (OSError, RuntimeError, ValueError, json.JSONDecodeError) as error:
        print(f"workflowctl: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
