#!/usr/bin/env python3
"""Run the opt-in performance harness and persist machine/build/command metadata as JSON."""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import platform
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests"))
from workflow.paths import BUILD_DIR, OUTPUT_DIR  # noqa: E402

PIPEWIRE_RUNNER = ROOT / "tests/pipewire/run-private.sh"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str | None:
    try:
        digest = hashlib.sha256()
        with path.open("rb") as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(chunk)
        return digest.hexdigest()
    except OSError:
        return None


def command_output(argv: list[str], timeout: float = 5.0) -> dict[str, Any]:
    try:
        completed = subprocess.run(argv, text=True, capture_output=True, timeout=timeout, check=False)
        return {
            "argv": argv,
            "return_code": completed.returncode,
            "stdout": completed.stdout.strip(),
            "stderr": completed.stderr.strip(),
        }
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {"argv": argv, "error": str(exc)}


def proc_cpu_info() -> dict[str, Any]:
    cpu_model = None
    physical_cores: set[tuple[str, str]] = set()
    current: dict[str, str] = {}
    try:
        for line in Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace").splitlines() + [""]:
            if not line.strip():
                if cpu_model is None:
                    cpu_model = current.get("model name") or current.get("Hardware")
                if "physical id" in current and "core id" in current:
                    physical_cores.add((current["physical id"], current["core id"]))
                current = {}
                continue
            key, separator, value = line.partition(":")
            if separator:
                current[key.strip()] = value.strip()
    except OSError:
        pass
    result: dict[str, Any] = {
        "model": cpu_model,
        "logical_cores": os.cpu_count(),
    }
    if physical_cores:
        result["physical_cores"] = len(physical_cores)
    return result


def memory_info() -> dict[str, Any]:
    result: dict[str, Any] = {}
    try:
        for line in Path("/proc/meminfo").read_text(encoding="ascii").splitlines():
            if line.startswith(("MemTotal:", "MemAvailable:")):
                key, value, *_ = line.split()
                result[key.rstrip(":").lower() + "_kb"] = int(value)
    except (OSError, ValueError):
        pass
    return result


def gpu_info() -> list[dict[str, Any]]:
    devices: list[dict[str, Any]] = []
    for device in sorted(Path("/sys/class/drm").glob("card[0-9]*/device")):
        record: dict[str, Any] = {"card": device.parent.name}
        for key in ("vendor", "device", "subsystem_vendor", "subsystem_device"):
            try:
                record[key] = (device / key).read_text(encoding="ascii").strip()
            except OSError:
                pass
        try:
            driver = (device / "driver").resolve(strict=True).name
            record["driver"] = driver
            version_path = Path("/sys/module") / driver / "version"
            if version_path.is_file():
                record["driver_version"] = version_path.read_text(encoding="utf-8").strip()
        except OSError:
            pass
        if len(record) > 1:
            devices.append(record)
    return devices


def machine_metadata() -> dict[str, Any]:
    uname = platform.uname()
    return {
        "os": uname.system,
        "kernel_release": uname.release,
        "kernel_version": uname.version,
        "architecture": uname.machine,
        "cpu": proc_cpu_info(),
        "memory": memory_info(),
        "gpus": gpu_info(),
        "python_version": platform.python_version(),
    }

def git_metadata() -> dict[str, Any]:
    commit = command_output(["git", "-C", str(ROOT), "rev-parse", "HEAD"])
    dirty = command_output(["git", "-C", str(ROOT), "status", "--porcelain", "--untracked-files=no"])
    return {
        "commit": commit.get("stdout") if commit.get("return_code") == 0 else None,
        "tracked_worktree_dirty": bool(dirty.get("stdout")) if dirty.get("return_code") == 0 else None,
    }


