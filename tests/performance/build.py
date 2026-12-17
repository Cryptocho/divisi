"""Measure an isolated Release build with a selected virtualenv Python and explicit --run."""
from __future__ import annotations

import argparse
import json
import os
import platform
import signal
import stat
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests"))
from workflow.paths import OUTPUT_DIR  # noqa: E402

SCOPE = Path("performance/build")
RUN_ROOT = OUTPUT_DIR / SCOPE
SOURCE = Path("app/cli/main.cpp")
OBJECT = Path("CMakeFiles/divisi-cli.dir") / SOURCE.with_suffix(".cpp.o")
PRODUCT = Path("divisi-cli")
SAMPLE_SECONDS = 0.05


def reject_symlink_components(path: Path) -> None:
    current = Path(path.anchor)
    for part in path.parts[1:]:
        current /= part
        if current.is_symlink():
            raise RuntimeError(f"拒绝符号链接路径：{current}")


def scratch(preset: str) -> Path:
    parent = OUTPUT_DIR
    reject_symlink_components(parent)
    parent.mkdir(parents=True, exist_ok=True)
    reject_symlink_components(parent)
    if not parent.is_dir():
        raise RuntimeError(f"拒绝非普通目录：{parent}")
    for part in SCOPE.parts:
        parent /= part
        parent.mkdir(exist_ok=True)
        reject_symlink_components(parent)
        if not parent.is_dir():
            raise RuntimeError(f"拒绝非普通目录：{parent}")
    return Path(tempfile.mkdtemp(prefix=f"{preset}-", dir=parent))


def display_path(path: Path) -> str:
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


def isolated_env(run: Path) -> dict[str, str]:
    env = {"PATH": os.defpath, "LC_ALL": "C.UTF-8", "CCACHE_DISABLE": "1"}
    for key, name in {
        "HOME": "home", "XDG_CONFIG_HOME": "config", "XDG_CACHE_HOME": "cache",
        "XDG_DATA_HOME": "data", "XDG_STATE_HOME": "state", "XDG_RUNTIME_DIR": "runtime",
        "TMPDIR": "tmp", "CCACHE_DIR": "ccache", "SCCACHE_DIR": "sccache",
    }.items():
        directory = run / "private" / name
        directory.mkdir(mode=0o700, parents=True)
        env[key] = str(directory)
    return env


def session_rss_bytes(session_id: int) -> int:
    pages = 0
    for entry in Path("/proc").iterdir():
        if not entry.name.isdecimal():
            continue
        try:
            if os.getsid(int(entry.name)) == session_id:
                # The comm field is parenthesized and can itself contain spaces or ')'.
                pages += int((entry / "stat").read_bytes().rpartition(b")")[2].split()[21])
        except (OSError, IndexError, ValueError):
            continue  # A process may exit during the scan.
    return pages * os.sysconf("SC_PAGE_SIZE")


