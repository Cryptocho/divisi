#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
source "$root/tests/workflow/python.sh"
python="$(divisi_python_executable "$root")"
command -v xvfb-run >/dev/null || { printf 'required command not found: xvfb-run\n' >&2; exit 2; }

for screen in 1280x800x24 2560x1440x24; do
    printf 'Responsive desktop check: isolated Xvfb %s\n' "$screen" >&2
    DIVISI_WORKFLOW_XVFB_SCREEN="$screen" \
    DIVISI_WORKFLOW_RESPONSIVE_ONLY=1 \
        "$python" "$root/tests/workflow/acceptance.py"
done
