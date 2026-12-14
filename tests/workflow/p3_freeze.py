#!/usr/bin/env python3
"""QHD UI proof for reversible pre-fader track freeze on a private demo copy.

All project edits below are made through actual DebugBridge mouse/key events in
QML.  The Python SDK is used only for read-only inspection and offline listen
jobs; debug property writes and RPC project mutations are deliberately absent.
"""
from __future__ import annotations

import argparse
import copy
import hashlib
import json
import math
import os
import shutil
import signal
import struct
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

import acceptance as acceptance_module  # noqa: E402
from acceptance import Harness, require  # noqa: E402
from divisi.sdk import DivisiClient, DivisiError  # noqa: E402


TRACK_ID = "demo.mid_saw"
OTHER_TRACK_ID = "demo.sub"
SYNTH_ID = "demo.mid_saw.synth"
SYNTH_PARAMETER = "unison"
FREEZE_SEED = 0xD1A1515EED
LISTEN_SECONDS = 2.0
PROGRESS_TIMEOUT_SECONDS = 90.0


def _hash_json(value: Any) -> str:
    payload = json.dumps(value, ensure_ascii=False, sort_keys=True,
                         separators=(",", ":"), allow_nan=False).encode("utf-8")
    return hashlib.sha256(payload).hexdigest()


def _entity_inventory(project: dict[str, Any]) -> dict[str, list[str]]:
    """Stable editable IDs, excluding only the transient freeze asset."""
    inventory: dict[str, list[str]] = {}
    for key in ("tracks", "devices", "patterns", "clips", "automation", "modulations", "outputs"):
        values = project.get(key, [])
        inventory[key] = sorted(str(item.get("id", "")) for item in values
                                if isinstance(item, dict) and item.get("id"))
    note_ids: list[str] = []
    expression_ids: list[str] = []
    for pattern in project.get("patterns", []):
        if not isinstance(pattern, dict):
            continue
        for note in pattern.get("notes", []):
            if isinstance(note, dict) and note.get("id"):
                note_ids.append(str(note["id"]))
                for expression in note.get("expressions", []):
                    if isinstance(expression, dict) and expression.get("id"):
                        expression_ids.append(str(expression["id"]))
    inventory["notes"] = sorted(note_ids)
    inventory["expressions"] = sorted(expression_ids)
    return inventory


def _source_track(project: dict[str, Any], track_id: str = TRACK_ID) -> dict[str, Any]:
    track = next((item for item in project.get("tracks", [])
                  if isinstance(item, dict) and item.get("id") == track_id), None)
    require(track is not None, f"标准 Demo 缺少预期可冻结轨道 {track_id!r}")
    return track


def _asset_for_freeze(project: dict[str, Any], track_id: str = TRACK_ID) -> tuple[dict[str, Any], dict[str, Any]]:
    track = _source_track(project, track_id)
    binding = track.get("pre_fader_freeze")
    require(isinstance(binding, dict), f"{track_id} 尚无已提交冻结绑定")
    asset_id = str(binding.get("asset_id", ""))
    content_hash = str(binding.get("content_hash", "")).lower()
    require(asset_id and len(content_hash) == 64 and
            all(ch in "0123456789abcdef" for ch in content_hash),
            f"冻结绑定缺少 asset_id / SHA-256: {binding!r}")
    asset = next((item for item in project.get("assets", [])
                  if isinstance(item, dict) and
                  (str(item.get("id", "")) == asset_id or
                   str(item.get("content_hash", "")).lower() == content_hash)), None)
    require(asset is not None, f"冻结资产没有出现在 SDK 工程快照中: {asset_id!r}")
    require(str(asset.get("content_hash", "")).lower() == content_hash,
            f"冻结资产元数据 hash 与 TrackFreeze 不一致: {asset!r}")
    return binding, asset


def _parameter(project: dict[str, Any], device_id: str, key: str) -> Any:
    device = next((item for item in project.get("devices", [])
                   if isinstance(item, dict) and item.get("id") == device_id), None)
    require(device is not None, f"工程缺少源合成器 {device_id!r}")
    parameters = device.get("parameters", {})
    require(isinstance(parameters, dict) and key in parameters,
            f"源合成器缺少参数 {key!r}: {parameters!r}")
    return parameters[key]


def _without_freeze_and_tested_mix(project: dict[str, Any], baseline: dict[str, Any],
                                   freeze_asset_ids: set[str],
                                   freeze_hashes: set[str]) -> dict[str, Any]:
    """Normalize only this test's freeze/fader/pan changes for loss detection."""
    value = copy.deepcopy(project)
    value.pop("revision_id", None)
    value.pop("parent_revision_id", None)
    value.pop("schema_version", None)  # derived from the freeze field in stored snapshots
    baseline_track = _source_track(baseline)
    for track in value.get("tracks", []):
        if track.get("id") == TRACK_ID:
            track.pop("pre_fader_freeze", None)
            for field in ("fader_db", "pan"):
                if field in baseline_track:
                    track[field] = copy.deepcopy(baseline_track[field])
    value["assets"] = [
        asset for asset in value.get("assets", [])
        if str(asset.get("id", "")) not in freeze_asset_ids and
        str(asset.get("content_hash", "")).lower() not in freeze_hashes
    ]
    return value


def _fmt_string(value: Any) -> str:
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, float)):
        return format(value, ".12g")
    return str(value)


def _read_float_wav(path: Path, *, sample_limit: int | None = None) -> dict[str, Any]:
    """Read bounded IEEE-float32 WAV metadata and PCM evidence without mutation."""
    data = path.read_bytes()
    require(len(data) >= 44 and data[:4] == b"RIFF" and data[8:12] == b"WAVE",
            f"不是有效的 RIFF/WAVE 音频: {path.name}")
    offset = 12
    fmt: tuple[int, int, int, int, int] | None = None
    pcm_offset = pcm_bytes = 0
    while offset + 8 <= len(data):
        chunk_id = data[offset:offset + 4]
        chunk_size = struct.unpack_from("<I", data, offset + 4)[0]
        chunk_start = offset + 8
        chunk_end = chunk_start + chunk_size
        require(chunk_end <= len(data), f"WAV chunk 超出文件边界: {path.name}")
        if chunk_id == b"fmt " and chunk_size >= 16:
            fmt = struct.unpack_from("<HHIIHH", data, chunk_start)
        elif chunk_id == b"data":
            pcm_offset, pcm_bytes = chunk_start, chunk_size
        offset = chunk_end + (chunk_size & 1)
    require(fmt is not None and pcm_bytes > 0, f"WAV 缺少 fmt/data: {path.name}")
    encoding, channels, sample_rate, byte_rate, block_align, bits = fmt
    require(encoding == 3 and channels == 2 and bits == 32 and block_align == 8,
            f"冻结 / 监听 PCM 必须为 stereo float32: {fmt!r}")
    require(pcm_bytes % block_align == 0, f"WAV PCM 字节数未对齐: {path.name}")
    frames = pcm_bytes // block_align
    frames_to_read = frames if sample_limit is None else min(frames, sample_limit)
    sample_bytes = memoryview(data)[pcm_offset:pcm_offset + frames_to_read * block_align]
    samples = [pair[0] for pair in struct.iter_unpack("<f", sample_bytes)]
    require(samples and all(math.isfinite(value) for value in samples),
            f"WAV PCM 缺少有限、非空 float32 信号: {path.name}")
    peak = max(abs(value) for value in samples)
    rms = math.sqrt(sum(value * value for value in samples) / len(samples))
    return {
        "sample_rate": sample_rate, "channels": channels, "frames": frames,
        "frames_checked": frames_to_read, "peak": peak, "rms": rms,
        "peak_dbfs": 20.0 * math.log10(peak) if peak > 0 else None,
        "rms_dbfs": 20.0 * math.log10(rms) if rms > 0 else None,
        "pcm": samples,
    }


