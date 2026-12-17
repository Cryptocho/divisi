"""Shared build and artifact paths for workflow scripts."""
from __future__ import annotations

import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _absolute_path(value: str | Path) -> Path:
    path = Path(value).expanduser()
    if not path.is_absolute():
        path = ROOT / path
    return Path(os.path.abspath(path))


_binary_override = os.environ.get("DIVISI_WORKFLOW_BINARY")
if _binary_override:
    _binary = _absolute_path(_binary_override)
    if _binary.is_dir() or (not _binary.is_file() and _binary.name != "divisi"):
        _binary /= "divisi"
else:
    _binary = None

_build_override = os.environ.get("DIVISI_BUILD_DIR")
if _build_override:
    BUILD_DIR = _absolute_path(_build_override)
elif _binary is not None:
    BUILD_DIR = _binary.parent
else:
    BUILD_DIR = _absolute_path(ROOT / "build" / "desktop-dev")

_default_output = BUILD_DIR / "Testing" / "divisi"
_output_override = os.environ.get("DIVISI_TEST_OUTPUT_DIR")
OUTPUT_DIR = _absolute_path(_output_override or _default_output)

if _binary is None:
    _binary = BUILD_DIR / "divisi"
BINARY = _binary.resolve()

_cli_override = os.environ.get("DIVISI_WORKFLOW_CLI_BINARY")
CLI = (_absolute_path(_cli_override) if _cli_override
       else BINARY.with_name("divisi-cli")).resolve()
