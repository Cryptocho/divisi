#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

if [[ $# -eq 2 ]]; then
    fixture="$1"
    client="$2"
    [[ -x "$fixture" ]] || { printf 'fixture is not executable: %s\n' "$fixture" >&2; exit 2; }
    [[ -x "$client" ]] || { printf 'client is not executable: %s\n' "$client" >&2; exit 2; }
elif [[ $# -eq 0 ]]; then
    build="$root/build/DebugBridge"
    mkdir -p "$build"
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

runtime="$(mktemp -d "${TMPDIR:-/tmp}/divisi-debug-XXXXXX")"
chmod 700 "$runtime"
socket="$runtime/bridge.sock"
trap 'rm -rf "$runtime"' EXIT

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