def measure(argv: list[str], env: dict[str, str], log: Path) -> dict:
    """Reap this command and sample all processes in its dedicated session concurrently."""
    stop = threading.Event()
    peak = samples = 0

    def sample() -> None:
        nonlocal peak, samples
        while not stop.is_set():
            peak = max(peak, session_rss_bytes(child.pid))
            samples += 1
            stop.wait(SAMPLE_SECONDS)

    with log.open("wb") as output:
        start = time.perf_counter()
        child = subprocess.Popen(argv, cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
                                 stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
        observer = threading.Thread(target=sample)
        status = None
        try:
            observer.start()
            _, status, usage = os.wait4(child.pid, 0)
            elapsed = time.perf_counter() - start
        except BaseException:
            if status is None:
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                try:
                    _, status, _ = os.wait4(child.pid, 0)
                except ChildProcessError:
                    pass  # SIGINT may have arrived just after wait4 reaped the command.
            raise
        finally:
            child.returncode = os.waitstatus_to_exitcode(status) if status is not None else -signal.SIGKILL
            stop.set()
            if observer.ident is not None:
                observer.join()
    return {"argv": argv, "log": log.name, "exit_code": child.returncode,
            "wall_seconds": round(elapsed, 6), "sampled_session_peak_rss_bytes": peak,
            "rss_samples": samples, "wait4_max_rss_bytes": usage.ru_maxrss * 1024}


def capture(argv: list[str], env: dict[str, str]) -> str:
    return subprocess.check_output(argv, cwd=ROOT, env=env, text=True, timeout=15).strip()


def cache_values(tree: Path) -> dict[str, str]:
    keys = {"CMAKE_BUILD_TYPE", "CMAKE_GENERATOR", "CMAKE_CXX_COMPILER",
            "CMAKE_CXX_COMPILER_LAUNCHER", "DIVISI_PYTHON_EXECUTABLE"}
    fields = {}
    for line in (tree / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        left, equals, value = line.partition("=")
        key = left.partition(":")[0]
        if equals and key in keys:
            fields[key] = value
    return fields


def ninja_outputs(tree: Path) -> dict[str, tuple[str, str, str, str]]:
    outputs = {}
    for line in (tree / ".ninja_log").read_text(encoding="utf-8").splitlines()[1:]:
        start, end, mtime, target, command_hash = line.split("\t")
        outputs[target] = (start, end, mtime, command_hash)
    return outputs


def rebuild_object(tree: Path) -> None:
    # No user-controlled path; refuse symlinks, including through parent components.
    if tree.name != "tree" or tree.parent.parent != RUN_ROOT:
        raise RuntimeError("拒绝修改测量目录之外的对象文件")
    obj = tree / OBJECT
    if obj.resolve(strict=True) != obj or not stat.S_ISREG(obj.lstat().st_mode):
        raise RuntimeError("拒绝删除非预期的 CLI 对象文件")
    obj.unlink()


def directory_size(tree: Path) -> dict[str, int]:
    logical = allocated = files = 0
    for parent, _, names in os.walk(tree, followlinks=False):
        for name in names:
            info = (Path(parent) / name).lstat()
            if stat.S_ISREG(info.st_mode):
                logical += info.st_size
                allocated += info.st_blocks * 512
                files += 1
    return {"regular_files": files, "logical_bytes": logical, "allocated_bytes": allocated}


def machine() -> dict:
    cpu = next((line.partition(":")[2].strip() for line in
                Path("/proc/cpuinfo").read_text(encoding="utf-8").splitlines()
                if line.startswith("model name")), None)
    return {"architecture": platform.machine(), "kernel": platform.release(),
            "os": platform.freedesktop_os_release().get("PRETTY_NAME"), "cpu": cpu,
            "logical_cpus_available": len(os.sched_getaffinity(0)),
            "memory_bytes": os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE"),
            "python": platform.python_version()}


def run_build(preset: str, jobs: int) -> int:
    run = scratch(preset)
    tree = run / "tree"
    tree.mkdir()
    print(f"测量输出：{display_path(run)}", flush=True)
    env = isolated_env(run)
    phases: dict = {}
    report = {
        "format_version": 1, "preset": preset, "jobs": jobs,
        "build_directory": display_path(tree),
        "phases": phases,
        "method": {
            "cold": "Fresh Ninja tree, empty private caches, CCACHE_DISABLE=1, no compiler launcher; OS page caches not reset.",
            "environment": {key: value.removeprefix(str(ROOT) + "/") for key, value in env.items()},
            "wall": "perf_counter from before command spawn to wait4 return; log writes included.",
            "rss": "Linux /proc RSS sum over the benchmark command's dedicated session, including child processes in distinct process groups; 50ms samples may miss short peaks or processes that leave the session, and shared pages can be counted repeatedly.",
            "rss_sample_interval_seconds": SAMPLE_SECONDS,
            "wait4_rss": "Linux wait4 ru_maxrss for the command and accounted descendants, in bytes; not a sum.",
            "bytes": "Build tree only (excludes sibling logs and private caches); sum st_size and st_blocks*512 for regular files, by pathname, no symlinks.",
        },
    }

    def phase(name: str, argv: list[str]) -> None:
        phases[name] = measure(argv, env, run / f"{name}.log")
        if phases[name]["exit_code"] != 0:
            raise RuntimeError(f"{name} 退出 {phases[name]['exit_code']}；查看 {name}.log")

    configure = ["cmake", "--preset", preset, "-B", str(tree), "-DCMAKE_CXX_COMPILER_LAUNCHER="]
    if preset in {"full", "desktop-dev"}:
        configure.append(f"-DDIVISI_PYTHON_EXECUTABLE={sys.executable}")
    build = ["cmake", "--build", str(tree), "--parallel", str(jobs)]
    git_status = ["git", "status", "--porcelain=v1", "--untracked-files=normal"]
    try:
        report["machine"] = machine()
        head = capture(["git", "rev-parse", "HEAD"], env)
        status = capture(git_status, env)
        report["git"] = {"commit": head, "dirty": bool(status)}
        report["cmake_version"] = capture(["cmake", "--version"], env).splitlines()[0]
        report["ninja_version"] = capture(["ninja", "--version"], env)
        phase("configure", configure)
        cache = cache_values(tree)
        if (cache.get("CMAKE_BUILD_TYPE") != "Release" or cache.get("CMAKE_GENERATOR") != "Ninja"
                or cache.get("CMAKE_CXX_COMPILER_LAUNCHER")):
            raise RuntimeError("预设未生成无编译缓存启动器的 Ninja Release 构建")
        compiler = Path(cache["CMAKE_CXX_COMPILER"])
        if compiler.resolve().name in {"ccache", "sccache", "distcc", "icecc"}:
            raise RuntimeError("拒绝将编译缓存或分布式构建包装器作为编译器")
        report["compiler"] = {"driver": compiler.name, "resolved_driver": compiler.resolve().name,
                              "version": capture([str(compiler), "--version"], env).splitlines()[0]}
        if preset in {"full", "desktop-dev"}:
            if cache.get("DIVISI_PYTHON_EXECUTABLE") != sys.executable:
                raise RuntimeError("构建未使用当前虚拟环境的 Python 可执行文件")
            report["build_python"] = sys.executable
        defaults = [line.split()[1:] for line in (tree / "build.ninja").read_text(
            encoding="utf-8").splitlines() if line.startswith("default ")]
        if defaults != [["all"]]:
            raise RuntimeError("预期 Ninja 默认目标为 all")
        query = ["ninja", "-C", str(tree), "-t", "query", "all"]
        graph = capture(query, env)
        report["ninja_default"] = {"target": "all", "query_argv": query,
                                   "direct_inputs": [line.strip() for line in graph.splitlines()
                                                     if line.startswith("    ")]}
        phase("cold-build", build)
        before = ninja_outputs(tree)
        expected = {OBJECT.as_posix(), PRODUCT.as_posix()}
        if not expected <= before.keys() or not (tree / PRODUCT).is_file():
            raise RuntimeError("冷构建没有生成预期的 CLI 对象和可执行文件")
        report["cold_build_directory_bytes"] = directory_size(tree)
        phase("incremental-noop", build)
        if (ninja_outputs(tree) != before or
                b"ninja: no work to do." not in (run / "incremental-noop.log").read_bytes()):
            raise RuntimeError("Ninja 未确认空增量构建")
        report["rebuild_trigger"] = {"operation": "unlink", "object": OBJECT.as_posix(),
                                     "translation_unit": SOURCE.as_posix(), "link_target": PRODUCT.as_posix()}
        rebuild_object(tree)
        phase("incremental-single-tu", build)
        after = ninja_outputs(tree)
        changed = {name for name in before.keys() | after.keys() if before.get(name) != after.get(name)}
        report["single_tu_ninja_outputs"] = sorted(changed)
        if changed != expected or not all((tree / name).is_file() for name in expected):
            raise RuntimeError("增量构建未恰好重新编译一个对象并链接 CLI")
        report["final_build_directory_bytes"] = directory_size(tree)
        if head != capture(["git", "rev-parse", "HEAD"], env) or status != capture(git_status, env):
            raise RuntimeError("测量期间 Git HEAD 或工作树状态发生变化")
        report["ok"] = True
        return 0
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError, KeyboardInterrupt) as exc:
        report["ok"] = False
        report["error"] = (str(exc) or type(exc).__name__).replace(str(ROOT) + "/", "")
        print(f"测量未完成：{report['error']}", file=sys.stderr)
        return 130 if isinstance(exc, KeyboardInterrupt) else 1
    finally:
        (run / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n",
                                         encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description="隔离测量 Divisi Release 冷构建、空增量与单翻译单元增量。")
    parser.add_argument("--run", action="store_true", help="显式启动完整构建；默认不运行")
    parser.add_argument("--preset", choices=("headless", "desktop", "full", "desktop-dev"), default="full")
    parser.add_argument("-j", "--jobs", choices=(3, 4), type=int, default=3)
    args = parser.parse_args()
    if not args.run:
        parser.print_help()
        return 0
    if sys.platform != "linux" or sys.prefix == sys.base_prefix:
        parser.error("请在 Linux 下使用 Python 虚拟环境的解释器")
    return run_build(args.preset, args.jobs)


if __name__ == "__main__":
    raise SystemExit(main())
