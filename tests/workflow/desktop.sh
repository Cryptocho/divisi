#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
binary="$root/build/desktop-dev/divisi"
manual="$root/build/workflow/manual"

if [[ ! -x "$binary" ]]; then
    printf 'integrated desktop binary is not executable: %s\n' "$binary" >&2
    exit 2
fi
command -v xvfb-run >/dev/null || { printf 'required command not found: xvfb-run\n' >&2; exit 2; }

screen="${DIVISI_WORKFLOW_XVFB_SCREEN:-2560x1440x24}"
if [[ ! "$screen" =~ ^[0-9]+x[0-9]+x(16|24|32)$ ]]; then
    printf 'invalid DIVISI_WORKFLOW_XVFB_SCREEN: %s (expected WIDTHxHEIGHTx16|24|32)\n' "$screen" >&2
    exit 2
fi
mkdir -p "$manual" "$manual/home" "$manual/xdg/config" "$manual/xdg/data" \
    "$manual/xdg/cache" "$manual/xdg/state" "$manual/gateway-runtime"
chmod 700 "$manual" "$manual/home" "$manual/xdg" "$manual/xdg/config" \
    "$manual/xdg/data" "$manual/xdg/cache" "$manual/xdg/state" \
    "$manual/gateway-runtime"

unset DISPLAY WAYLAND_DISPLAY XAUTHORITY QT_QUICK_BACKEND
unset DIVISI_PRIVATE_BUS DIVISI_PRIVATE_ROOT DIVISI_PRIVATE_PIPEWIRE
export QT_QPA_PLATFORM=xcb
export QT_SCALE_FACTOR=1
export QSG_RHI_BACKEND=opengl
export LIBGL_ALWAYS_SOFTWARE=1
export DIVISI_DEV_BRIDGE=1

if [[ -e "$manual/debug.sock" || -e "$manual/gateway-runtime/gateway.sock" ]]; then
    printf 'a manual desktop socket already exists; stop the prior session before relaunching\n' >&2
    exit 2
fi

printf 'Private desktop: %s\n' "$binary" >&2
printf 'Debug Bridge:   %s/debug.sock\n' "$manual" >&2
printf 'Gateway:        %s/gateway-runtime/gateway.sock\n' "$manual" >&2
printf 'Display:        isolated Xvfb (%s); private PipeWire null sink\n' "$screen" >&2
printf 'This process stays attached so Xvfb/PipeWire remain alive. Use workflowctl.py debug from another terminal.\n' >&2
cleanup_sockets() {
    for socket_path in "$manual/debug.sock" "$manual/gateway-runtime/gateway.sock"; do
        if [[ -S "$socket_path" && -O "$socket_path" ]]; then
            rm -f -- "$socket_path"
        fi
    done
}
trap cleanup_sockets EXIT

"$root/tests/pipewire/run-private.sh" \
    env "HOME=$manual/home" \
        "XDG_CONFIG_HOME=$manual/xdg/config" \
        "XDG_DATA_HOME=$manual/xdg/data" \
        "XDG_CACHE_HOME=$manual/xdg/cache" \
        "XDG_STATE_HOME=$manual/xdg/state" \
    xvfb-run -a -s "-screen 0 $screen" \
    "$binary" --demo --socket "$manual/gateway-runtime" \
    --debug-socket "$manual/debug.sock" "$@"