def cmake_cache_metadata(binary: Path) -> dict[str, Any] | None:
    cache = next((parent / "CMakeCache.txt" for parent in (binary.parent, *binary.parents)
                  if (parent / "CMakeCache.txt").is_file()), None)
    if cache is None:
        return None
    wanted = {
        "CMAKE_BUILD_TYPE", "CMAKE_CXX_COMPILER", "CMAKE_CXX_FLAGS",
        "CMAKE_CXX_FLAGS_RELEASE", "DIVISI_BUILD_DESKTOP", "DIVISI_BUILD_AGENT",
    }
    values: dict[str, str] = {}
    try:
        for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("//") or line.startswith("#") or "=" not in line or ":" not in line:
                continue
            left, value = line.split("=", 1)
            key = left.split(":", 1)[0]
            if key in wanted:
                values[key] = value
    except OSError:
        return None
    try:
        cache_path = str(cache.relative_to(ROOT))
    except ValueError:
        cache_path = "<build-cache-outside-repository>"
    return {"path": cache_path, "values": values}


def project_description(binary: Path) -> dict[str, Any]:
    completed = subprocess.run([str(binary), "--describe"], cwd=ROOT,
                               text=True, capture_output=True, timeout=30, check=False)
    if completed.returncode != 0:
        raise RuntimeError(f"harness --describe failed: {completed.stderr.strip()}")
    value = json.loads(completed.stdout)
    project_json = value.pop("project_json")
    value["sha256"] = sha256_bytes(project_json.encode("utf-8"))
    value["canonical_json_bytes"] = len(project_json.encode("utf-8"))
    value["fixture_source_sha256"] = sha256_file(ROOT / "src/demo/demo.cpp")
    return value


def valid_private_pipewire_environment() -> bool:
    if os.environ.get("DIVISI_PRIVATE_PIPEWIRE") != "1" or os.environ.get("DIVISI_PRIVATE_BUS") != "1":
        return False
    root_text = os.environ.get("DIVISI_PRIVATE_ROOT")
    runtime_text = os.environ.get("XDG_RUNTIME_DIR")
    if not root_text or not runtime_text or os.environ.get("PIPEWIRE_REMOTE") != "pipewire-0":
        return False
    root = Path(root_text).resolve()
    runtime = Path(runtime_text).resolve()
    return runtime == root / "runtime" and (root / "pipewire.conf").is_file()


def private_pipewire_metadata() -> dict[str, Any]:
    if not valid_private_pipewire_environment():
        return {"enabled": False, "error": "run-private.sh did not provide an isolated PipeWire runtime"}
    root = Path(os.environ["DIVISI_PRIVATE_ROOT"]).resolve()
    config_hashes: dict[str, str | None] = {}
    for name in ("pipewire.conf", "wireplumber.conf"):
        config_hashes[name] = sha256_file(root / name)
    return {
        "enabled": True,
        "remote": os.environ.get("PIPEWIRE_REMOTE"),
        "runtime_is_private": True,
        "generated_config_sha256": config_hashes,
        "core_info": command_output(["pw-cli", "info", "0"]),
        "pipewire_version": command_output(["pipewire", "--version"]),
        "wireplumber_version": command_output(["wireplumber", "--version"]),
    }


def build_harness_argv(binary: Path, mode: str, warmup: int, duration: int,
                       iterations: int) -> list[str]:
    argv = [str(binary), "--mode", mode]
    if mode in {"realtime", "concurrent"}:
        argv.extend(["--warmup-seconds", str(warmup), "--duration-seconds", str(duration)])
    elif mode == "resources":
        argv.extend(["--iterations", str(iterations)])
    return argv


