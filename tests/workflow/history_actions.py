#!/usr/bin/env python3
"""隔离桌面中的历史事务、定向撤回和固定前后试听实测。"""
from __future__ import annotations

import argparse
import base64
import json
import os
import re
import signal
import shutil
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "python") not in sys.path:
    sys.path.insert(0, str(ROOT / "python"))
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

from divisi.sdk import DivisiClient, DivisiError  # noqa: E402
from acceptance import BINARY as DEFAULT_BINARY, PIPEWIRE_RUNNER  # noqa: E402
from workflowctl import DebugBridgeClient  # noqa: E402
from compare import CompareWorkflow as _CompareWorkflow  # noqa: E402

SCRATCH = ROOT / "build/workflow/history-actions"
_PRIVATE_ENV_REMOVALS = (
    "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "QT_QUICK_BACKEND",
    "PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR", "PIPEWIRE_CONFIG_PREFIX",
    "PIPEWIRE_CONFIG_NAME", "WIREPLUMBER_CONFIG_DIR", "DBUS_SESSION_BUS_ADDRESS",
)


class WorkflowFailure(RuntimeError):
    """带明确验收失败原因的工作流错误。"""


def require(condition: bool, label: str, expected: Any, observed: Any) -> None:
    if not condition:
        raise WorkflowFailure(f"{label}: expected {expected!r}, observed {observed!r}")


def _device(project: dict[str, Any], device_id: str) -> dict[str, Any] | None:
    return next((item for item in project.get("devices", [])
                 if isinstance(item, dict) and item.get("id") == device_id), None)


def _revision_row(history: list[dict[str, Any]], revision: str) -> dict[str, Any] | None:
    return next((row for row in history if row.get("revision") == revision), None)


def _transport_signature(value: dict[str, Any]) -> dict[str, Any]:
    keys = ("playing", "playheadQuarterNotes", "playhead_qn", "position_qn", "loopEnabled",
            "loopStartQuarterNotes", "loopEndQuarterNotes")
    return {key: value[key] for key in keys if key in value}


def validate_configuration(screen: str) -> tuple[Path, str]:
    binary = DEFAULT_BINARY
    expected_scratch = ROOT / "build/workflow/history-actions"
    if SCRATCH.is_symlink() or SCRATCH.resolve() != expected_scratch:
        raise WorkflowFailure("拒绝被重定向的历史事务工作流输出路径")
    if SCRATCH.exists() and not SCRATCH.is_dir():
        raise WorkflowFailure("历史事务工作流输出路径不是目录")
    binary = binary.resolve(strict=True)
    if not binary.is_file() or not os.access(binary, os.X_OK):
        raise WorkflowFailure(f"桌面可执行文件无效：{binary}")
    match = re.fullmatch(r"(\d+)x(\d+)x(16|24|32)", screen)
    if not match or int(match.group(1)) < 2560 or int(match.group(2)) < 1440:
        raise WorkflowFailure("历史 UI 验收必须使用不低于 2560×1440 的隔离 Xvfb")
    if not (ROOT / ".venv/bin/python").is_file():
        raise WorkflowFailure("缺少仓库 .venv；请先用 uv 创建或复用虚拟环境")
    if not PIPEWIRE_RUNNER.is_file() or shutil.which("xvfb-run") is None:
        raise WorkflowFailure("缺少隔离 PipeWire/Xvfb 测试运行器")
    return binary, screen


