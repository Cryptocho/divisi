#!/usr/bin/env bash

# Print the project-selected Python executable without falling back to system Python.
divisi_python_executable() {
    local root="${1:?repository root is required}"
    local python
    if [[ -n "${DIVISI_PYTHON_EXECUTABLE:-}" ]]; then
        python="$DIVISI_PYTHON_EXECUTABLE"
    elif [[ -n "${VIRTUAL_ENV:-}" ]]; then
        python="$VIRTUAL_ENV/bin/python"
    elif [[ -x "$root/.venv/bin/python" ]]; then
        python="$root/.venv/bin/python"
    else
        printf 'Python interpreter unavailable; set DIVISI_PYTHON_EXECUTABLE, activate a uv-managed virtualenv, or create the repository .venv\n' >&2
        return 2
    fi
    if [[ ! -x "$python" ]]; then
        printf 'configured virtualenv Python is not executable: %s\n' "$python" >&2
        return 2
    fi
    printf '%s\n' "$python"
}
