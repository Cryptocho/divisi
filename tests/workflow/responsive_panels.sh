#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
binary="${DIVISI_WORKFLOW_BINARY:-$root/build/desktop-dev/divisi}"
python="$root/.venv/bin/python"

if [[ -d "$binary" ]]; then binary="$binary/divisi"; fi
[[ -x "$binary" ]] || { printf 'integrated desktop binary is not executable: %s\n' "$binary" >&2; exit 2; }
[[ -x "$python" ]] || { printf 'project virtualenv Python is not executable: %s\n' "$python" >&2; exit 2; }
command -v xvfb-run >/dev/null || { printf 'required command not found: xvfb-run\n' >&2; exit 2; }

for screen in 1280x800x24 2560x1440x24; do
    printf 'Responsive desktop check: isolated Xvfb %s\n' "$screen" >&2
    DIVISI_WORKFLOW_BINARY="$binary" \
    DIVISI_WORKFLOW_XVFB_SCREEN="$screen" \
    DIVISI_WORKFLOW_RESPONSIVE_ONLY=1 \
        "$python" "$root/tests/workflow/acceptance.py"
done
