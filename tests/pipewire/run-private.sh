#!/usr/bin/env bash
set -euo pipefail

if (($# == 0)); then
    echo "usage: $0 COMMAND [ARG ...]" >&2
    exit 2
fi

command -v pipewire >/dev/null || { echo "pipewire is required" >&2; exit 127; }
command -v pw-cli >/dev/null || { echo "pw-cli is required" >&2; exit 127; }

if [[ ${DIVISI_PRIVATE_BUS:-0} != 1 ]]; then
    command -v dbus-run-session >/dev/null || { echo "dbus-run-session is required" >&2; exit 127; }
    command -v wireplumber >/dev/null || { echo "wireplumber is required" >&2; exit 127; }
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/divisi-private-pw.XXXXXX")
    runtime="$tmp/runtime"
    home="$tmp/home"
    mkdir -m 700 "$runtime" "$home" "$tmp/state" "$tmp/config" "$tmp/cache" "$tmp/data"
    trap 'rm -rf -- "$tmp"' EXIT
    unset PIPEWIRE_REMOTE PIPEWIRE_CORE PIPEWIRE_CONFIG_DIR PIPEWIRE_CONFIG_PREFIX \
        PIPEWIRE_CONFIG_NAME WIREPLUMBER_CONFIG_DIR \
        XDG_CONFIG_HOME XDG_STATE_HOME XDG_CACHE_HOME XDG_DATA_HOME || true
    export DIVISI_PRIVATE_ROOT="$tmp"
    export DIVISI_PRIVATE_BUS=1
    export HOME="$home"
    export XDG_RUNTIME_DIR="$runtime"
    export PIPEWIRE_RUNTIME_DIR="$runtime"
    if dbus-run-session -- "$0" "$@"; then
        exit 0
    else
        exit $?
    fi
fi

tmp=${DIVISI_PRIVATE_ROOT:?missing private runtime root}
runtime="$tmp/runtime"
home="$tmp/home"
state_home="$tmp/state"
config_home="$tmp/config"
cache_home="$tmp/cache"
data_home="$tmp/data"
config="$tmp/pipewire.conf"
wireplumber_config="$tmp/wireplumber.conf"

# Reuse the installed no-udev minimal server config, but add only a software null
# sink. XDG_RUNTIME_DIR is private, so neither server nor clients can reach a
# user's PipeWire socket or physical audio graph.
sed -e 's/^    minimal.use-udev = true/    minimal.use-udev = false/' \
    -e 's/^    minimal.use-pulse = true/    minimal.use-pulse = false/' \
    -e 's/^    minimal.use-jack-tunnel = true/    minimal.use-jack-tunnel = false/' \
    -e 's/        condition = \[ { minimal.use-udev = false } \]/        condition = [ { minimal.use-udev = true } ]/' \
    /usr/share/pipewire/minimal.conf |
awk '
    /^context.objects = \[/ { in_objects = 1 }
    in_objects && /^\]/ {
        print "    { factory = adapter"
        print "        args = {"
        print "            factory.name = support.null-audio-sink"
        print "            node.name = divisi-test-sink"
        print "            node.description = \"Divisi private silent sink\""
        print "            media.class = \"Audio/Sink\""
        print "            audio.position = \"FL,FR\""
        print "            monitor.passthrough = true"
        print "            node.always-process = true"
        print "        }"
        print "    }"
        in_objects = 0
    }
    { print }
' > "$config"

sed 's/wants = \[ monitor.alsa, monitor.alsa-midi \]/wants = []/' \
    /usr/share/wireplumber/wireplumber.conf > "$wireplumber_config"

cleanup() {
    if [[ -n "${wireplumber_pid:-}" ]]; then
        kill "$wireplumber_pid" 2>/dev/null || true
        wait "$wireplumber_pid" 2>/dev/null || true
    fi
    if [[ -n "${server_pid:-}" ]]; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

# The outer wrapper gives D-Bus, PipeWire, WirePlumber and the command a private
# HOME/runtime; this clears any inherited remote/config redirect. Cwd/args stay intact.
unset PIPEWIRE_REMOTE PIPEWIRE_CORE PIPEWIRE_CONFIG_DIR PIPEWIRE_CONFIG_PREFIX \
    PIPEWIRE_CONFIG_NAME WIREPLUMBER_CONFIG_DIR \
    XDG_CONFIG_HOME XDG_STATE_HOME XDG_CACHE_HOME XDG_DATA_HOME || true
export HOME="$home"
export XDG_RUNTIME_DIR="$runtime"
export PIPEWIRE_RUNTIME_DIR="$runtime"
export PIPEWIRE_REMOTE=pipewire-0
export DIVISI_PRIVATE_PIPEWIRE=1

env XDG_STATE_HOME="$state_home" XDG_CONFIG_HOME="$config_home" \
    XDG_CACHE_HOME="$cache_home" XDG_DATA_HOME="$data_home" \
    pipewire -c "$config" >"$tmp/pipewire.log" 2>&1 &
server_pid=$!
ready=0
for _ in $(seq 1 100); do
    if pw-cli info 0 >/dev/null 2>&1; then
        ready=1
        break
    fi
    if ! kill -0 "$server_pid" 2>/dev/null; then
        break
    fi
    sleep 0.05
done
if ((ready == 0)); then
    cat "$tmp/pipewire.log" >&2
    echo "private PipeWire daemon failed to become ready" >&2
    exit 1
fi

# Wait for context.objects to publish the sink node.
ready=0
for _ in $(seq 1 100); do
    if pw-cli ls Node 2>/dev/null | grep -q 'divisi-test-sink'; then
        ready=1
        break
    fi
    sleep 0.05
done
if ((ready == 0)); then
    cat "$tmp/pipewire.log" >&2
    echo "private PipeWire null sink did not appear" >&2
    exit 1
fi


# WirePlumber supplies private-session link policy only; its ALSA monitor is
# disabled in the generated config so this harness does not probe host devices.
env XDG_STATE_HOME="$state_home" XDG_CONFIG_HOME="$config_home" \
    XDG_CACHE_HOME="$cache_home" XDG_DATA_HOME="$data_home" \
    wireplumber -c "$wireplumber_config" >"$tmp/wireplumber.log" 2>&1 &
wireplumber_pid=$!
ready=0
for _ in $(seq 1 100); do
    if pw-cli ls Client 2>/dev/null | grep 'application.name = "WirePlumber"' >/dev/null; then
        ready=1
        break
    fi
    if ! kill -0 "$wireplumber_pid" 2>/dev/null; then
        break
    fi
    sleep 0.05
done
if ((ready == 0)); then
    cat "$tmp/wireplumber.log" >&2
    echo "private WirePlumber session manager failed to become ready" >&2
    exit 1
fi
"$@"
