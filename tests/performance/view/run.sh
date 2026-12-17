#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
source_dir="$root/tests/performance/view"
stamp="$(date -u +%Y%m%dT%H%M%SZ)-$$"

source "$root/tests/workflow/python.sh"
python="$(divisi_python_executable "$root")" || exit $?
if ! paths="$("$python" -B -c \
    'import sys; sys.path.insert(0, sys.argv[1]); from workflow.paths import BUILD_DIR, OUTPUT_DIR; print(BUILD_DIR); print(OUTPUT_DIR)' \
    "$root/tests")"; then
    printf 'could not resolve configured build/output paths with %s\n' "$python" >&2
    exit 2
fi
mapfile -t paths <<<"$paths"
if ((${#paths[@]} != 2)); then
    printf 'shared path helper returned invalid build/output paths\n' >&2
    exit 2
fi
configured_build_dir="${paths[0]}"
test_output_dir="${paths[1]}"

if [[ -n ${DIVISI_VIEW_BUILD_DIR:-} ]]; then
    build_dir="$DIVISI_VIEW_BUILD_DIR"
elif [[ -n ${DIVISI_BUILD_DIR:-} || ( -z ${DIVISI_TEST_OUTPUT_DIR:-} && -n ${DIVISI_WORKFLOW_BINARY:-} ) ]]; then
    build_dir="$configured_build_dir/performance/view"
else
    build_dir="$test_output_dir/performance/view/build"
fi

if [[ -n ${DIVISI_VIEW_OUTPUT_DIR:-} ]]; then
    run_dir="$DIVISI_VIEW_OUTPUT_DIR"
else
    run_dir="$test_output_dir/performance/view/runs/$stamp"
fi

notes="${DIVISI_VIEW_NOTES:-100000}"
duration="${DIVISI_VIEW_DURATION:-60}"
runtime_roots=()
lavapipe_icd="/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"
vulkan_driver_origin="system_default"
vulkan_selected_driver_files="<unset>"
if [[ ${VK_DRIVER_FILES+x} || ${VK_ICD_FILENAMES+x} || ${VK_ADD_DRIVER_FILES+x} ]]; then
    vulkan_driver_origin="explicit_user_vk_environment"
    if [[ ${VK_DRIVER_FILES+x} ]]; then
        vulkan_selected_driver_files="$VK_DRIVER_FILES"
    elif [[ ${VK_ICD_FILENAMES+x} ]]; then
        vulkan_selected_driver_files="$VK_ICD_FILENAMES"
    elif [[ ${VK_ADD_DRIVER_FILES+x} ]]; then
        vulkan_selected_driver_files="$VK_ADD_DRIVER_FILES"
    fi
elif [[ -f "$lavapipe_icd" ]]; then
    vulkan_driver_origin="auto_lavapipe_icd"
    vulkan_selected_driver_files="$lavapipe_icd"
fi

command -v cmake >/dev/null || { echo 'cmake is required' >&2; exit 2; }
command -v xvfb-run >/dev/null || { echo 'xvfb-run is required' >&2; exit 2; }
if [[ -e "$run_dir" || -L "$run_dir" ]]; then
    echo "refusing to reuse existing benchmark run directory: $run_dir" >&2
    exit 2
fi
mkdir -p "$(dirname "$run_dir")"
mkdir -m 700 "$run_dir"
run_dir="$(realpath -e -- "$run_dir")"

safe_cleanup_private() {
    local private="$1"
    if [[ ! -e "$private" && ! -L "$private" ]]; then
        return 0
    fi
    if [[ -L "$private" || ! -d "$private" ]]; then
        echo "preserving private tree; directory identity is uncertain: $private" >&2
        return 0
    fi
    local canonical
    if ! canonical="$(realpath -e -- "$private")"; then
        echo "preserving private tree; canonical path is unavailable: $private" >&2
        return 0
    fi
    if [[ "$canonical" != "$private" ]]; then
        echo "preserving private tree; canonical path differs: $private -> $canonical" >&2
        return 0
    fi
    if ! command -v findmnt >/dev/null 2>&1; then
        echo "preserving private tree; findmnt unavailable: $private" >&2
        return 0
    fi
    local mount_targets target
    if ! mount_targets="$(findmnt --raw --noheadings --output TARGET)" || [[ -z "$mount_targets" ]]; then
        echo "preserving private tree; mount table could not be checked: $private" >&2
        return 0
    fi
    while IFS= read -r target; do
        # findmnt --raw hex-escapes spaces, backslashes and other unsafe bytes.
        printf -v target '%b' "$target"
        case "$target" in
            "$canonical"|"$canonical"/*)
                echo "preserving private tree; mountpoint found inside: $private" >&2
                return 0
                ;;
        esac
    done <<<"$mount_targets"
    rm -rf --one-file-system -- "$canonical"
}

cleanup_runtime_roots() {
    local status=$? runtime
    trap - EXIT INT TERM
    for runtime in "${runtime_roots[@]}"; do
        safe_cleanup_private "$runtime" || true
    done
    exit "$status"
}
trap cleanup_runtime_roots EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# This is an explicit P2b-only target. It is never part of a default/full build.
cmake -S "$source_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build_dir" --target divisi_view_bench --parallel "${DIVISI_VIEW_BUILD_JOBS:-2}"
binary="$build_dir/divisi_view_bench"

for backend in opengl vulkan; do
    output="$run_dir/$backend"
    private="$output/private"
    runtime_root="$(mktemp -d /tmp/divisi-view-runtime.XXXXXX)"
    runtime_roots+=("$runtime_root")
    runtime_dir="$runtime_root/runtime"
    mkdir -p "$output" "$private/home" "$private/xdg/config" "$private/xdg/data" \
        "$private/xdg/cache" "$private/xdg/state"
    mkdir -m 700 "$runtime_dir"
    chmod 700 "$private" "$private/home" "$private/xdg" "$private/xdg/config" \
        "$private/xdg/data" "$private/xdg/cache" "$private/xdg/state"
    result="$output/report.json"
    project="$output/project-${notes}.json"
    log="$output/desktop.log"
    backend_vk_env=()
    if [[ "$backend" == vulkan ]]; then
        backend_vk_env+=("DIVISI_VIEW_VK_DRIVER_ORIGIN=$vulkan_driver_origin")
        backend_vk_env+=("DIVISI_VIEW_VK_SELECTED_DRIVER_FILES=$vulkan_selected_driver_files")
        if [[ ${VK_DRIVER_FILES+x} ]]; then
            backend_vk_env+=("VK_DRIVER_FILES=$VK_DRIVER_FILES")
        elif [[ "$vulkan_driver_origin" == auto_lavapipe_icd ]]; then
            backend_vk_env+=("VK_DRIVER_FILES=$lavapipe_icd")
        fi
        if [[ ${VK_ICD_FILENAMES+x} ]]; then
            backend_vk_env+=("VK_ICD_FILENAMES=$VK_ICD_FILENAMES")
        fi
        if [[ ${VK_ADD_DRIVER_FILES+x} ]]; then
            backend_vk_env+=("VK_ADD_DRIVER_FILES=$VK_ADD_DRIVER_FILES")
        fi
    else
        backend_vk_env+=("DIVISI_VIEW_VK_DRIVER_ORIGIN=not_applicable")
        backend_vk_env+=("DIVISI_VIEW_VK_SELECTED_DRIVER_FILES=<not_applicable>")
    fi


    set +e
    TMPDIR=/tmp xvfb-run -a -s '-screen 0 2560x1440x24' env \
        -u QT_QUICK_BACKEND \
        -u WAYLAND_DISPLAY \
        DBUS_SESSION_BUS_ADDRESS="unix:path=$runtime_dir/session-bus-not-running" \
        HOME="$private/home" \
        XDG_CONFIG_HOME="$private/xdg/config" \
        XDG_DATA_HOME="$private/xdg/data" \
        XDG_CACHE_HOME="$private/xdg/cache" \
        XDG_STATE_HOME="$private/xdg/state" \
        QT_QPA_PLATFORM=xcb \
        XDG_RUNTIME_DIR="$runtime_dir" \
        QSG_RHI_BACKEND="$backend" \
        "${backend_vk_env[@]}" \
        LIBGL_ALWAYS_SOFTWARE=1 \
        QT_SCALE_FACTOR=1 \
        "$binary" --duration-seconds "$duration" --note-count "$notes" \
        --result-json "$result" --project-json "$project" >"$log" 2>&1
    status=$?
    set -e
    cleanup_status=0
    safe_cleanup_private "$private" || cleanup_status=$?
    safe_cleanup_private "$runtime_root" || cleanup_status=$?
    printf '%s backend exit=%s report=%s log=%s\n' "$backend" "$status" "$result" "$log"

    unavailable_vulkan=false
    if [[ "$backend" == vulkan && -f "$result" ]] && \
       grep -Eq '"status"[[:space:]]*:[[:space:]]*"(backend_unavailable|renderer_unavailable)"' "$result"; then
        unavailable_vulkan=true
    fi
    if [[ "$status" -ne 0 && "$unavailable_vulkan" != true ]]; then
        echo "$backend benchmark failed; inspect $result and $log" >&2
        exit "$status"
    fi
    if [[ "$cleanup_status" -ne 0 ]]; then
        echo "private runtime cleanup failed for $private" >&2
        exit "$cleanup_status"
    fi
    if [[ "$unavailable_vulkan" == true ]]; then
        echo 'Vulkan unavailable in this Xvfb/Qt environment; OpenGL report retained.'
        continue
    fi
done
"$python" -B "$source_dir/compare.py" "$run_dir"

printf 'View benchmark artifacts: %s\n' "$run_dir"