def run_inner(args: argparse.Namespace) -> int:
    if args.mode in {"realtime", "concurrent"}:
        if not valid_private_pipewire_environment():
            print("private PipeWire mode must be launched through tests/pipewire/run-private.sh", file=sys.stderr)
            return 2
    argv = build_harness_argv(args.binary, args.mode, args.warmup_seconds,
                              args.duration_seconds, args.iterations)
    # The C++ harness uses cwd/build/Bench for disposable repository data.
    # Keep that tree out of the source checkout and keep its socket-related
    # runtime paths independent of caller-selected output locations.
    with tempfile.TemporaryDirectory(prefix="divisi-performance-", dir="/tmp") as working_dir:
        completed = subprocess.run(argv, cwd=working_dir, text=True,
                                   capture_output=True, check=False)
    measurement: Any = None
    parse_error = None
    try:
        measurement = json.loads(completed.stdout)
    except json.JSONDecodeError as exc:
        parse_error = str(exc)
    envelope = {
        "measurement": measurement,
        "measurement_stdout": completed.stdout if measurement is None else None,
        "measurement_stderr": completed.stderr,
        "measurement_exit_code": completed.returncode,
        "measurement_parse_error": parse_error,
        "private_pipewire": private_pipewire_metadata() if args.mode in {"realtime", "concurrent"} else None,
    }
    print(json.dumps(envelope, ensure_ascii=False, separators=(",", ":")))
    return 0


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", required=True, choices=("realtime", "concurrent", "resources", "pressure"))
    parser.add_argument("--preset", required=True, choices=("smoke", "full"))
    parser.add_argument("--binary", type=Path, default=BUILD_DIR / "divisi-performance",
                        help="performance executable (default: divisi-performance in the configured build directory)")
    parser.add_argument("--output", type=Path, help="JSON report path (default under DIVISI_TEST_OUTPUT_DIR)")
    parser.add_argument("--warmup-seconds", type=int)
    parser.add_argument("--duration-seconds", type=int)
    parser.add_argument("--iterations", type=int)
    parser.add_argument("--_inner", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if sys.prefix == sys.base_prefix:
        parser.error("use a virtualenv Python interpreter for this runner")
    args.binary = args.binary.resolve()
    if args._inner:
        return args
    if args.preset == "full" and os.environ.get("DIVISI_PERF_LONG_RUN") != "1":
        parser.error("full workload is opt-in; set DIVISI_PERF_LONG_RUN=1 when intending to run the full workload")
    if not args.binary.is_file():
        parser.error(f"performance executable does not exist: {args.binary}")
    if args.mode == "pressure":
        if args.preset != "smoke":
            parser.error("provider pressure check is a deterministic smoke-only mode")
        if any(value not in (None, 0) for value in
               (args.warmup_seconds, args.duration_seconds, args.iterations)):
            parser.error("pressure mode does not accept duration or iteration overrides")

    default_warmup, default_duration, default_iterations = {
        ("realtime", "smoke"): (2, 10, 0),
        ("realtime", "full"): (60, 1800, 0),
        ("concurrent", "smoke"): (2, 10, 0),
        ("concurrent", "full"): (10, 600, 0),
        ("resources", "smoke"): (0, 0, 3),
        ("resources", "full"): (0, 0, 100),
        ("pressure", "smoke"): (0, 0, 0),
    }[(args.mode, args.preset)]
    args.warmup_seconds = default_warmup if args.warmup_seconds is None else args.warmup_seconds
    args.duration_seconds = default_duration if args.duration_seconds is None else args.duration_seconds
    args.iterations = default_iterations if args.iterations is None else args.iterations
    if args.mode in {"realtime", "concurrent"}:
        max_warmup, max_duration = ((60, 1800) if args.mode == "realtime" else (10, 600))
        if args.warmup_seconds > max_warmup or args.duration_seconds > max_duration:
            parser.error("requested duration exceeds the mode's defined full-run maximum")
        if args.preset == "smoke" and (args.warmup_seconds > 2 or args.duration_seconds > 10):
            parser.error("smoke preset is limited to at most 2s warmup and 10s measurement")
    if args.mode == "resources":
        if args.iterations > 100:
            parser.error("resource iteration count is bounded at 100")
        if args.preset == "smoke" and args.iterations > 3:
            parser.error("resource smoke preset is limited to 3 candidates")
        if args.iterations == 0:
            parser.error("iterations must be positive")
    if args.output is None:
        stamp = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        args.output = OUTPUT_DIR / "performance" / f"{args.mode}-{args.preset}-{stamp}.json"
    else:
        args.output = args.output.resolve()
    return args


def outer_run(args: argparse.Namespace) -> int:
    started = dt.datetime.now(dt.timezone.utc)
    description = project_description(args.binary)
    harness_argv = build_harness_argv(args.binary, args.mode, args.warmup_seconds,
                                      args.duration_seconds, args.iterations)
    inner_argv = [sys.executable, str(Path(__file__).resolve()), "--_inner",
                  "--mode", args.mode, "--preset", args.preset,
                  "--binary", str(args.binary),
                  "--warmup-seconds", str(args.warmup_seconds),
                  "--duration-seconds", str(args.duration_seconds),
                  "--iterations", str(args.iterations)]
    if args.mode in {"realtime", "concurrent"}:
        execution_argv = ["bash", str(PIPEWIRE_RUNNER), *inner_argv]
    else:
        execution_argv = inner_argv
    runner_env = os.environ.copy()
    runner_env["TMPDIR"] = "/tmp"
    completed = subprocess.run(execution_argv, cwd=ROOT, env=runner_env,
                               text=True, capture_output=True, check=False)
    envelope: dict[str, Any] = {}
    parse_error = None
    try:
        envelope = json.loads(completed.stdout)
    except json.JSONDecodeError as exc:
        parse_error = str(exc)

    cmake = cmake_cache_metadata(args.binary)
    version_match = re.search(r"project\(Divisi VERSION ([^) ]+)",
                              (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))
    try:
        binary_path = str(args.binary.relative_to(ROOT))
    except ValueError:
        binary_path = str(args.binary)
    command_args = ["--mode", args.mode, "--preset", args.preset,
                    "--binary", str(args.binary), "--output", str(args.output)]
    if args.mode in {"realtime", "concurrent"}:
        command_args.extend(["--warmup-seconds", str(args.warmup_seconds),
                             "--duration-seconds", str(args.duration_seconds)])
    elif args.mode == "resources":
        command_args.extend(["--iterations", str(args.iterations)])
    script = str(Path(__file__).resolve())
    inner_command = [sys.executable, script, "--_inner", *command_args]
    execution_command = (["env", "TMPDIR=/tmp", "bash", str(PIPEWIRE_RUNNER), *inner_command]
                         if args.mode in {"realtime", "concurrent"} else inner_command)
    report = {
        "schema": "divisi.performance/v1",
        "started_at_utc": started.isoformat(),
        "finished_at_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "mode": args.mode,
        "preset": args.preset,
        "parameters": {"warmup_seconds": args.warmup_seconds,
                        "measurement_seconds": args.duration_seconds,
                        "candidate_iterations": args.iterations},
        "machine": machine_metadata(),
        "build": {
            "project_version": version_match.group(1) if version_match else None,
            **git_metadata(),
            "binary_path": binary_path,
            "binary_sha256": sha256_file(args.binary),
            "compiler": description.get("compiler"),
            "cplusplus": description.get("cplusplus"),
            "compiled_at": {"date": description.get("build_date"), "time": description.get("build_time")},
            "cmake_cache": cmake,
            "harness_source_sha256": sha256_file(ROOT / "tests/performance/harness.cpp"),
        },
        "project": description,
        "private_pipewire": envelope.get("private_pipewire"),
        "measurement": envelope.get("measurement"),
        "execution": {
            "working_directory": "fresh private directory under /tmp (created by the runner)",
            "required_environment": {"DIVISI_PERF_LONG_RUN": "1"} if args.preset == "full" else {},
            "reproducible_command": [sys.executable, script, *command_args],
            "project_description_command": [str(args.binary), "--describe"],
            "harness_command": [str(args.binary), *harness_argv[1:]],
            "execution_command": execution_command,
            "exit_code": envelope.get("measurement_exit_code", completed.returncode),
            "stderr": envelope.get("measurement_stderr", completed.stderr),
            "wrapper_stderr": completed.stderr,
            "parse_error": parse_error or envelope.get("measurement_parse_error"),
            "success": completed.returncode == 0 and envelope.get("measurement_exit_code", 0) == 0
                       and envelope.get("measurement") is not None,
        },
    }
    output = args.output
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=output.parent,
                                     prefix=f".{output.name}.", suffix=".tmp", delete=False) as stream:
        temp_path = Path(stream.name)
        json.dump(report, stream, ensure_ascii=False, indent=2, sort_keys=True)
        stream.write("\n")
    os.replace(temp_path, output)
    print(output)
    return 0 if report["execution"]["success"] else 1


def main() -> int:
    args = parse_args()
    if args._inner:
        return run_inner(args)
    return outer_run(args)


if __name__ == "__main__":
    raise SystemExit(main())