class HistoryActionsWorkflow:
    def __init__(self, binary: Path, screen: str, socket_runtime: Path) -> None:
        stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        self.run_id = f"{stamp}-{os.getpid()}"
        self.branch_name = "history-actions-" + self.run_id.replace("-", "")
        self.out = SCRATCH / self.run_id
        self.private = self.out / "private"
        self.home = self.private / "home"
        self.xdg = self.private / "xdg"
        self.socket_runtime = socket_runtime
        self.gateway_dir = self.socket_runtime
        self.gateway_socket = self.gateway_dir / "gateway.sock"
        self.debug_socket = self.socket_runtime / "debug.sock"
        self.log_path = self.out / "desktop.log"
        self.evidence_path = self.out / "evidence.json"
        self.binary = binary
        self.screen = screen
        self.proc: subprocess.Popen[bytes] | None = None
        self.log_file: Any = None
        self.client: DivisiClient | None = None
        self.bridge: DebugBridgeClient | None = None
        self.evidence: dict[str, Any] = {
            "harness": "tests/workflow/history_actions.py",
            "run_id": self.run_id,
            "started_utc": datetime.now(timezone.utc).isoformat(),
            "status": "RUNNING",
            "binary": str(binary),
            "display": {"xvfb_screen": screen, "minimum": "2560x1440x24"},
            "isolation": {"scratch": str(self.out), "private_home": str(self.home),
                          "socket_runtime": str(self.socket_runtime),
                          "gateway_socket": str(self.gateway_socket),
                          "debug_socket": str(self.debug_socket),
                          "audio": "private tests/pipewire/run-private.sh only"},
            "steps": [],
        }

    def flush(self) -> None:
        self.out.mkdir(mode=0o700, parents=True, exist_ok=True)
        path = self.evidence_path.with_suffix(".json.tmp")
        path.write_text(json.dumps(self.evidence, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        path.chmod(0o600)
        path.replace(self.evidence_path)
        self.evidence_path.chmod(0o600)

    def record(self, name: str, observed: Any) -> None:
        self.evidence["steps"].append({"step": name, "status": "PASSED", "observed": observed})
        self.flush()

    def wait_for(self, label: str, predicate: Callable[[], Any], timeout: float = 25) -> Any:
        end = time.monotonic() + timeout
        last: Any = None
        while time.monotonic() < end:
            if self.proc is not None and self.proc.poll() is not None:
                raise WorkflowFailure(f"隔离桌面退出 {self.proc.returncode}，日志见 {self.log_path}")
            try:
                last = predicate()
                if last:
                    return last
            except (OSError, RuntimeError, ValueError, KeyError, TypeError, DivisiError):
                pass
            time.sleep(0.12)
        raise TimeoutError(f"等待 {label} 超时；最后状态 {last!r}")

    def dbg(self, operation: str, **params: Any) -> dict[str, Any]:
        if self.bridge is None:
            raise WorkflowFailure("DebugBridge 尚未连接")
        return self.bridge.request(operation, **params)

    def bounds(self, object_name: str) -> dict[str, Any] | None:
        try:
            result = self.dbg("bounds", objectName=object_name)
        except (OSError, RuntimeError, ValueError):
            return None
        return result if isinstance(result, dict) else None
    def capture_failure_state(self) -> None:
        if self.bridge is None:
            return
        controls = ("history.reverse.confirmation", "history.reverse.author",
                    "history.reverse.target", "history.reverse.confirm", "history.reverse.cancel")
        state: dict[str, Any] = {"active_ref": self.active_ref(), "transport": self.transport()}
        for name in controls:
            bounds = self.bounds(name)
            state[name + "_bounds"] = bounds
            try:
                state[name + "_read"] = self.read(name, "visible", "enabled", "text")
            except (OSError, RuntimeError, ValueError, WorkflowFailure) as error:
                state[name + "_read_error"] = str(error)
        try:
            screenshot = self.dbg("screenshot")
            image = screenshot.get("image")
            if isinstance(image, str):
                path = self.out / "failure.png"
                path.write_bytes(base64.b64decode(image, validate=True))
                path.chmod(0o600)
                state["screenshot"] = str(path)
        except (OSError, RuntimeError, ValueError) as error:
            state["screenshot_error"] = str(error)
        self.evidence["failure_ui_state"] = state
        try:
            state["compare_panel"] = self.read(
                "compare.panel", "ready", "busy", "active", "starting",
                "requested", "selected", "sounding", "groupId", "monitorNotice",
                "historyPinned", "historyBeforeRevision", "historyAfterRevision",
                "historyResultBeforeRevision", "historyResultAfterRevision",
                "historyComparisonStale")
        except (OSError, RuntimeError, ValueError, WorkflowFailure) as error:
            state["compare_panel_read_error"] = str(error)
        self.flush()


    def click(self, object_name: str, timeout: float = 20) -> dict[str, Any]:
        item = self.wait_for(f"控件 {object_name} 可见且可用", lambda: (
            row if (row := self.bounds(object_name)) and row.get("visible") is True
            and row.get("enabled") is True else None), timeout)
        result = self.dbg("click", objectName=object_name)
        self.record("真实 GUI 点击：" + object_name, {"bounds": item.get("bounds"), "result": result})
        return result

    def read(self, object_name: str, *properties: str) -> dict[str, Any]:
        result = self.dbg("read", objectName=object_name, properties=list(properties))
        values = result.get("values", {})
        if not isinstance(values, dict):
            raise WorkflowFailure(f"控件 {object_name} 未返回属性字典")
        return values

    def controller(self) -> dict[str, Any]:
        value = self.dbg("stats").get("controller", {})
        return value if isinstance(value, dict) else {}

    def active_ref(self) -> dict[str, str]:
        project = self.controller().get("project", {})
        if not isinstance(project, dict):
            return {"branch": "", "revision": ""}
        return {"branch": str(project.get("branchName", "")),
                "revision": str(project.get("revisionId", ""))}

    def transport(self) -> dict[str, Any]:
        value = self.controller().get("transport", {})
        return value if isinstance(value, dict) else {}
    def project_state(self) -> dict[str, Any]:
        value = self.controller().get("project", {})
        return value if isinstance(value, dict) else {}

    @staticmethod
    def _safe_diagnostic_value(value: Any) -> Any:
        return _CompareWorkflow._safe_diagnostic_value(value)

    def wait_for_graph_adoption(self, expected_ref: dict[str, str],
                                timeout: float = 45) -> dict[str, Any]:
        started = time.monotonic()
        last: dict[str, Any] = {}

        def sample() -> dict[str, Any] | None:
            snapshot = _CompareWorkflow._graph_adoption_snapshot(self, expected_ref)
            engine = snapshot.get("engine")
            if isinstance(engine, dict):
                graph_error = engine.pop("graph_error", None)
                engine["graph_error_present"] = bool(graph_error)
            project = snapshot.get("project")
            if isinstance(project, dict):
                project["id_present"] = bool(project.pop("id", None))
            transport = self.transport()
            snapshot["main_transport"] = {
                key: transport[key] for key in (
                    "playing", "playheadQuarterNotes", "loopEnabled",
                    "loopStartQuarterNotes", "loopEndQuarterNotes",
                ) if key in transport
            }
            snapshot["elapsed_seconds"] = round(time.monotonic() - started, 3)
            last.clear()
            last.update(snapshot)
            return snapshot if snapshot.get("graph_adopted") is True else None

        try:
            adopted = self.wait_for("Live 主音频图采用撤回后的 Studio 修订", sample, timeout)
        except TimeoutError as error:
            diagnostic = {key: value for key, value in last.items() if not key.startswith("_")}
            diagnostic.update({"status": "NOT_PASSED", "expected_ref": dict(expected_ref),
                               "timeout_seconds": timeout})
            self.evidence.setdefault("graph_adoption_diagnostics", []).append(diagnostic)
            self.flush()
            raise TimeoutError(f"{error}; graph_diagnostic="
                               f"{json.dumps(diagnostic, ensure_ascii=False)}") from error
        diagnostic = {key: value for key, value in adopted.items() if not key.startswith("_")}
        diagnostic.update({"status": "PASSED", "expected_ref": dict(expected_ref),
                           "timeout_seconds": timeout})
        self.record("试听前 Live 主图已采用撤回后的版本", diagnostic)
        return adopted

    def start(self) -> None:
        if SCRATCH.is_symlink() or (SCRATCH.exists() and not SCRATCH.is_dir()):
            raise WorkflowFailure("拒绝使用被重定向的历史事务工作流输出路径")
        self.out.mkdir(mode=0o700, parents=True, exist_ok=False)
        for directory in (self.home, self.xdg / "config", self.xdg / "data", self.xdg / "cache",
                          self.xdg / "state"):
            directory.mkdir(mode=0o700, parents=True, exist_ok=True)
            directory.chmod(0o700)
        self.log_file = self.log_path.open("wb")
        env = os.environ.copy()
        env.update({"HOME": str(self.home), "TMPDIR": "/tmp",
                    "XDG_CONFIG_HOME": str(self.xdg / "config"),
                    "XDG_DATA_HOME": str(self.xdg / "data"),
                    "XDG_CACHE_HOME": str(self.xdg / "cache"),
                    "XDG_STATE_HOME": str(self.xdg / "state"),
                    "DIVISI_DEV_BRIDGE": "1", "QT_QPA_PLATFORM": "xcb",
                    "QT_SCALE_FACTOR": "1", "QSG_RHI_BACKEND": "opengl",
                    "LIBGL_ALWAYS_SOFTWARE": "1", "PYTHONPATH": str(ROOT / "python")})
        for key in _PRIVATE_ENV_REMOVALS:
            env.pop(key, None)
        command = [str(PIPEWIRE_RUNNER), "env", f"HOME={self.home}",
                   f"XDG_CONFIG_HOME={self.xdg / 'config'}", f"XDG_DATA_HOME={self.xdg / 'data'}",
                   f"XDG_CACHE_HOME={self.xdg / 'cache'}", f"XDG_STATE_HOME={self.xdg / 'state'}",
                   "xvfb-run", "-a", "-s", f"-screen 0 {self.screen}", str(self.binary), "--demo",
                   "--socket", str(self.gateway_dir), "--debug-socket", str(self.debug_socket)]
        self.evidence["launch"] = {"program": str(self.binary), "args": ["--demo", "--socket <private>",
                                                                          "--debug-socket <private>"],
                                    "screen": self.screen}
        self.flush()
        self.proc = subprocess.Popen(command, cwd=ROOT, env=env, stdout=self.log_file,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        deadline = time.monotonic() + 45
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise WorkflowFailure(f"隔离桌面在启动时退出 {self.proc.returncode}；日志见 {self.log_path}")
            try:
                self.bridge = DebugBridgeClient(str(self.debug_socket), timeout=10)
                break
            except (OSError, TimeoutError):
                time.sleep(0.1)
        if self.bridge is None:
            raise TimeoutError("DebugBridge 未在隔离桌面启动")
        self.client = DivisiClient(str(self.gateway_socket), client_identity="history-actions",
                                   capabilities={"audio": True}, timeout=60)
        deadline = time.monotonic() + 45
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise WorkflowFailure("桌面在 Gateway 启动前退出")
            try:
                self.client.connect()
                break
            except (OSError, DivisiError):
                time.sleep(0.1)
        else:
            raise TimeoutError("隔离 Gateway 未启动")
        self.wait_for("桌面加载 Demo 工程", lambda: (
            ref if (ref := self.active_ref()).get("branch") == "main" and ref.get("revision") else None))
        self.record("隔离 QHD 桌面已启动", {"active_ref": self.active_ref(), "pid": self.proc.pid})

    def commit(self, branch: str, base_revision: str, operations: list[dict[str, Any]],
               label: str, key: str) -> dict[str, Any]:
        assert self.client is not None
        staged = self.client.edit(branch, base_revision, operations, label=label,
                                  idempotency_key=key + "-edit")
        transaction_id = str(staged.get("transaction_id", ""))
        require(bool(transaction_id), label + " transaction id", True, staged)
        committed = self.client.commit(branch, transaction_id, base_revision,
                                       idempotency_key=key + "-commit")
        require(bool(committed.get("revision")), label + " committed revision", True, committed)
        return {"staged": staged, "commit": committed}

    def run(self) -> None:
        assert self.client is not None
        summary = self.client.inspect(branch="main", object="summary").get("data", {})
        base_revision = str(summary.get("revision", ""))
        require(bool(base_revision), "Demo 初始修订", "non-empty", summary)
        base = self.client.inspect(branch="main", revision=base_revision, object="project").get("data", {})
        created_branch = self.client.branch(self.branch_name, from_revision=base_revision,
                                            idempotency_key=self.run_id + "-branch")
        self.record("SDK 创建私有历史验收分支", created_branch)
        device_id = "demo.chord_bus.filter"
        device = _device(base, device_id)
        require(device is not None, "Demo Filter 存在", device_id, device)
        owner_track = next((track for track in base.get("tracks", [])
                            if track.get("id") == device.get("track_id")
                            or device_id in track.get("device_ids", [])), None)
        require(owner_track is not None, "Demo Filter 所属轨道", "track object", base.get("tracks", []))
        owner_track_name = str(owner_track.get("name", "")).split(" · ")[0]
        parameters = device.get("parameters", {}) if isinstance(device, dict) else {}
        require(isinstance(parameters, dict) and "cutoff" in parameters and "resonance" in parameters,
                "Demo Filter 参数", ["cutoff", "resonance"], parameters)
        base_cutoff = float(parameters["cutoff"])
        base_resonance = float(parameters["resonance"])
        later_resonance = 0.7 if base_resonance != 0.7 else 0.8
        target_label = "History Actions target cutoff"
        target = self.commit(self.branch_name, base_revision, [
            {"op": "parameter.set", "target": f"{device_id}/cutoff", "value": 16000, "unit": "Hz"},
        ], target_label, self.run_id + "-target")
        target_revision = str(target["commit"]["revision"])
        later = self.commit(self.branch_name, target_revision, [
            {"op": "parameter.set", "target": f"{device_id}/resonance",
             "value": later_resonance, "unit": "Q"},
        ], "History Actions later disjoint edit", self.run_id + "-later")
        later_revision = str(later["commit"]["revision"])
        main_after_sdk = self.active_ref()
        require(main_after_sdk == {"branch":"main","revision":base_revision},
                "候选提交不改主线", {"branch":"main","revision":base_revision}, main_after_sdk)
        history_before = self.client.history(branch=self.branch_name, limit=1000).get("revisions", [])
        target_record = _revision_row(history_before, target_revision)
        require(target_record is not None, "历史包含目标操作修订", target_revision, history_before)
        target_author = str(target_record.get("author", ""))
        require(bool(target_author), "历史作者非空", "author string", target_author)
        require(target_label in str(target_record.get("label", "")), "历史意图标签可查", target_label,
                target_record.get("label"))
        self.record("提交目标事务与后续不相交编辑", {
            "base_revision": base_revision, "target_revision": target_revision,
            "later_revision": later_revision, "target_author": target_record.get("author"),
            "target_label": target_record.get("label"), "base_cutoff_hz": base_cutoff,
            "later_resonance": later_resonance,
        })
        sidebar = self.read("sidebar.collaboration", "checked").get("checked")
        if sidebar is not True:
            self.click("sidebar.collaboration")
        switch_control = "branch.switch:" + self.branch_name
        self.wait_for("可切换到私有历史验收分支", lambda: (
            row if (row := self.bounds(switch_control)) and row.get("visible") is True
            and row.get("enabled") is True else None), timeout=30)
        self.click(switch_control)
        self.wait_for("Studio 切换到验收分支最新修订", lambda: (
            ref if (ref := self.active_ref()).get("branch") == self.branch_name
            and ref.get("revision") == later_revision else None), timeout=40)
        later_ref = {"branch": self.branch_name, "revision": later_revision}
        branch_graph = self.wait_for_graph_adoption(later_ref, timeout=45)
        require(self.active_ref() == later_ref,
                "分支主图就绪时 Studio 与验收分支修订一致", later_ref, self.active_ref())
        before_transport = _transport_signature(self.transport())
        self.record("切换验收分支后等待其 Live 主图就绪，再建立传输基线", {
            "engine": branch_graph.get("engine"), "project": branch_graph.get("project"),
            "transport": branch_graph.get("main_transport"),
            "transport_baseline": before_transport,
        })
        reverse_control = "history.reverse:" + target_revision
        self.wait_for("历史记录中目标撤回按钮", lambda: (
            row if (row := self.bounds(reverse_control)) and row.get("visible") is True
            and row.get("enabled") is True else None), timeout=25)
        self.click(reverse_control)
        confirmation = self.wait_for("定向撤回确认层的真实按钮显示", lambda: (
            row if (row := self.bounds("history.reverse.confirm")) and row.get("visible") is True
            and row.get("enabled") is True else None))
        author_text = self.read("history.reverse.author", "text").get("text", "")
        target_text = self.read("history.reverse.target", "text").get("text", "")
        require(target_author in author_text, "确认层精确显示操作者", target_author, author_text)
        require(target_revision in target_text, "确认层精确显示目标修订", target_revision, target_text)
        self.record("确认层显示精确目标与作者", {
            "confirmation_button_visible": confirmation.get("visible"),
            "cancel_button": self.bounds("history.reverse.cancel"),
            "author_text": author_text, "target_text": target_text, "current_head": later_revision,
        })
        self.click("history.reverse.cancel")
        cancelled_ref = self.active_ref()
        require(cancelled_ref.get("revision") == later_revision,
                "取消确认不会提交反向事务", later_revision, cancelled_ref.get("revision"))
        self.click(reverse_control)
        confirmation = self.wait_for("重新确认定向撤回的真实按钮显示", lambda: (
            row if (row := self.bounds("history.reverse.confirm")) and row.get("visible") is True
            and row.get("enabled") is True else None))
        author_text = self.read("history.reverse.author", "text").get("text", "")
        target_text = self.read("history.reverse.target", "text").get("text", "")
        require(target_author in author_text, "二次确认显示精确操作者", target_author, author_text)
        require(target_revision in target_text, "二次确认显示精确修订", target_revision, target_text)
        self.record("用户取消后重新明确确认", {"cancelled_head": cancelled_ref.get("revision"),
                                              "author_text": author_text, "target_text": target_text})
        self.click("history.reverse.confirm")
        reversed_ref = self.wait_for("定向反向事务产生新修订", lambda: (
            ref if (ref := self.active_ref()).get("branch") == self.branch_name
            and ref.get("revision") not in (later_revision, target_revision, base_revision) else None), timeout=45)
        result_history = self.client.history(branch=self.branch_name, limit=1000).get("revisions", [])
        reverse_record = _revision_row(result_history, reversed_ref["revision"])
        require(reverse_record is not None and reverse_record.get("parents", [None])[0] == later_revision,
                "反向事务以最新版本为父项", later_revision, reverse_record)
        require(target_revision in {row.get("revision") for row in result_history},
                "撤回不删除已发布历史", target_revision, [row.get("revision") for row in result_history])
        require(target_label in str(reverse_record.get("label", "")), "反向事务标签追溯目标操作", target_label,
                reverse_record.get("label"))
        reverted = self.client.inspect(branch=self.branch_name, revision=reversed_ref["revision"], object="project").get("data", {})
        main_after_reverse = self.client.inspect(branch="main", object="summary").get("data", {})
        require(main_after_reverse.get("revision") == base_revision,
                "候选分支的撤回不改主线", base_revision, main_after_reverse.get("revision"))
        reverted_device = _device(reverted, device_id) or {}
        reverted_parameters = reverted_device.get("parameters", {})
        require(float(reverted_parameters.get("cutoff", float("nan"))) == base_cutoff,
                "撤回只反向目标 Cutoff", base_cutoff, reverted_parameters.get("cutoff"))
        require(float(reverted_parameters.get("resonance", float("nan"))) == later_resonance,
                "后续 Resonance 编辑保留", later_resonance, reverted_parameters.get("resonance"))
        self.record("定向反向提交保留后续编辑且不删历史", {
            "reversed_revision": reversed_ref["revision"], "parent": later_revision,
            "target_revision_retained": target_revision,
            "cutoff_hz": reverted_parameters.get("cutoff"),
            "resonance": reverted_parameters.get("resonance"),
        })
        self.wait_for("撤回后 Studio 显示最新历史", lambda: (
            ref if (ref := self.active_ref()).get("branch") == self.branch_name
            and ref.get("revision") == reversed_ref["revision"] else None), timeout=30)
        self.click("history.inspect:" + target_revision)
        compare_button = self.wait_for("历史详情操作前后比较按钮", lambda: (
            row if (row := self.bounds("collaboration.compareHistory")) and row.get("visible") is True
            and row.get("enabled") is True else None), timeout=30)
        impact_text = self.read("history.impact", "text").get("text", "")
        require(owner_track_name in impact_text and "全曲基础值" in impact_text,
                "历史摘要显示参数轨道与全曲基础值",
                owner_track_name + " · 全曲基础值", impact_text)
        self.record("历史详情显示影响轨道和定位摘要", {"track":owner_track_name, "summary":impact_text})
        self.click("collaboration.compareHistory")
        self.wait_for("历史比较面板已打开且两端修订固定", lambda: (
            value if (value := self.read("compare.panel", "historyPinned", "historyBeforeRevision",
                                         "historyAfterRevision")).get("historyPinned") is True
            and value.get("historyBeforeRevision") == target_record["parents"][0]
            and value.get("historyAfterRevision") == target_revision else None), timeout=30)
        pair = self.read("compare.panel", "historyPinned", "historyBeforeRevision", "historyAfterRevision", "problem")
        require(pair.get("historyBeforeRevision") == target_record["parents"][0]
                and pair.get("historyAfterRevision") == target_revision,
                "ComparePanel 固定事务前后修订",
                [target_record["parents"][0], target_revision], pair)
        self.record("历史事务通过 ComparePanel 固定前后修订", {
            "history_details_button": compare_button.get("visible"), "pinned_pair": pair,
        })
        self.wait_for("历史对比准备按钮可用", lambda: (
            row if (row := self.bounds("compare.prepare")) and row.get("visible") is True
            and row.get("enabled") is True else None), timeout=35)
        self.click("compare.prepare")
        self.wait_for("固定历史版本对比准备完成", lambda: (
            value if (value := self.read("compare.panel", "ready", "busy", "active")).get("ready") is True
            and value.get("busy") is False else None), timeout=90)
        prepared = self.read("compare.panel", "ready", "active", "historyBeforeRevision", "historyAfterRevision",
                             "historyResultBeforeRevision", "historyResultAfterRevision",
                             "historyComparisonStale")
        require(prepared.get("historyComparisonStale") is False,
                "固定历史 before 与活动 head 不同不应误判为 stale",
                False, prepared.get("historyComparisonStale"))
        require(prepared.get("historyResultBeforeRevision") == target_record["parents"][0]
                and prepared.get("historyResultAfterRevision") == target_revision,
                "Compare 结果元数据保留精确历史前后版本",
                [target_record["parents"][0], target_revision],
                [prepared.get("historyResultBeforeRevision"), prepared.get("historyResultAfterRevision")])
        require(prepared.get("active") is False, "准备对比不自动启动试听", False, prepared.get("active"))
        require(self.active_ref() == reversed_ref, "准备历史比较不切换主线版本", reversed_ref, self.active_ref())
        require(_transport_signature(self.transport()) == before_transport,
                "准备历史比较不跳转或启动主传输", before_transport, _transport_signature(self.transport()))
        self.record("历史比较只准备，不自动播放或改变主传输", prepared)
        graph_before_audition = self.wait_for_graph_adoption(reversed_ref, timeout=45)
        require(self.active_ref() == reversed_ref,
                "Live 主图就绪时 Studio 仍处于撤回后的修订", reversed_ref, self.active_ref())
        require(_transport_signature(self.transport()) == before_transport,
                "等待 Live 主图采用修订不启动或移动主传输",
                before_transport, _transport_signature(self.transport()))
        self.record("Live 已就绪且未改变主分支或播放头后才请求试听", {
            "engine": graph_before_audition.get("engine"),
            "project": graph_before_audition.get("project"),
            "requested_ref": graph_before_audition.get("requested_ref"),
            "main_transport": graph_before_audition.get("main_transport"),
        })
        self.click("compare.play")
        self.wait_for("显式试听按钮启动并实际播出修改前版本", lambda: (
            value if (value := self.read("compare.panel", "active", "sounding")).get("active") is True
            and value.get("sounding") == 0 else None), timeout=25)
        audible = self.read("compare.panel", "active", "sounding", "historyBeforeRevision", "historyAfterRevision")
        require(audible.get("sounding") == 0, "试听先播放修改前版本", 0, audible.get("sounding"))
        self.click("compare.slot.1")
        after_audition = self.wait_for("显式切换到修改后版本", lambda: (
            value if (value := self.read("compare.panel", "sounding", "active")).get("active") is True
            and value.get("sounding") == 1 else None), timeout=20)
        require(self.active_ref() == reversed_ref, "切换到修改后版本不改主线", reversed_ref, self.active_ref())
        require(_transport_signature(self.transport()) == before_transport,
                "Compare 前后版本切换不改变主播放头", before_transport, _transport_signature(self.transport()))
        self.record("用户明确试听修改前并切换到修改后", {"before":audible,"after":after_audition})
        require(self.active_ref() == reversed_ref, "Compare 试听期间主线版本不变", reversed_ref, self.active_ref())
        require(_transport_signature(self.transport()) == before_transport,
                "Compare 试听不改变主播放头", before_transport, _transport_signature(self.transport()))
        self.click("compare.stop")
        self.wait_for("Compare 试听停止", lambda: (
            value if (value := self.read("compare.panel", "active")).get("active") is False else None), timeout=20)
        self.click("branch.refresh")
        self.wait_for("刷新历史详情后可切回主分支", lambda: (
            row if (row := self.bounds("branch.switch:main")) and row.get("visible") is True
            and row.get("enabled") is True else None), timeout=25)
        self.click("branch.switch:main")
        main_ref = self.wait_for("历史比较离开原分支后切回主线", lambda: (
            ref if (ref := self.active_ref()).get("branch") == "main"
            and ref.get("revision") == base_revision else None), timeout=35)
        invalidated = self.wait_for("切换分支后历史比较固定结果标记失效", lambda: (
            value if (value := self.read("compare.panel", "historyComparisonStale",
                                         "historyResultBeforeRevision", "historyResultAfterRevision"))
            .get("historyComparisonStale") is True else None), timeout=25)
        require(invalidated.get("historyResultBeforeRevision") == target_record["parents"][0]
                and invalidated.get("historyResultAfterRevision") == target_revision,
                "失效历史结果仍准确标示固定前后版本",
                [target_record["parents"][0], target_revision],
                [invalidated.get("historyResultBeforeRevision"), invalidated.get("historyResultAfterRevision")])
        play_after_branch_change = self.bounds("compare.play")
        require(play_after_branch_change is not None and play_after_branch_change.get("enabled") is False,
                "原工程分支变化后禁止继续试听已失效历史组",
                False, play_after_branch_change)
        self.record("切换分支使历史比较失效且保留固定版本标识", {
            "main_ref": main_ref, "history_result": invalidated,
            "play_enabled": play_after_branch_change.get("enabled") if play_after_branch_change else None,
        })
        screenshot = self.dbg("screenshot")
        image = screenshot.get("image")
        if not isinstance(image, str):
            raise WorkflowFailure("缺少最终 GUI 截图证据")
        screenshot_path = self.out / "passed.png"
        screenshot_path.write_bytes(base64.b64decode(image, validate=True))
        screenshot_path.chmod(0o600)
        self.evidence["gui_screenshot"] = str(screenshot_path)
        self.evidence["final_ui_state"] = {
            "active_ref": main_ref, "transport": _transport_signature(self.transport()),
            "history_comparison_stale": invalidated.get("historyComparisonStale"),
            "history_before_revision": invalidated.get("historyResultBeforeRevision"),
            "history_after_revision": invalidated.get("historyResultAfterRevision"),
            "play_enabled": play_after_branch_change.get("enabled"),
        }
        self.evidence["status"] = "PASSED"
        self.evidence["completed_utc"] = datetime.now(timezone.utc).isoformat()
        self.flush()

    def close(self) -> None:
        try:
            if self.bridge is not None:
                try:
                    self.click("compare.stop", timeout=1)
                except Exception:
                    pass
                try:
                    self.bridge.close()
                except OSError:
                    pass
        finally:
            self.bridge = None
        try:
            if self.client is not None:
                try:
                    self.client.close()
                except Exception:
                    pass
                self.client = None
            if self.proc is not None and self.proc.poll() is None:
                try:
                    os.killpg(self.proc.pid, signal.SIGTERM)
                    self.proc.wait(timeout=8)
                except (OSError, subprocess.TimeoutExpired):
                    try:
                        os.killpg(self.proc.pid, signal.SIGKILL)
                    except OSError:
                        pass
                    self.proc.wait(timeout=5)
            self.proc = None
        finally:
            if self.log_file is not None:
                self.log_file.close()
                self.log_file = None


def _formatter_probes() -> dict[str, str]:
    bun = shutil.which("bun")
    if not bun:
        raise WorkflowFailure("ChangeLabels formatter probes require Bun")
    script = r'''
const text = await Bun.file("app/desktop/qml/ChangeLabels.js").text()
const source = text.replace(/^\.pragma library\n\.import "Style\.js" as S\n/, "")
const S = {
    title: value => value || "",
    fmt: value => String(value),
    time: value => value && typeof value === "object"
        ? value.numerator / value.denominator : value,
    byId: () => null, deviceName: value => value, kinds: {}, deviceTypes: {}
}
const create = new Function("S", source + "\nreturn create;")(S)
function clipChange(end) {
    return {selector:{entity:"clip",id:"c",field:"length",interval_start:0,interval_end:end},
            before:0,after:end}
}
const clipProject = {tracks:[{id:"t",name:"Track"}],
                     clips:[{id:"c",track_id:"t",pattern_id:"p"}]}
const oneBar = create(clipProject, {}, [clipChange(4)]).summary([clipChange(4)])
const longSpan = create(clipProject, {}, [clipChange(404)]).summary([clipChange(404)])
const historicalProject = {
    id:"project",sample_rate:48000,
    tempo_map:[{at:{numerator:0,denominator:1},bpm:120}],
    time_signature_map:[{at:{numerator:0,denominator:1},numerator:4,denominator:4}],
    tracks:[{id:"t",name:"Track"}],
    clips:[{id:"c",track_id:"t",timebase:"absolute",absolute_frame_anchor:192000,absolute_duration_frames:19200}]
}
const historicalContext = [
    {selector:{entity:"project",id:"project",field:"sample_rate"},object:48000},
    {selector:{entity:"project",id:"project",field:"tempo_map"},object:[
        {at:{numerator:0,denominator:1},bpm:120},
        {at:{numerator:4,denominator:1},bpm:90},
        {at:{numerator:7,denominator:1},bpm:150}]},
    {selector:{entity:"project",id:"project",field:"time_signature_map"},object:[
        {at:{numerator:0,denominator:1},numerator:4,denominator:4},
        {at:{numerator:4,denominator:1},numerator:3,denominator:4},
        {at:{numerator:7,denominator:1},numerator:7,denominator:8}]}
]
const historicalChange = {selector:{entity:"clip",id:"c",field:"length",interval_start:7,interval_end:8},
                          before:1,after:1}
const historicalLabels = create(historicalProject,{},[historicalChange],[historicalContext,historicalContext])
const historicalMixedMeter = historicalLabels.summary([historicalChange])
const historicalAbsolute = historicalLabels.describe(
    {entity:"clip",id:"c",field:"$entity"},historicalProject.clips[0],historicalContext)

const pattern = {id:"p",loop_duration:16,notes:[{id:"n",start:12,length:1,velocity:80}]}
const clip1 = {id:"c1",pattern_id:"p",track_id:"t1",timebase:"musical",
               start:32,length:32,source_offset:8,loop:true,loop_duration:16}
const clip2 = {id:"c2",pattern_id:"p",track_id:"t2",timebase:"musical",
               start:8,length:16,source_offset:0,loop:false,loop_duration:16}
const tracks = [{id:"t1",name:"Chord Bus"},{id:"t2",name:"Pluck"}]
const noteSnapshot = (start,sourceOffset) => [
    {selector:{entity:"pattern",id:"p",field:"$entity"},
     object:{...pattern,notes:[{id:"n",start,length:1,velocity:start === 12 ? 80 : 90}]}},
    {selector:{entity:"clip",id:"c1",field:"$entity"},object:clip1},
    {selector:{entity:"clip",id:"c2",field:"$entity"},object:{...clip2,source_offset:sourceOffset}}
]
const noteChange = {selector:{entity:"note",id:"n",parent_id:"p",field:"velocity"},
                    before:80,after:90}
const noteProject = {tracks,patterns:[pattern],clips:[],devices:[]}
const sharedNote = create(noteProject, {}, [noteChange],
                          [noteSnapshot(12,0),noteSnapshot(13,1)]).summary([noteChange])
const unlocatedNote = create(noteProject, {}, [noteChange], [null,null]).summary([noteChange])

const deviceProject = {
    tracks:[{id:"track",name:"Chord Bus",device_ids:["filter"]}],
    devices:[{id:"filter",name:"Filter",track_id:"track"}]
}
const parameter = {selector:{entity:"device",id:"filter",field:"parameters",key:"cutoff"},
                   before:12000,after:16000}
const baseValue = create(deviceProject, {}, [parameter]).summary([parameter])
const timedParameter = {...parameter,selector:{...parameter.selector,interval_start:0,interval_end:4}}
const timeScoped = create(deviceProject, {}, [timedParameter]).summary([timedParameter])
console.log(JSON.stringify({oneBar,longSpan,sharedNote,unlocatedNote,baseValue,timeScoped,
                            historicalMixedMeter,historicalAbsolute}))
'''
    try:
        result = subprocess.run([bun, "-e", script], cwd=ROOT, text=True,
                                capture_output=True, timeout=20, check=False)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise WorkflowFailure(f"ChangeLabels formatter probes could not run: {type(error).__name__}") from error
    if result.returncode != 0:
        raise WorkflowFailure("ChangeLabels formatter probes failed: " + result.stderr[-1200:])
    try:
        observed = json.loads(result.stdout)
    except json.JSONDecodeError as error:
        raise WorkflowFailure("ChangeLabels formatter probes returned invalid JSON") from error
    expected = {
        "oneBar":"Track  ·  第 1 小节  ·  1 项",
        "longSpan":"Track  ·  第 1–101 小节  ·  1 项",
        "sharedNote":"Chord Bus、Pluck  ·  第 6–14 小节  ·  1 项",
        "baseValue":"Chord Bus  ·  全曲基础值  ·  1 项",
        "historicalMixedMeter":"Track  ·  第 3 小节  ·  1 项",
        "historicalAbsolute":"绝对 · 第 3 小节起 · 1",
    }
    for key, value in expected.items():
        require(observed.get(key) == value, "ChangeLabels formatter probe " + key, value, observed.get(key))
    require("全曲基础值" not in observed.get("timeScoped", ""),
            "带时间窗的设备参数不误标全曲基础值", False, observed.get("timeScoped"))
    require("全曲基础值" not in observed.get("unlocatedNote", "")
            and "小节位置未标明" in observed.get("unlocatedNote", ""),
            "缺少快照定位的音符不伪造全曲范围",
            "unknown bar location", observed.get("unlocatedNote"))
    return observed

def self_test() -> int:
    require(_revision_row([{"revision": "r1"}], "r1") == {"revision": "r1"},
            "history parser self-test", "revision row", _revision_row([{"revision": "r1"}], "r1"))
    require(_transport_signature({"playing": False, "playheadQuarterNotes": 8.0, "other": 9})
            == {"playing": False, "playheadQuarterNotes": 8.0},
            "transport signature self-test", {"playing": False, "playheadQuarterNotes": 8.0},
            _transport_signature({"playing": False, "playheadQuarterNotes": 8.0, "other": 9}))
    formatter = _formatter_probes()
    print(json.dumps({"status": "PASSED", "mode": "self-test",
                      "formatter_probes": formatter}, ensure_ascii=False))
    return 0


def _run_with_socket_runtime(args: argparse.Namespace, socket_runtime: Path) -> int:
    workflow: HistoryActionsWorkflow | None = None
    try:
        binary, screen = validate_configuration(args.screen)
        SCRATCH.mkdir(mode=0o700, parents=True, exist_ok=True)
        SCRATCH.chmod(0o700)
        workflow = HistoryActionsWorkflow(binary, screen, socket_runtime)
        workflow.start()
        workflow.run()
        print(json.dumps({"status": "PASSED", "evidence": str(workflow.evidence_path)}, ensure_ascii=False))
        return 0
    except BaseException as error:
        if workflow is not None:
            workflow.evidence["status"] = "NOT_PASSED"
            workflow.evidence["failure"] = {"type": type(error).__name__, "message": str(error)}
            workflow.capture_failure_state()
        print(json.dumps({"status": "NOT_PASSED", "error": str(error),
                          "evidence": str(workflow.evidence_path) if workflow else None},
                         ensure_ascii=False), file=sys.stderr)
        return 1
    finally:
        if workflow is not None:
            workflow.close()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--run", action="store_true", help="运行隔离桌面与真实 GUI/事务验收")
    mode.add_argument("--self-test", action="store_true", help="只运行离线辅助函数检查")
    parser.add_argument("--screen", default=os.environ.get("DIVISI_WORKFLOW_XVFB_SCREEN", "2560x1440x24"))
    args = parser.parse_args(argv)
    if not args.run:
        return self_test()
    with tempfile.TemporaryDirectory(prefix="divisi-history-", dir="/tmp") as socket_runtime:
        return _run_with_socket_runtime(args, Path(socket_runtime))


if __name__ == "__main__":
    raise SystemExit(main())
