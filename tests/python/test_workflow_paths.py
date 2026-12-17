from __future__ import annotations

import importlib.util
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

PATHS_FILE = Path(__file__).resolve().parents[1] / "workflow" / "paths.py"


def load_paths(overrides: dict[str, str]):
    names = ("DIVISI_BUILD_DIR", "DIVISI_TEST_OUTPUT_DIR",
             "DIVISI_WORKFLOW_BINARY", "DIVISI_WORKFLOW_CLI_BINARY")
    env = {key: value for key, value in overrides.items() if key in names}
    spec = importlib.util.spec_from_file_location("_workflow_paths_test", PATHS_FILE)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    with patch.dict(os.environ, env, clear=True):
        spec.loader.exec_module(module)
    return module


class WorkflowPathTests(unittest.TestCase):
    def test_defaults_use_desktop_dev_and_its_testing_directory(self) -> None:
        paths = load_paths({})
        root = PATHS_FILE.resolve().parents[2]
        build_dir = root / "build" / "desktop-dev"
        self.assertEqual(paths.BUILD_DIR, build_dir)
        self.assertEqual(paths.BINARY, build_dir / "divisi")
        self.assertEqual(paths.OUTPUT_DIR, build_dir / "Testing" / "divisi")
        self.assertEqual(paths.CLI, build_dir / "divisi-cli")

    def test_empty_overrides_use_defaults(self) -> None:
        paths = load_paths({
            "DIVISI_BUILD_DIR": "",
            "DIVISI_TEST_OUTPUT_DIR": "",
            "DIVISI_WORKFLOW_BINARY": "",
            "DIVISI_WORKFLOW_CLI_BINARY": "",
        })
        root = PATHS_FILE.resolve().parents[2]
        build_dir = root / "build" / "desktop-dev"
        self.assertEqual(paths.BUILD_DIR, build_dir)
        self.assertEqual(paths.BINARY, build_dir / "divisi")
        self.assertEqual(paths.OUTPUT_DIR, build_dir / "Testing" / "divisi")
        self.assertEqual(paths.CLI, build_dir / "divisi-cli")

    def test_default_paths_follow_build_directory_without_import_side_effects(self) -> None:
        with tempfile.TemporaryDirectory(prefix="divisi paths with spaces ") as temporary:
            build_dir = Path(temporary) / "external build"
            paths = load_paths({"DIVISI_BUILD_DIR": str(build_dir)})
            self.assertEqual(paths.BUILD_DIR, build_dir)
            self.assertEqual(paths.BINARY, build_dir / "divisi")
            self.assertEqual(paths.OUTPUT_DIR, build_dir / "Testing" / "divisi")
            self.assertFalse(paths.OUTPUT_DIR.exists())

    def test_binary_override_infers_default_build_and_output_directories(self) -> None:
        with tempfile.TemporaryDirectory(prefix="divisi binary with spaces ") as temporary:
            binary = Path(temporary) / "external build" / "divisi"
            paths = load_paths({"DIVISI_WORKFLOW_BINARY": str(binary)})
            self.assertEqual(paths.BINARY, binary)
            self.assertEqual(paths.BUILD_DIR, binary.parent)
            self.assertEqual(paths.OUTPUT_DIR, binary.parent / "Testing" / "divisi")
            self.assertEqual(paths.CLI, binary.parent / "divisi-cli")

    def test_relative_build_and_output_overrides_are_root_relative(self) -> None:
        paths = load_paths({
            "DIVISI_BUILD_DIR": "external build",
            "DIVISI_TEST_OUTPUT_DIR": "external artifacts",
        })
        root = PATHS_FILE.resolve().parents[2]
        self.assertEqual(paths.BUILD_DIR, root / "external build")
        self.assertEqual(paths.BINARY, root / "external build" / "divisi")
        self.assertEqual(paths.OUTPUT_DIR, root / "external artifacts")

    def test_explicit_output_and_cli_paths_take_precedence(self) -> None:
        with tempfile.TemporaryDirectory(prefix="divisi overrides with spaces ") as temporary:
            root = Path(temporary)
            build_dir = root / "configured build"
            output_dir = root / "external artifacts"
            binary = root / "custom" / "divisi"
            cli = root / "custom" / "divisi-cli"
            paths = load_paths({
                "DIVISI_BUILD_DIR": str(build_dir),
                "DIVISI_TEST_OUTPUT_DIR": str(output_dir),
                "DIVISI_WORKFLOW_BINARY": str(binary),
                "DIVISI_WORKFLOW_CLI_BINARY": str(cli),
            })
            self.assertEqual(paths.BUILD_DIR, build_dir)
            self.assertEqual(paths.BINARY, binary)
            self.assertEqual(paths.OUTPUT_DIR, output_dir)
            self.assertEqual(paths.CLI, cli)
            self.assertFalse(output_dir.exists())


if __name__ == "__main__":
    unittest.main()