def _residual(left: list[float], right: list[float]) -> dict[str, Any]:
    require(len(left) == len(right) and left,
            f"对比音频的 frame/sample 长度不一致: {len(left)} != {len(right)}")
    delta = [a - b for a, b in zip(left, right)]
    rms = math.sqrt(sum(value * value for value in delta) / len(delta))
    peak = max(abs(value) for value in delta)
    return {
        "samples": len(delta), "rms": rms, "peak": peak,
        "rms_dbfs": 20.0 * math.log10(rms) if rms > 0 else None,
        "peak_dbfs": 20.0 * math.log10(peak) if peak > 0 else None,
    }


class FreezeWorkflow(Harness):
    def __init__(self) -> None:
        super().__init__()
        self.out.chmod(0o700)
        self.log_path.chmod(0o600)
        self.evidence["harness"] = "tests/workflow/p3_freeze.py"
        self.evidence["suite"] = "QHD pre-fader freeze / unfreeze real-UI workflow"
        self.evidence["ui_actions"] = "DebugBridge QtTest clicks, key events, and drags only"
        self.evidence["assertion_channel"] = "read-only Python SDK inspect/listen plus read-only private WAV checks"
        self.evidence["mutation_policy"] = "no SDK edit/dispatch and no DebugBridge property writes"
        self.evidence["isolation"]["short_private_root"] = "fresh owner-only /tmp/p3f-* per run; copied demo and runtime only"
        self.evidence["status"] = "running"
        self.private_root = Path(tempfile.mkdtemp(prefix="p3f-", dir="/tmp"))
        self.private_root.chmod(0o700)
        self.save_target = self.private_root / "f.divisi"
        self.runtime_number = 0
        self._switch_runtime()
        self.flush()

    def _switch_runtime(self) -> None:
        self.runtime_number += 1
        self.private = self.private_root / f"r{self.runtime_number}"
        self.gateway_dir = self.private / "g"
        self.debug_socket = self.private / "d.sock"
        self.gateway_socket = self.gateway_dir / "gateway.sock"
        self.evidence.setdefault("private_runtimes", []).append(str(self.private))

    def flush(self) -> None:
        super().flush()
        if self.evidence_path.exists():
            self.evidence_path.chmod(0o600)

    def record(self, name: str, result: Any) -> None:
        super().record(name, result)
        if self.evidence_path.exists():
            self.evidence_path.chmod(0o600)

    def copy_media(self, result: dict[str, Any], name: str) -> dict[str, Any]:
        """Verify a provider artifact confined to this short private run root."""
        media = result.get("media", {})
        require(isinstance(media, dict), f"只读 listen 缺少媒体元数据: {media!r}")
        require(self.client is not None and
                self.client.negotiated_capabilities.get("local_file_refs") is True,
                "SDK 会话未协商本地媒体引用")
        source_path = media.get("path")
        require(isinstance(source_path, str) and source_path,
                f"只读 listen 没有受控本地媒体引用: {media!r}")
        source = Path(source_path)
        private_root = self.private_root.resolve()
        resolved = source.resolve()
        require(source.is_absolute() and not source.is_symlink() and
                resolved.is_relative_to(private_root) and resolved.is_file(),
                f"只读 listen 媒体引用逃离本次私有工作区: {source}")
        reported_bytes = media.get("bytes")
        require(isinstance(reported_bytes, int) and not isinstance(reported_bytes, bool) and
                0 < reported_bytes <= 2 * 1024 * 1024 and
                resolved.stat().st_size == reported_bytes,
                f"只读 listen 媒体大小超限或元数据不一致: {media!r}")
        payload = resolved.read_bytes()
        digest = hashlib.sha256(payload).hexdigest()
        descriptor_hash = str(media.get("sha256", "")).lower()
        require(len(payload) == reported_bytes and
                (not descriptor_hash or digest == descriptor_hash),
                f"只读 listen 媒体大小/hash 校验失败: {media!r}")
        mime_type = media.get("mime_type")
        require(mime_type == "audio/wav" and payload.startswith(b"RIFF") and
                payload[8:12] == b"WAVE",
                f"只读 listen 媒体不是 WAV: {media!r}")
        destination = self.out / name
        destination.write_bytes(payload)
        destination.chmod(0o600)
        return {
            "path": str(destination), "source_path": str(resolved),
            "mime_type": mime_type, "bytes": len(payload),
            "source_sha256": digest, "sha256": digest, "copy_verified": True,
            "retrieval": "provider_authorized_private_local_file",
        }

    def click_ui(self, object_name: str, *, allow_disabled: bool = False) -> dict[str, Any]:
        bounds = self.wait_for(
            f"QML object {object_name} is visible",
            lambda: self.dbg("bounds", objectName=object_name), timeout=15)
        require(bounds.get("visible") is True,
                f"真实 UI 控件不可见: {object_name}: {bounds!r}")
        if not allow_disabled:
            require(bounds.get("enabled") is True,
                    f"真实 UI 控件未启用: {object_name}: {bounds!r}")
        result = self.dbg("click", objectName=object_name)
        self.record("ui_click:" + object_name, {"bounds": bounds, "input": result})
        return result

    def ui_values(self, object_name: str, *properties: str) -> dict[str, Any]:
        return self.dbg("read", objectName=object_name,
                        properties=list(properties)).get("values", {})

    def fill_item(self, object_name: str, value: str, *, input_object: str | None = None,
                  press_return: bool = False) -> dict[str, Any]:
        """Edit a real QML TextField/TextInput using QtTest click and key events."""
        self.click_ui(object_name)
        target = input_object or object_name
        self.dbg("key", objectName=target, key="A", modifiers=["ctrl"])
        self.dbg("key", objectName=target, text=value)
        if press_return:
            self.dbg("key", objectName=target, key="Return")
        return self.ui_values(target, "text")

    def replace_sdk_client(self, *, action: str, expected_project_id: str,
                           expected_revision: str, old_session_id: str) -> dict[str, Any]:
        """Use a new private no-grant SDK connection after a real UI project switch."""
        old = self.client
        if old is not None:
            old.close()
            self.client = None
        deadline = time.monotonic() + 45
        last_error: BaseException | None = None
        while time.monotonic() < deadline:
            candidate = DivisiClient(str(self.gateway_socket),
                                     client_identity="workflow-p3-freeze-reopen",
                                     capabilities={"audio": True, "image": True}, timeout=90)
            try:
                candidate.connect()
                summary = self.sdk_summary(candidate, branch="main")
                if (str(summary.get("id", "")) == expected_project_id and
                        str(summary.get("revision", "")) == expected_revision and
                        candidate.session_id and candidate.session_id != old_session_id):
                    self.client = candidate
                    self.record("fresh_readonly_sdk_after_" + action, {
                        "project_id": summary.get("id"), "revision": summary.get("revision"),
                        "new_session_distinct": True, "grant_reused": False,
                    })
                    return summary
                last_error = RuntimeError(
                    f"active SDK head did not match UI {action}: "
                    f"{summary.get('id')!r}/{summary.get('revision')!r}")
            except (OSError, DivisiError, RuntimeError) as error:
                last_error = error
            candidate.close()
            time.sleep(0.12)
        raise TimeoutError(f"fresh SDK session unavailable after UI {action}: {last_error}")

    def stop_for_real_reopen(self) -> None:
        """Stop only this test's process group and retain the short-path saved copy."""
        if self.client is not None:
            self.client.close()
            self.client = None
        if self.bridge is not None:
            self.bridge.close()
            self.bridge = None
        proc = self.proc
        if proc is not None and proc.poll() is None:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
                proc.wait(timeout=8)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
        for path in (self.debug_socket, self.gateway_socket):
            try:
                info = path.lstat()
            except FileNotFoundError:
                continue
            require(path.is_socket() and info.st_uid == os.getuid(),
                    f"不清理由本测试之外创建的非私有 socket: {path.name}")
            path.unlink()
        self.proc = None
        self.record("private_desktop_stopped_before_saved_reopen", {
            "process_exited": proc is None or proc.poll() is not None,
            "old_runtime_socket_paths_absent": True,
        })

    def reopen_in_fresh_private_desktop(self) -> None:
        self.stop_for_real_reopen()
        self._switch_runtime()
        self.record("saved_reopen_uses_fresh_private_runtime", {
            "saved_copy": str(self.save_target),
            "fresh_runtime": str(self.private),
            "same_project_process": False,
        })
        self.start_desktop()

    def current_project(self) -> dict[str, Any]:
        require(self.client is not None, "Python SDK 尚未连接")
        return self.sdk_project(self.client, branch="main")

    def current_summary(self) -> dict[str, Any]:
        require(self.client is not None, "Python SDK 尚未连接")
        return self.sdk_summary(self.client, branch="main")

    def wait_live_graph_for_head(self, label: str, timeout: float = 60.0) -> dict[str, Any]:
        summary = self.current_summary()
        expected_revision = str(summary.get("revision", ""))
        require(expected_revision, f"{label}: SDK 当前 head 为空")
        latest: dict[str, Any] = {}

        def ready() -> dict[str, Any] | None:
            state = self.dbg("stats")
            controller = state.get("controller", {})
            project = controller.get("project", {})
            transport = controller.get("transport", {})
            engine = state.get("engine", {})
            latest.clear()
            latest.update({
                "project": project, "transport": transport,
                "engine": engine,
            })
            if (project.get("loading") is False and
                    str(project.get("revisionId", "")) == expected_revision and
                    transport.get("playing") is False and
                    str(engine.get("active_revision", "")) == expected_revision and
                    engine.get("graph_compiling") is False and not engine.get("graph_error")):
                return latest.copy()
            return None

        state = self.wait_for(
            f"{label}:实时图与当前 SDK head 同步",
            ready, timeout=timeout)
        self.record("readonly_live_graph_synced:" + label, {
            "expected_revision": expected_revision,
            "active_revision": state["engine"].get("active_revision"),
            "playing": state["transport"].get("playing"),
            "graph_compiling": state["engine"].get("graph_compiling"),
            "graph_error": state["engine"].get("graph_error"),
        })
        return state

    def trigger_project_action(self, action: str) -> None:
        self.click_ui("project.menu")
        self.click_ui("project." + action)
    def open_save_path_dialog(self, action: str, path: Path) -> dict[str, Any]:
        self.trigger_project_action(action)
        self.wait_for(f"project.{action} 的真实路径字段出现", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="source.path")).get("visible") is True
            else None), timeout=20)
        self.dbg("key", objectName="source.path", key="A", modifiers=["ctrl"])
        self.dbg("key", objectName="source.path", text=str(path))
        typed = self.ui_values("source.path", "text")
        require(typed.get("text") == str(path),
                f"真实 {action} 对话框未收到私有路径: {typed!r}")
        return typed

    def save_demo_copy_via_ui(self, baseline_summary: dict[str, Any],
                              baseline_project: dict[str, Any]) -> None:
        require(not self.save_target.exists(),
                f"拒绝覆盖已存在的私有保存目标: {self.save_target}")
        require(len(str(self.save_target)) < 60,
                f"测试保存路径未满足 short-path 目标: {self.save_target}")
        old_session = str(self.client.session_id)
        self.open_save_path_dialog("saveAs", self.save_target)
        self.click_ui("source.submit")
        self.wait_for("Save As 实际写出私有标准 Demo 副本", lambda: (
            state if self.save_target.is_dir() and
            (self.save_target / "project.json").is_file() and
            (state := self.dbg("stats").get("controller", {}).get("project", {})).get("loading") is False
            else None), timeout=60)
        manifest = json.loads((self.save_target / "project.json").read_text(encoding="utf-8"))
        require(str(manifest.get("projectId", "")) == str(baseline_project.get("id", "")),
                f"保存副本的 manifest identity 与标准 Demo 不一致: {manifest!r}")
        self.replace_sdk_client(action="save-as", expected_project_id=str(baseline_summary["id"]),
                                expected_revision=str(baseline_summary["revision"]),
                                old_session_id=old_session)
        saved = self.current_project()
        require(_hash_json(saved) == _hash_json(baseline_project),
                "UI Save As 标准 Demo 副本与只读 SDK 基线不一致")
        self.record("private_short_path_standard_demo_copy", {
            "path_length": len(str(self.save_target)), "path_is_private": True,
            "manifest_project_id": manifest.get("projectId"),
            "project_id": saved.get("id"), "revision": self.current_summary().get("revision"),
            "content_sha256": _hash_json(saved), "unchanged_from_demo": True,
        })

    def _listen_pcm(self, label: str, revision: str) -> dict[str, Any]:
        require(self.client is not None, "offline listen 需要只读 SDK")
        submitted = self.client.listen(
            branch="main", revision=revision, signal="track", track_id=TRACK_ID,
            start_seconds=0.0, duration_seconds=LISTEN_SECONDS,
            sample_rate=48_000, format="float32")
        result = self.observe_job(self.client, submitted, "p3-freeze-" + label,
                                  "main", timeout=120)
        media_record = self.copy_media(result, "p3-freeze-" + label + ".wav")
        wav = _read_float_wav(Path(media_record["path"]))
        require(wav["sample_rate"] == 48_000 and wav["frames"] == int(LISTEN_SECONDS * 48_000),
                f"离线 track listen 不是预期的 2 秒/48 kHz PCM: {wav!r}")
        require(wav["rms"] > 1e-7,
                f"目标轨道只读离线 listen 没有可听的 PCM: {wav!r}")
        summary = {key: value for key, value in wav.items() if key != "pcm"}
        self.record("readonly_track_listen_pcm:" + label, {
            "submitted": submitted, "result_frame_start": result.get("frame_start"),
            "result_frame_end": result.get("frame_end"), "media": media_record,
            "wav": summary,
        })
        return {"summary": summary, "pcm": wav["pcm"], "path": media_record["path"]}

    def _freeze_from_mixer(self, *, label: str, verify_progress: bool) -> tuple[dict[str, Any], dict[str, Any]]:
        self.wait_live_graph_for_head("freeze-" + label)
        freeze_selector = "mixer.freeze:" + TRACK_ID
        before_button = self.ui_values(freeze_selector, "label", "checked")
        require(before_button.get("checked") is False and before_button.get("label") == "冻结",
                f"冻/解冻按钮没有表现未冻结状态: {before_button!r}")
        self.click_ui(freeze_selector)
        # Popup itself is not a QQuickItem in DebugBridge; assert its visible named child.
        dialog_bounds = self.wait_for("冻结确认窗的真实目标控件可见", lambda: (
            bounds if (bounds := self.dbg("bounds", objectName="freeze.draftTarget")).get("visible") is True
            else None), timeout=15)
        title = self.ui_values("freeze.draftTarget", "text").get("text", "")
        track = _source_track(self.current_project())
        require(track.get("name") and str(track["name"]) in str(title),
                f"冻结确认窗口没有固定到源轨道: {title!r}")
        guard = self.ui_values("freeze.guard", "text").get("text", "")
        require(not guard, f"冻结确认受阻，不能绕过 UI guard: {guard!r}")
        self.record("ui_freeze_confirmation_dialog:" + label, {
            "target": title, "target_bounds": dialog_bounds, "guard": guard,
        })
        rate = int(self.current_project().get("sample_rate", 0))
        require(rate == 48_000, f"Demo project sample rate changed unexpectedly: {rate}")
        seconds = self.ui_values("freeze.tailSeconds", "text").get("text")
        frames = self.ui_values("freeze.tailFrames", "text").get("text")
        require(str(seconds) == "2" and str(frames) == str(2 * rate),
                f"固定尾音默认值未显示 2 秒 / 2×采样率帧: {seconds!r}/{frames!r}")
        self.fill_item("freeze.tailSeconds", "1.25")
        linked = self.ui_values("freeze.tailFrames", "text").get("text")
        require(str(linked) == str(round(1.25 * rate)),
                f"通过 UI 输入秒数未联动工程帧: {linked!r}")
        self.fill_item("freeze.tailFrames", str(2 * rate))
        linked_seconds = self.ui_values("freeze.tailSeconds", "text").get("text")
        require(str(linked_seconds) == "2",
                f"通过 UI 输入帧数未反向联动秒数: {linked_seconds!r}")
        confirm_bounds = self.dbg("bounds", objectName="freeze.confirm")
        require(confirm_bounds.get("visible") is True and confirm_bounds.get("enabled") is True,
                f"冻结确认按钮不可用: {confirm_bounds!r}")
        self.capture(label + "-freeze-confirm")
        self.click_ui("freeze.confirm")

        progress_samples: list[dict[str, Any]] = []
        changed_selection = False
        deadline = time.monotonic() + PROGRESS_TIMEOUT_SECONDS
        final_project: dict[str, Any] | None = None
        while time.monotonic() < deadline:
            progress_box = self.dbg("bounds", objectName="freeze.progress")
            if progress_box.get("visible") is True:
                progress = self.ui_values("freeze.progress", "value", "indeterminate")
                status = self.ui_values("freeze.status", "text").get("text", "")
                target = self.ui_values("freeze.target", "text").get("text", "")
                sample = {
                    "progress_visible": True, "progress_value": progress.get("value"),
                    "indeterminate": progress.get("indeterminate"),
                    "status": status, "target_title": target,
                }
                progress_samples.append(sample)
                require(str(track["name"]) in str(target),
                        f"混音区进度标题没有绑定原冻结目标: {target!r}")
                require(status,
                        f"冻结忙态在 UI 进度栏可见，但缺少状态说明: {sample!r}")
                if not changed_selection:
                    self.click_ui("mixer.track:" + OTHER_TRACK_ID)
                    changed_selection = True
                    other_current = self.ui_values("mixer.strip:" + OTHER_TRACK_ID, "current")
                    source_current = self.ui_values("mixer.strip:" + TRACK_ID, "current")
                    require(other_current.get("current") is True and
                            source_current.get("current") is False,
                            f"真实 UI 轨道选择未变化，无法验证进度 target 固定: "
                            f"other={other_current!r}, source={source_current!r}")
                    fixed_target = self.ui_values("freeze.target", "text").get("text", "")
                    require(str(track["name"]) in str(fixed_target),
                            f"切换选择后冻结任务错误地重定向: {fixed_target!r}")
                if len(progress_samples) >= 2:
                    self.record("ui_visible_freeze_progress:" + label, {
                        "samples": progress_samples[:8],
                        "selection_changed_while_busy": changed_selection,
                        "progress_bounds": progress_box,
                    })
                    break
            current = self.current_project()
            current_track = _source_track(current)
            if isinstance(current_track.get("pre_fader_freeze"), dict):
                final_project = current
                if not progress_samples:
                    break
            time.sleep(0.015)
        if final_project is None:
            final_project = self.wait_for(
                "SDK inspect 看到真实 UI 冻结已提交",
                lambda: (project if isinstance((project := self.current_project()).get("tracks"), list)
                         and isinstance(_source_track(project).get("pre_fader_freeze"), dict)
                         else None), timeout=30)
        binding, asset = _asset_for_freeze(final_project)
        require(str(binding.get("tail_frames")) == str(2 * rate),
                f"冻结绑定未使用 UI 确认的显式 2 秒 tail_frames: {binding!r}")
        if verify_progress:
            require(progress_samples and changed_selection,
                    "冻结完成但没有观测到可见且固定到原轨道的忙态进度 UI")
        final_button = self.ui_values(freeze_selector, "label", "checked")
        require(final_button.get("checked") is True and final_button.get("label") == "解冻",
                f"冻结完成后混音按钮未显示已冻结/解冻: {final_button!r}")
        freeze_hint = self.ui_values(freeze_selector, "hint").get("hint", "")
        require("解冻" in str(freeze_hint) and "音源编辑" in str(freeze_hint),
                f"混音区未提示先解冻才能编辑音源: {freeze_hint!r}")
        badge = self.dbg("bounds", objectName="mixer.frozen:" + TRACK_ID)
        require(badge.get("visible") is True,
                f"冻结完成后轨道混音条缺少已冻结标记: {badge!r}")
        status_after = self.ui_values("freeze.status", "text").get("text", "")
        require("error" not in status_after.lower() and "失败" not in status_after,
                f"冻结 UI 报告失败状态: {status_after!r}")
        self.capture(label + "-freeze-complete")
        self.record("ui_freeze_committed:" + label, {
            "track_id": TRACK_ID, "track_name": track["name"],
            "button_before": before_button, "button_after": final_button,
            "button_hint": freeze_hint, "badge": badge, "status": status_after,
            "binding": binding, "asset": asset,
            "progress_samples": progress_samples[:8],
        })
        return final_project, binding

    def _click_undo_redo(self, selector: str, label: str) -> None:
        bounds = self.dbg("bounds", objectName=selector)
        require(bounds.get("visible") is True and bounds.get("enabled") is True,
                f"需要的 UI {label} 按钮不可见/不可用: {bounds!r}")
        self.click_ui(selector)

    def _edit_mixer_entry(self, control: str, value: str, expected_revision: str) -> dict[str, Any]:
        outer = "mixer." + control + ":" + TRACK_ID
        inner = outer + ".input"
        after = self.fill_item(outer, value, input_object=inner, press_return=True)
        require(str(after.get("text", "")).strip() == value,
                f"Mixer {control} Entry 没有回显用户输入: {after!r}")
        self.wait_for(f"SDK reports post-freeze mixer {control} update", lambda: (
            project if self._mixer_matches(project := self.current_project(), control, value) else None),
            timeout=20)
        summary = self.current_summary()
        require(str(summary.get("revision", "")) != expected_revision,
                f"真实 Mixer {control} 编辑没有提交新的工程 revision")
        return {"entry": after, "project": self.current_project(), "summary": summary}

    @staticmethod
    def _mixer_matches(project: dict[str, Any], control: str, text: str) -> bool:
        track = _source_track(project)
        try:
            wanted = float(text)
            actual = float(track.get("fader_db" if control == "fader" else "pan", math.nan))
            return math.isclose(actual, wanted if control == "fader" else wanted / 100,
                                rel_tol=0.0, abs_tol=1e-9)
        except (TypeError, ValueError):
            return False

    def _assert_ids_and_unrelated(self, project: dict[str, Any], baseline: dict[str, Any],
                                  freeze_binding: dict[str, Any] | None,
                                  *, allow_frozen: bool) -> dict[str, Any]:
        require(_entity_inventory(project) == _entity_inventory(baseline),
                "冻结/解冻改变了原可编辑 signal IDs (track/device/pattern/clip/note/expression)")
        if not allow_frozen:
            track = _source_track(project)
            require("pre_fader_freeze" not in track,
                    "解冻后 SDK 工程仍绑定冻结 PCM")
        asset_ids: set[str] = set()
        hashes: set[str] = set()
        if freeze_binding:
            asset_ids.add(str(freeze_binding.get("asset_id", "")))
            hashes.add(str(freeze_binding.get("content_hash", "")).lower())
        expected = _without_freeze_and_tested_mix(project, baseline, asset_ids, hashes)
        original = _without_freeze_and_tested_mix(baseline, baseline, set(), set())
        require(_hash_json(expected) == _hash_json(original),
                "除本测试指定的 freeze/fader/pan 字段外，工程基线仍有未授权变更或数据丢失")
        baseline_asset_ids = {str(asset.get("id", "")) for asset in baseline.get("assets", [])}
        current_assets = {str(asset.get("id", "")): asset for asset in project.get("assets", [])}
        require(baseline_asset_ids.issubset(current_assets),
                "解冻/重开时丢失了至少一个原工程素材资产")
        for asset in baseline.get("assets", []):
            asset_id = str(asset.get("id", ""))
            require(current_assets.get(asset_id) == asset,
                    f"原工程资产元数据被意外修改: {asset_id!r}")
        result = {
            "editable_id_inventory_sha256": _hash_json(_entity_inventory(project)),
            "editable_id_inventory": _entity_inventory(project),
            "unrelated_content_sha256_after_normalization": _hash_json(expected),
            "unrelated_content_sha256_baseline": _hash_json(original),
            "original_assets_preserved": len(baseline_asset_ids),
            "freeze_binding_absent": not allow_frozen,
        }
        return result

    def _assert_source_edit_locked(self, *, label: str) -> dict[str, Any]:
        require(self.client is not None, "源合成器 UI 测试需要只读 SDK")
        control = f"dial:{SYNTH_ID}/{SYNTH_PARAMETER}"
        value_control = f"dialValue:{SYNTH_ID}/{SYNTH_PARAMETER}"
        control_bounds = self.wait_for("源合成器声部旋钮出现", lambda: (
            item if (item := self.dbg("bounds", objectName=control)).get("visible") is True else None),
            timeout=15)
        value_bounds = self.dbg("bounds", objectName=value_control)
        dial_state = self.ui_values(control, "writable", "enabled")
        notice_bounds = self.dbg("bounds", objectName="device.frozenSourceNotice")
        notice_text = self.ui_values(
            "device.frozenSourceNotice.text", "text").get("text", "")
        require(value_bounds.get("visible") is True,
                f"冻结时应保留原源参数编辑器供查看: {value_bounds!r}")
        require(notice_bounds.get("visible") is True and "解冻" in str(notice_text),
                f"冻结时没有显示解冻后才能编辑源信号的 UI 提示: "
                f"{notice_bounds!r}/{notice_text!r}")
        before = self.current_project()
        before_summary = self.current_summary()
        before_value = _parameter(before, SYNTH_ID, SYNTH_PARAMETER)
        source_dial_disabled = (
            dial_state.get("writable") is False or dial_state.get("enabled") is False or
            control_bounds.get("enabled") is False)
        require(source_dial_disabled and value_bounds.get("enabled") is False,
                "冻结时正常源合成器控件未被 UI 禁用，不能证明音源锁定: "
                f"dial={control_bounds!r}/{dial_state!r}, numeric={value_bounds!r}")
        # The normal dial and numeric input are visibly disabled by the QML
        # control contract. Do not inject mouse/key events into disabled children;
        # their actual QtTest state and the unchanged read-only SDK snapshot are
        # the proof, without bypassing the source edit guard.
        after = self.current_project()
        after_summary = self.current_summary()
        after_value = _parameter(after, SYNTH_ID, SYNTH_PARAMETER)
        require(after_value == before_value and
                str(after_summary.get("revision", "")) == str(before_summary.get("revision", "")),
                f"冻结期间源合成器值/head 改变: "
                f"{before_value!r}->{after_value!r}, "
                f"revision {before_summary.get('revision')!r}->{after_summary.get('revision')!r}")
        self.record("frozen_source_synth_controls_locked:" + label, {
            "dial": control, "numeric_entry": value_control,
            "dial_bounds": control_bounds, "dial_state": dial_state,
            "numeric_bounds": value_bounds,
            "notice": {"bounds": notice_bounds, "text": notice_text},
            "normal_input_blocked_by_disabled_ui": True,
            "source_parameter_before": before_value,
            "source_parameter_after": after_value,
            "revision_unchanged": True,
            "ui_controls_disabled": True,
        })
        return {"parameter": before_value, "revision": str(after_summary.get("revision", ""))}

    def _unfreeze_and_history(self, *, baseline: dict[str, Any],
                              original_freeze: dict[str, Any]) -> dict[str, Any]:
        self.wait_live_graph_for_head("unfreeze-before-confirm")
        selector = "mixer.freeze:" + TRACK_ID
        self.click_ui("workspace.mix")
        self.click_ui(selector)
        draft = self.ui_values("freeze.draftTarget", "text").get("text", "")
        name = str(_source_track(self.current_project()).get("name", ""))
        require(name and name in str(draft), f"解冻确认 target 错误: {draft!r}")
        require(self.ui_values("freeze.confirm", "label").get("label") == "确认解冻",
                "冻结轨道没有切换到真实解冻确认界面")
        self.click_ui("freeze.confirm")
        try:
            unfrozen = self.wait_for("SDK observe 解冻 UI 提交", lambda: (
                project if "pre_fader_freeze" not in
                _source_track(project := self.current_project()) else None), timeout=30)
        except Exception as error:
            diagnostic: dict[str, Any] = {"error": f"{type(error).__name__}: {error}"}
            try:
                failed_project = self.current_project()
                failed_track = _source_track(failed_project)
                diagnostic.update({
                    "revision": self.current_summary().get("revision"),
                    "freeze_binding": failed_track.get("pre_fader_freeze"),
                    "freeze_status": self.ui_values("freeze.status", "text").get("text", ""),
                    "freeze_button": self.ui_values(selector, "label", "checked", "hint"),
                    "cancel": self.dbg("bounds", objectName="freeze.cancel"),
                })
            except Exception as diagnostic_error:
                diagnostic["diagnostic_error"] = (
                    f"{type(diagnostic_error).__name__}: {diagnostic_error}")
            self.record("ui_unfreeze_failure_diagnostic", diagnostic)
            raise
        unfreeze_meta = self._assert_ids_and_unrelated(unfrozen, baseline, original_freeze,
                                                       allow_frozen=False)
        self.record("ui_unfreeze_preserves_original_editable_signal:" + TRACK_ID,
                    {"unrelated": unfreeze_meta, "track": _source_track(unfrozen)})

        current_rev = str(self.current_summary().get("revision", ""))
        self._click_undo_redo("edit.undo", "Undo")
        restored = self.wait_for("Undo restores pre-fader freeze binding", lambda: (
            project if isinstance(_source_track(project := self.current_project()).get("pre_fader_freeze"), dict)
            else None), timeout=30)
        restored_binding, _ = _asset_for_freeze(restored)
        require(restored_binding == original_freeze,
                f"Undo 解冻未精确恢复先前冻结绑定: {restored_binding!r} != {original_freeze!r}")
        undo_rev = str(self.current_summary().get("revision", ""))
        require(undo_rev != current_rev, "UI Undo unfreeze did not create a new revision")
        self.record("ui_undo_unfreeze_restores_same_binding", {
            "revision_before": current_rev, "revision_after": undo_rev,
            "binding": restored_binding,
        })

        self._click_undo_redo("edit.redo", "Redo")
        redone = self.wait_for("Redo reapplies UI unfreeze", lambda: (
            project if "pre_fader_freeze" not in _source_track(project := self.current_project()) else None),
            timeout=30)
        redo_meta = self._assert_ids_and_unrelated(redone, baseline, original_freeze,
                                                   allow_frozen=False)
        self.record("ui_redo_unfreeze_restores_editable_source", {
            "revision": self.current_summary().get("revision"), "unrelated": redo_meta,
        })
        return redone

    def run_workflow(self) -> None:
        require(self.client is not None and self.bridge is not None,
                "private desktop startup did not provide UI and read-only SDK sessions")
        initial_summary = self.current_summary()
        baseline = self.current_project()
        source = _source_track(baseline)
        require(source.get("kind") == "instrument" and SYNTH_ID in source.get("device_ids", []),
                f"标准 Demo 目标不是可冻结的原始乐器轨道: {source!r}")
        source_parameter = _parameter(baseline, SYNTH_ID, SYNTH_PARAMETER)
        require(math.isfinite(float(source_parameter)) and
                math.isclose(float(source_parameter), 4.0, rel_tol=0.0, abs_tol=1e-9),
                f"标准 Demo 声部数基线与预期不同: {source_parameter!r}")
        require(len(_entity_inventory(baseline)["notes"]) > 0,
                "标准 Demo 未提供可检查的原始 Note IDs")
        self.record("readonly_standard_demo_baseline", {
            "project_id": baseline.get("id"), "revision": initial_summary.get("revision"),
            "track_id": TRACK_ID, "track_name": source.get("name"),
            "track_kind": source.get("kind"), "source_device_id": SYNTH_ID,
            "source_parameter": SYNTH_PARAMETER,
            "editable_id_inventory_sha256": _hash_json(_entity_inventory(baseline)),
            "editable_id_inventory": _entity_inventory(baseline),
            "baseline_mix": {"fader_db": source.get("fader_db"), "pan": source.get("pan")},
        })
        self.save_demo_copy_via_ui(initial_summary, baseline)
        baseline_summary = self.current_summary()

        # Capture the live source track's offline PCM, then freeze via local QML.
        before_freeze_listen = self._listen_pcm("editable-before-freeze", str(baseline_summary["revision"]))
        self.click_ui("workspace.mix")
        frozen_project, first_binding = self._freeze_from_mixer(
            label="p3-freeze-first", verify_progress=True)
        first_summary = self.current_summary()
        self._assert_ids_and_unrelated(frozen_project, baseline, first_binding, allow_frozen=True)
        require(str(first_binding.get("source_revision", "")) == str(baseline_summary.get("revision", "")),
                "冻结绑定 source_revision 未钉住冻结前 SDK head")
        require(int(first_binding.get("seed", -1)) == FREEZE_SEED,
                f"冻结应使用确定性任务默认 seed: {first_binding!r}")
        require(int(first_binding.get("sample_rate", 0)) == 48_000 and
                int(first_binding.get("program_end_frame", 0)) > 0 and
                first_binding.get("tail_truncated") in (True, False),
                f"冻结绑定缺少有效 project PCM 时间边界: {first_binding!r}")
        frozen_listen = self._listen_pcm("frozen-pre-mix-edit", str(first_summary["revision"]))
        first_residual = _residual(before_freeze_listen["pcm"], frozen_listen["pcm"])
        require(first_residual["rms_dbfs"] is None or first_residual["rms_dbfs"] <= -90.0,
                f"冻结前后同一轨道区间 PCM 偏差高于 -90 dBFS: {first_residual!r}")
        self.record("pre_fader_freeze_pcm_matches_editable_source", {
            "source_revision": baseline_summary.get("revision"),
            "frozen_revision": first_summary.get("revision"),
            "sample_rate": 48_000, "window_seconds": LISTEN_SECONDS,
            "rms_dbfs_residual": first_residual,
            "tolerance_dbfs": -90.0,
            "tail_frames": first_binding.get("tail_frames"),
            "frozen_asset_hash": first_binding.get("content_hash"),
        })

        # A post-freeze source synth gesture must be blocked, while the strip's
        # downstream fader and pan remain ordinary, undoable UI operations.
        self.click_ui("mixer.track:" + TRACK_ID)
        source_selected = self.ui_values("mixer.strip:" + TRACK_ID, "current")
        require(source_selected.get("current") is True,
                f"真实 UI 未选中冻结源轨: {source_selected!r}")
        self.click_ui("workspace.rack")
        locked = self._assert_source_edit_locked(label="after-freeze")
        require(locked["parameter"] == _parameter(baseline, SYNTH_ID, SYNTH_PARAMETER),
                "冻结时源合成器只读值与标准 Demo 基线不同")
        self.capture("p3-freeze-source-controls-locked")

        self.click_ui("workspace.mix")
        fader_old = float(_source_track(self.current_project()).get("fader_db", math.nan))
        pan_old = float(_source_track(self.current_project()).get("pan", math.nan))
        require(math.isfinite(fader_old) and math.isfinite(pan_old),
                "冻结后 SDK mixer source fields 无效")
        after_fader = self._edit_mixer_entry("fader", "-2.5", str(self.current_summary()["revision"]))
        require(_source_track(after_fader["project"]).get("pre_fader_freeze") == first_binding,
                "调节后置推子不应替换/失效推子前 freeze asset")
        after_pan = self._edit_mixer_entry("pan", "25", str(after_fader["summary"]["revision"]))
        pan_project = after_pan["project"]
        current_binding, _ = _asset_for_freeze(pan_project)
        require(current_binding == first_binding,
                "调节后置声像不应重渲染/替换推子前 freeze PCM")
        require(math.isclose(float(_source_track(pan_project).get("fader_db", math.nan)), -2.5,
                              rel_tol=0.0, abs_tol=1e-9) and
                math.isclose(float(_source_track(pan_project).get("pan", math.nan)), 0.25,
                             rel_tol=0.0, abs_tol=1e-9),
                f"冻结后真实 Mixer 推子/声像操作未生效: {_source_track(pan_project)!r}")
        self.record("frozen_post_fader_pan_controls_remain_editable", {
            "before": {"fader_db": fader_old, "pan": pan_old},
            "after": {"fader_db": _source_track(pan_project).get("fader_db"),
                      "pan": _source_track(pan_project).get("pan")},
            "freeze_asset_unchanged": current_binding.get("content_hash"),
            "freeze_source_revision": current_binding.get("source_revision"),
        })

        # Exercise the actual GUI Undo/Redo stack for each downstream change.
        self._click_undo_redo("edit.undo", "Undo pan")
        undo_pan = self.wait_for("Undo returns pan to its prior value", lambda: (
            project if math.isclose(float(_source_track(project := self.current_project()).get("pan", math.nan)),
                                    pan_old, rel_tol=0.0, abs_tol=1e-9) else None), timeout=20)
        self._click_undo_redo("edit.undo", "Undo fader")
        undo_mix = self.wait_for("Undo returns fader to its prior value", lambda: (
            project if math.isclose(float(_source_track(project := self.current_project()).get("fader_db", math.nan)),
                                    fader_old, rel_tol=0.0, abs_tol=1e-9) else None), timeout=20)
        require(_source_track(undo_mix).get("pre_fader_freeze") == first_binding,
                "UI Undo mixer edits accidentally removed the frozen binding")
        self._click_undo_redo("edit.redo", "Redo fader")
        redo_fader = self.wait_for("Redo reapplies downstream fader", lambda: (
            project if math.isclose(float(_source_track(project := self.current_project()).get("fader_db", math.nan)),
                                    -2.5, rel_tol=0.0, abs_tol=1e-9) else None), timeout=20)
        self._click_undo_redo("edit.redo", "Redo pan")
        redo_mix = self.wait_for("Redo reapplies downstream pan", lambda: (
            project if math.isclose(float(_source_track(project := self.current_project()).get("pan", math.nan)),
                                    0.25, rel_tol=0.0, abs_tol=1e-9) else None), timeout=20)
        require(_source_track(redo_mix).get("pre_fader_freeze") == first_binding,
                "UI Redo mixer edits changed the original frozen binding")
        self.record("ui_undo_redo_downstream_mix_keeps_freeze", {
            "undo_pan": _source_track(undo_pan).get("pan"),
            "undo_fader": _source_track(undo_mix).get("fader_db"),
            "redo_fader": _source_track(redo_fader).get("fader_db"),
            "redo_pan": _source_track(redo_mix).get("pan"),
            "freeze_asset_hash": first_binding.get("content_hash"),
        })

        unfrozen = self._unfreeze_and_history(baseline=baseline, original_freeze=first_binding)
        self.click_ui("mixer.track:" + TRACK_ID)
        self.click_ui("workspace.rack")
        self.click_ui("chain.device:" + SYNTH_ID)
        restored_controls = self.dbg("bounds", objectName=f"dial:{SYNTH_ID}/{SYNTH_PARAMETER}")
        restored_state = self.ui_values(f"dial:{SYNTH_ID}/{SYNTH_PARAMETER}",
                                        "writable", "enabled")
        restored_numeric = self.dbg("bounds", objectName=f"dialValue:{SYNTH_ID}/{SYNTH_PARAMETER}")
        restored_notice = self.dbg("bounds", objectName="device.frozenSourceNotice.text")
        require(restored_controls.get("visible") is True and
                restored_state.get("writable") is True and
                restored_numeric.get("enabled") is True and
                restored_notice.get("visible") is False,
                f"UI 解冻后未恢复原合成器编辑控件/提示: "
                f"dial={restored_controls!r}/{restored_state!r}, "
                f"numeric={restored_numeric!r}, notice={restored_notice!r}")
        require(_parameter(unfrozen, SYNTH_ID, SYNTH_PARAMETER) ==
                _parameter(baseline, SYNTH_ID, SYNTH_PARAMETER),
                "解冻后源合成器原始参数未恢复")
        self.record("unfreeze_restores_original_source_editor", {
            "source_control": f"dial:{SYNTH_ID}/{SYNTH_PARAMETER}",
            "bounds": restored_controls, "writable_state": restored_state,
            "numeric": restored_numeric, "notice": restored_notice,
            "source_parameter": _parameter(unfrozen, SYNTH_ID, SYNTH_PARAMETER),
        })

        self.click_ui("workspace.mix")
        second_frozen_project, second_binding = self._freeze_from_mixer(
            label="p3-freeze-save", verify_progress=False)
        require(str(second_binding.get("content_hash", "")).lower() ==
                str(first_binding.get("content_hash", "")).lower(),
                "后置 fader/pan 编辑不应改变推子前 freeze PCM 内容 hash")
        second_summary = self.current_summary()
        second_listen = self._listen_pcm("frozen-before-save", str(second_summary["revision"]))
        self._assert_ids_and_unrelated(second_frozen_project, baseline, second_binding, allow_frozen=True)

        # Persist by the real UI Save action. The app is then stopped and relaunched
        # under a distinct private Xvfb/PipeWire HOME before the path is reopened.
        manifest_path = self.save_target / "project.json"
        asset_path = self.save_target / "assets" / str(second_binding["content_hash"]).lower()
        require(self.save_target.is_dir() and manifest_path.is_file(),
                "UI Save As 的工程副本在 freeze 前已消失")
        self.click_ui("project.menu")
        self.click_ui("project.save")
        self.wait_for("真实 Save 后冻结 PCM 资产已写入 managed copy", lambda: (
            asset_path if asset_path.is_file() and asset_path.stat().st_size > 44 else None), timeout=60)
        saved_manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        require(str(saved_manifest.get("projectId", "")) == str(second_frozen_project.get("id", "")),
                f"Save 后私有副本 manifest identity 错误: {saved_manifest!r}")
        saved_bytes = asset_path.read_bytes()
        saved_hash = hashlib.sha256(saved_bytes).hexdigest()
        require(saved_hash == str(second_binding["content_hash"]).lower(),
                f"Save 后 managed frozen PCM 的文件 hash 与模型 binding 不匹配: {saved_hash}")
        asset_wav = _read_float_wav(asset_path, sample_limit=48_000)
        require(asset_wav["rms"] > 1e-7,
                f"保存的 freeze WAV 只有静音 PCM: {asset_wav!r}")
        saved_summary = self.current_summary()
        saved_project = self.current_project()
        saved_binding, _ = _asset_for_freeze(saved_project)
        require(saved_binding == second_binding,
                "Save 后只读 SDK snapshot 不再包含确切冻结绑定")
        self.record("ui_save_persists_frozen_pcm_asset", {
            "saved_path_length": len(str(self.save_target)),
            "saved_manifest_project_id": saved_manifest.get("projectId"),
            "saved_revision": saved_summary.get("revision"),
            "binding": saved_binding,
            "asset_path_is_within_private_copy": asset_path.resolve().is_relative_to(self.save_target.resolve()),
            "asset_bytes": len(saved_bytes), "asset_sha256": saved_hash,
            "asset_wav": {key: value for key, value in asset_wav.items() if key != "pcm"},
        })
        self.capture("p3-freeze-saved-copy")


        previous_id = str(saved_summary.get("id", ""))
        previous_revision = str(saved_summary.get("revision", ""))
        require(previous_id and previous_revision,
                f"保存冻结副本缺少 id/head: {saved_summary!r}")
        self.reopen_in_fresh_private_desktop()
        fresh_summary = self.current_summary()
        require(str(fresh_summary.get("revision", "")) != previous_revision,
                "第二个全新桌面仍直接启动在保存 head，Open 不再是实际从磁盘重开")
        open_session = str(self.client.session_id)
        self.open_save_path_dialog("open", self.save_target)
        self.click_ui("source.submit")
        def saved_head_loaded() -> dict[str, Any] | None:
            state = self.dbg("stats")
            controller = state.get("controller", {}).get("project", {})
            engine = state.get("engine", {})
            if (controller.get("loading") is False and
                    str(controller.get("revisionId", "")) == previous_revision and
                    str(engine.get("active_revision", "")) == previous_revision and
                    not engine.get("graph_error")):
                return {"controller": controller, "engine": engine}
            return None

        opened_state = self.wait_for("真实 project.open 从保存路径载入 freeze revision 并采用图",
                                     saved_head_loaded, timeout=60)
        self.replace_sdk_client(action="open-saved-freeze", expected_project_id=previous_id,
                                expected_revision=previous_revision,
                                old_session_id=open_session)
        reopened_summary = self.current_summary()
        reopened = self.current_project()
        reopened_binding, reopened_asset = _asset_for_freeze(reopened)
        require(reopened_binding == second_binding,
                f"真实重开后 TrackFreeze 元数据发生变化: {reopened_binding!r}")
        reopened_meta = self._assert_ids_and_unrelated(reopened, baseline, second_binding,
                                                       allow_frozen=True)
        reopened_asset_path = self.save_target / "assets" / str(reopened_binding["content_hash"]).lower()
        require(reopened_asset_path.is_file() and hashlib.sha256(reopened_asset_path.read_bytes()).hexdigest() ==
                str(reopened_binding["content_hash"]).lower(),
                "真实重开后的已提交 freeze PCM 文件缺失或 SHA-256 不匹配")
        self.click_ui("workspace.mix")
        reopened_button = self.ui_values("mixer.freeze:" + TRACK_ID, "label", "checked")
        reopened_badge = self.dbg("bounds", objectName="mixer.frozen:" + TRACK_ID)
        require(reopened_button.get("label") == "解冻" and reopened_button.get("checked") is True and
                reopened_badge.get("visible") is True,
                f"实际 Save/Open 后 Mixer 没显示冻结 PCM 状态: {reopened_button!r}/{reopened_badge!r}")
        self.click_ui("mixer.track:" + TRACK_ID)
        self.click_ui("workspace.rack")
        reopened_dial = self.dbg("bounds", objectName=f"dial:{SYNTH_ID}/{SYNTH_PARAMETER}")
        reopened_dial_state = self.ui_values(
            f"dial:{SYNTH_ID}/{SYNTH_PARAMETER}", "writable", "enabled")
        reopened_numeric = self.dbg("bounds", objectName=f"dialValue:{SYNTH_ID}/{SYNTH_PARAMETER}")
        reopened_notice = self.dbg("bounds", objectName="device.frozenSourceNotice")
        reopened_notice_text = self.ui_values(
            "device.frozenSourceNotice.text", "text").get("text", "")
        reopened_dial_disabled = (
            reopened_dial_state.get("writable") is False or
            reopened_dial_state.get("enabled") is False or
            reopened_dial.get("enabled") is False)
        require(reopened_dial.get("visible") is True and reopened_dial_disabled and
                reopened_numeric.get("visible") is True and reopened_numeric.get("enabled") is False and
                reopened_notice.get("visible") is True and "解冻" in str(reopened_notice_text),
                f"实际重开 frozen project 后源合成器控件未锁定/缺少提示: "
                f"dial={reopened_dial!r}/{reopened_dial_state!r}, "
                f"numeric={reopened_numeric!r}, notice={reopened_notice!r}/{reopened_notice_text!r}")
        self.click_ui("workspace.mix")
        reopened_listen = self._listen_pcm("saved-reopened-frozen", str(reopened_summary["revision"]))
        saved_residual = _residual(second_listen["pcm"], reopened_listen["pcm"])
        require(saved_residual["rms_dbfs"] is None or saved_residual["rms_dbfs"] <= -90.0,
                f"从磁盘重开后 track PCM 与保存前 frozen track 不一致: {saved_residual!r}")
        reopened_file_wav = _read_float_wav(reopened_asset_path, sample_limit=48_000)
        self.record("saved_project_reopened_with_live_frozen_pcm", {
            "typed_open_path": str(self.save_target),
            "fresh_process": True, "fresh_private_runtime": str(self.private),
            "project_id": reopened.get("id"), "revision": reopened_summary.get("revision"),
            "engine_active_revision": opened_state["engine"].get("active_revision"),
            "binding": reopened_binding, "asset": reopened_asset,
            "asset_path_within_copy": reopened_asset_path.resolve().is_relative_to(self.save_target.resolve()),
            "asset_wav": {key: value for key, value in reopened_file_wav.items() if key != "pcm"},
            "saved_before_vs_reopened_track_pcm": saved_residual,
            "source_editor_locked_after_reopen": {
                "dial": reopened_dial, "dial_state": reopened_dial_state,
                "numeric": reopened_numeric,
                "notice": {"bounds": reopened_notice, "text": reopened_notice_text},
            },
            "editable_ids_and_unrelated_content": reopened_meta,
        })
        self.capture("p3-freeze-saved-reopened")
        self.evidence["freeze_summary"] = {
            "track_id": TRACK_ID,
            "source_device_id": SYNTH_ID,
            "source_ids_restored_after_unfreeze": True,
            "post_fader_and_pan_edit_undo_redo": True,
            "pre_fader_pcm_matches_unfrozen_source_dbfs": first_residual["rms_dbfs"],
            "reopened_pcm_dbfs_residual": saved_residual["rms_dbfs"],
            "asset_sha256": reopened_binding.get("content_hash"),
            "tail_frames": reopened_binding.get("tail_frames"),
            "saved_reopen_revision": reopened_summary.get("revision"),
        }
        self.flush()

    def close(self) -> None:
        try:
            super().close()
        finally:
            # All roots are freshly created by this run below /tmp; never follow a
            # symlink or remove a user-selected directory.
            root = self.private_root
            try:
                if root.is_dir() and not root.is_symlink() and root.parent == Path("/tmp"):
                    shutil.rmtree(root)
            except OSError as error:
                self.evidence.setdefault("cleanup_errors", []).append(str(error))
                self.evidence["status"] = "failed_cleanup"
                self.flush()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path,
                        help="optional integrated desktop binary (default: DIVISI_WORKFLOW_BINARY or desktop-dev)")
    args = parser.parse_args()
    if args.binary is not None:
        acceptance_module.BINARY = args.binary.expanduser().resolve()
    # The reusable acceptance launcher inherits its child environment. Remove the
    # credential key before any child is started; never inspect or print its value.
    os.environ.pop("GIT_PAT", None)
    harness = FreezeWorkflow()
    result = 0
    try:
        harness.start_desktop()
        harness.run_workflow()
        harness.evidence["status"] = "passed"
        harness.record("p3_freeze_workflow_complete", harness.evidence.get("freeze_summary", {}))
        print(f"P3 freeze UI workflow passed; evidence: {harness.evidence_path}")
    except Exception as error:
        result = 1
        harness.evidence["status"] = "failed"
        harness.evidence["failure"] = f"{type(error).__name__}: {error}"
        if harness.bridge is not None:
            try:
                harness.capture("p3-freeze-failure")
            except Exception:
                pass
        harness.flush()
        print(f"P3 freeze UI workflow failed; evidence: {harness.evidence_path}", file=sys.stderr)
        print(f"{type(error).__name__}: {error}", file=sys.stderr)
    finally:
        harness.close()
    return result if harness.evidence.get("status") != "failed_cleanup" else 1


if __name__ == "__main__":
    raise SystemExit(main())
