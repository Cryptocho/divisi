#!/usr/bin/env bash
set -euo pipefail

if (($# == 0)); then
    echo "usage: $0 COMMAND [ARG ...]" >&2
    exit 2
fi

command -v pipewire >/dev/null || { echo "pipewire is required" >&2; exit 127; }
command -v pw-cli >/dev/null || { echo "pw-cli is required" >&2; exit 127; }

dbus_address_path() {
    local LC_ALL=C path=$1 encoded= byte escaped i
    for ((i=0; i<${#path}; ++i)); do
        byte=${path:i:1}
        case "$byte" in
            [a-zA-Z0-9_./-]) encoded+="$byte" ;;
            *) printf -v escaped '%%%02X' "'$byte"; encoded+="$escaped" ;;
        esac
    done
    printf '%s' "$encoded"
}

if [[ ${DIVISI_PRIVATE_BUS:-0} != 1 ]]; then
    command -v dbus-run-session >/dev/null || { echo "dbus-run-session is required" >&2; exit 127; }
    command -v wireplumber >/dev/null || { echo "wireplumber is required" >&2; exit 127; }
    private_parent=$(CDPATH= cd -- "${TMPDIR:-/tmp}" && pwd -P)
    tmp=$(mktemp -d "$private_parent/divisi-private-pw.XXXXXX")
    runtime="$tmp/runtime"
    home="$tmp/home"
    state_home="$tmp/state"
    config_home="$tmp/config"
    cache_home="$tmp/cache"
    data_home="$tmp/data"
    dbus_config="$tmp/dbus-session.conf"

    cleanup_private_root() {
        local status=$?
        trap - EXIT INT TERM
        local preserve=0 targets target
        if command -v findmnt >/dev/null 2>&1; then
            if targets=$(findmnt -rn -o TARGET 2>/dev/null) && [[ -n "$targets" ]]; then
                while IFS= read -r target; do
                    # findmnt --raw hex-escapes spaces, backslashes and other unsafe bytes.
                    printf -v target '%b' "$target"
                    case "$target" in
                        "$tmp"|"$tmp"/*) preserve=1; break ;;
                    esac
                done <<<"$targets"
            else
                preserve=1
            fi
        else
            preserve=1
        fi
        if ((preserve)); then
            printf 'preserving private PipeWire root; mount present or inspection unavailable: %s\n' \
                "$tmp" >&2
        elif ! rm -rf --one-file-system -- "$tmp"; then
            printf 'could not remove private PipeWire root: %s\n' "$tmp" >&2
        fi
        exit "$status"
    }
    trap cleanup_private_root EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM

    mkdir -m 700 "$runtime" "$home" "$state_home" "$config_home" "$cache_home" "$data_home"
    bus_path=$(dbus_address_path "$runtime/dbus-session.sock")
    # Deliberately omit service directories: host portals cannot be auto-activated.
    cat >"$dbus_config" <<EOF
<busconfig>
  <type>session</type>
  <listen>unix:path=$bus_path</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF
    unset PIPEWIRE_REMOTE PIPEWIRE_CORE PIPEWIRE_CONFIG_DIR PIPEWIRE_CONFIG_PREFIX \
        PIPEWIRE_CONFIG_NAME WIREPLUMBER_CONFIG_DIR \
        XDG_CONFIG_HOME XDG_STATE_HOME XDG_CACHE_HOME XDG_DATA_HOME || true
    export DIVISI_PRIVATE_ROOT="$tmp"
    export DIVISI_PRIVATE_BUS=1
    export HOME="$home"
    export XDG_RUNTIME_DIR="$runtime"
    export PIPEWIRE_RUNTIME_DIR="$runtime"
    export GTK_USE_PORTAL=0
    if dbus-run-session --config-file="$dbus_config" -- "$0" "$@"; then
        status=0
    else
        status=$?
    fi
    exit "$status"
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
        print "            node.group = \"divisi-test-clock\""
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
    local status=$?
    trap - EXIT INT TERM
    if [[ -n "${wireplumber_pid:-}" ]]; then
        kill "$wireplumber_pid" 2>/dev/null || true
        wait "$wireplumber_pid" 2>/dev/null || true
    fi
    if [[ -n "${server_pid:-}" ]]; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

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
