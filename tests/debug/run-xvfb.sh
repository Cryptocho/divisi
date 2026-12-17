#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
runtime="$(mktemp -d /tmp/divisi-debug-XXXXXX)"
socket="$runtime/bridge.sock"
build_temp=""
cleanup_runtime() {
    if [[ "$runtime" == /tmp/divisi-debug-* && -d "$runtime" && ! -L "$runtime" && -O "$runtime" ]]; then
        rm -rf -- "$runtime"
    fi
    if [[ -n "${build_temp:-}" && -d "$build_temp" && ! -L "$build_temp" && -O "$build_temp" ]]; then
        rm -rf -- "$build_temp"
    fi
}
trap cleanup_runtime EXIT

if [[ $# -eq 2 ]]; then
    fixture="$1"
    client="$2"
    [[ -x "$fixture" ]] || { printf 'fixture is not executable: %s\n' "$fixture" >&2; exit 2; }
    [[ -x "$client" ]] || { printf 'client is not executable: %s\n' "$client" >&2; exit 2; }
elif [[ $# -eq 0 ]]; then
    if [[ -n "${DIVISI_TEST_OUTPUT_DIR:-}" ]]; then
        build_base="$DIVISI_TEST_OUTPUT_DIR"
    elif [[ -n "${DIVISI_BUILD_DIR:-}" ]]; then
        build_base="$DIVISI_BUILD_DIR/Testing/divisi"
    else
        build_base="$root/build/desktop-dev/Testing/divisi"
    fi
    case "$build_base" in
        "~") build_base="$HOME" ;;
        "~/"*) build_base="$HOME/${build_base:2}" ;;
        "~"*)
            printf 'unsupported ~user path in debug build directory: %s\n' "$build_base" >&2
            exit 2
            ;;
    esac
    if [[ "$build_base" != /* ]]; then build_base="$root/$build_base"; fi
    mkdir -p -- "$build_base"
    build_temp="$(mktemp -d "$build_base/debug-bridge-XXXXXX")"
    build="$build_temp"
    for command in pkg-config; do
        command -v "$command" >/dev/null || { printf 'required command not found: %s\n' "$command" >&2; exit 2; }
    done
    qt_pkgs=(Qt6Core Qt6Gui Qt6Quick Qt6Network Qt6Test)
    for package in "${qt_pkgs[@]}"; do
        pkg-config --exists "$package" || { printf 'required Qt package not found: %s\n' "$package" >&2; exit 2; }
    done
    cxx="${CXX:-c++}"
    "$cxx" -std=c++23 -fPIC -Wall -Wextra \
        "$root/tests/debug/bridge_fixture.cpp" \
        "$root/app/desktop/debug/debug_bridge.cpp" \
        $(pkg-config --cflags --libs "${qt_pkgs[@]}") \
        -o "$build/bridge_fixture"
    "$cxx" -std=c++23 -fPIC -Wall -Wextra \
        "$root/tests/debug/client.cpp" \
        $(pkg-config --cflags --libs Qt6Core Qt6Network) \
        -o "$build/debug_bridge_client"
    fixture="$build/bridge_fixture"
    client="$build/debug_bridge_client"
else
    printf 'usage: %s [FIXTURE CLIENT]\\n' "$0" >&2
    exit 2
fi

command -v xvfb-run >/dev/null || { printf 'required command not found: xvfb-run\n' >&2; exit 2; }

if (( ${#socket} >= 108 )); then
    printf 'private DebugBridge socket path exceeds Linux sockaddr_un limits: %s\n' "$socket" >&2
    exit 2
fi
xvfb-run -a env QT_QPA_PLATFORM=xcb QT_QUICK_BACKEND=software DIVISI_DEV_BRIDGE=1 \
    bash -eu -c '
        fixture="$1"
        client="$2"
        socket="$3"
        "$fixture" "$socket" &
        fixture_pid=$!
        cleanup() {
            kill "$fixture_pid" 2>/dev/null || true
            wait "$fixture_pid" 2>/dev/null || true
        }
        trap cleanup EXIT
        "$client" "$socket"
        wait "$fixture_pid"
        trap - EXIT
    ' _ "$fixture" "$client" "$socket"

:
