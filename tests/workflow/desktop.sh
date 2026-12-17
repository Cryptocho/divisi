#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
command -v realpath >/dev/null || { printf 'required command not found: realpath\n' >&2; exit 2; }
expand_user_path() {
    local value="$1" username entry home suffix
    case "$value" in
        "~") printf '%s\n' "$HOME" ;;
        "~/"*) printf '%s/%s\n' "$HOME" "${value:2}" ;;
        "~"*)
            username="${value#\~}"
            suffix=""
            if [[ "$username" == */* ]]; then
                suffix="/${username#*/}"
                username="${username%%/*}"
            fi
            command -v getent >/dev/null || {
                printf 'required command not found for ~user path: getent\n' >&2
                return 2
            }
            entry="$(getent passwd "$username")" || {
                printf 'cannot resolve home directory for ~%s\n' "$username" >&2
                return 2
            }
            IFS=: read -r _ _ _ _ _ home _ <<< "$entry"
            printf '%s%s\n' "$home" "$suffix"
            ;;
        *) printf '%s\n' "$value" ;;
    esac
}
rooted_absolute_path() {
    local value
    value="$(expand_user_path "$1")" || return
    if [[ "$value" != /* ]]; then value="$root/$value"; fi
    realpath -m -s -- "$value"
}
socket_path_too_long() {
    local LC_ALL=C path="$1"
    (( ${#path} >= 108 ))
}
short_manual_directory() {
    command -v sha256sum >/dev/null || {
        printf 'required command not found: sha256sum\n' >&2
        return 2
    }
    local digest
    digest="$(printf '%s\0%s' "$UID" "$1" | sha256sum)"
    digest="${digest%% *}"
    printf '/tmp/divisi-workflow-manual-%s-%s\n' "$UID" "${digest:0:24}"
}
if [[ -n "${DIVISI_BUILD_DIR:-}" ]]; then
    configured_build="$(rooted_absolute_path "$DIVISI_BUILD_DIR")"
elif [[ -n "${DIVISI_WORKFLOW_BINARY:-}" ]]; then
    binary_location="$(rooted_absolute_path "$DIVISI_WORKFLOW_BINARY")"
    if [[ -d "$binary_location" || ( ! -e "$binary_location" && "${binary_location##*/}" != "divisi" ) ]]; then
        configured_build="$binary_location"
    else
        configured_build="$(dirname -- "$binary_location")"
    fi
else
    configured_build="$root/build/desktop-dev"
fi
if [[ -n "${DIVISI_WORKFLOW_BINARY:-}" ]]; then
    configured_binary="$(rooted_absolute_path "$DIVISI_WORKFLOW_BINARY")"
    if [[ -d "$configured_binary" || ( ! -e "$configured_binary" && "${configured_binary##*/}" != "divisi" ) ]]; then
        configured_binary="$configured_binary/divisi"
    fi
else
    configured_binary="$configured_build/divisi"
fi
binary="$(realpath -e -- "$configured_binary" 2>/dev/null || true)"
runtime_override="${DIVISI_WORKFLOW_RUNTIME_DIR:-}"
if [[ -n "$runtime_override" ]]; then
    manual="$(rooted_absolute_path "$runtime_override")"
else
    if [[ -n "${DIVISI_TEST_OUTPUT_DIR:-}" ]]; then
        configured_output="$(rooted_absolute_path "$DIVISI_TEST_OUTPUT_DIR")"
    else
        configured_output="$configured_build/Testing/divisi"
    fi
    manual="$configured_output/manual"
    socket_debug="$manual/debug.sock"
    socket_gateway="$manual/gateway-runtime/gateway.sock"
    if socket_path_too_long "$socket_debug" || socket_path_too_long "$socket_gateway"; then
        manual="$(short_manual_directory "$manual")"
    fi
fi

launch_args=("$@")
use_demo=1
for arg in "${launch_args[@]}"; do
    if [[ "$arg" == "--project" || "$arg" == "-p" || "$arg" == --project=* ]]; then
        use_demo=0
        break
    fi
done
if (( use_demo )); then
    launch_args=(--demo "${launch_args[@]}")
fi

if [[ -z "$binary" || ! -x "$binary" ]]; then
    printf 'integrated desktop binary is not executable: %s\n' "${configured_binary:-$binary}" >&2
    exit 2
fi
command -v xvfb-run >/dev/null || { printf 'required command not found: xvfb-run\n' >&2; exit 2; }

screen="${DIVISI_WORKFLOW_XVFB_SCREEN:-2560x1440x24}"
if [[ ! "$screen" =~ ^[0-9]+x[0-9]+x(16|24|32)$ ]]; then
    printf 'invalid DIVISI_WORKFLOW_XVFB_SCREEN: %s (expected WIDTHxHEIGHTx16|24|32)\n' "$screen" >&2
    exit 2
fi
if [[ -n "$runtime_override" ]]; then
    if [[ -L "$manual" || ! -d "$manual" || ! -O "$manual" ||
          "$(stat -c '%a' -- "$manual")" != "700" ]]; then
        printf 'DIVISI_WORKFLOW_RUNTIME_DIR must be an existing owned mode-0700 real directory\n' >&2
        exit 2
    fi
else
    current="/"
    IFS='/' read -r -a components <<< "${manual#/}"
    for component in "${components[@]}"; do
        [[ -n "$component" ]] || continue
        current="${current%/}/$component"
        if [[ -L "$current" || ( -e "$current" && ! -d "$current" ) ]]; then
            printf 'refusing unsafe manual desktop path: %s\n' "$current" >&2
            exit 2
        fi
    done
    if [[ -e "$manual" ]]; then
        if [[ ! -O "$manual" || "$(stat -c '%a' -- "$manual")" != "700" ]]; then
            printf 'refusing unsafe manual desktop directory (must be owned and mode 700): %s\n' "$manual" >&2
            exit 2
        fi
    else
        mkdir -p -- "$manual"
        chmod 700 -- "$manual"
    fi
fi

if socket_path_too_long "$manual/debug.sock" ||
   socket_path_too_long "$manual/gateway-runtime/gateway.sock"; then
    printf 'manual runtime path is too long for Linux Unix sockets: %s; set DIVISI_WORKFLOW_RUNTIME_DIR to a short mode-700 directory\n' "$manual" >&2
    exit 2
fi

safe_private_directory() {
    local path="$1"
    if [[ -L "$path" ]]; then
        printf 'refusing symlink in private desktop runtime: %s\n' "$path" >&2
        exit 2
    fi
    if [[ -e "$path" ]]; then
        if [[ ! -d "$path" || ! -O "$path" ]]; then
            printf 'refusing unsafe private desktop directory: %s\n' "$path" >&2
            exit 2
        fi
    else
        mkdir -- "$path"
        chmod 700 -- "$path"
    fi
}
for path in "$manual/home" "$manual/xdg" "$manual/xdg/config" "$manual/xdg/data" \
            "$manual/xdg/cache" "$manual/xdg/state" "$manual/gateway-runtime"; do
    safe_private_directory "$path"
done

unset DISPLAY WAYLAND_DISPLAY XAUTHORITY QT_QUICK_BACKEND
unset GIT_PAT
unset DIVISI_PRIVATE_BUS DIVISI_PRIVATE_ROOT DIVISI_PRIVATE_PIPEWIRE
export QT_QPA_PLATFORM=xcb
export QT_SCALE_FACTOR="${DIVISI_WORKFLOW_QT_SCALE_FACTOR:-1}"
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
    "$binary" --socket "$manual/gateway-runtime" \
        --debug-socket "$manual/debug.sock" "${launch_args[@]}"
