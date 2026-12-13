#!/usr/bin/env python3
"""Combine per-backend reports without hiding unavailable backends."""
from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any


def selected(report: dict[str, Any]) -> dict[str, Any]:
    timing = report.get("timing", {})
    system = report.get("system", {})
    screen = system.get("screen", {})
    geometry = screen.get("screen_geometry", {})
    api = report.get("actual_graphics_api")
    gpu_driver = system.get("vulkaninfo_summary") if api == "Vulkan" else report.get("opengl_device")
    return {
        "status": report.get("status"),
        "coverage_status": report.get("coverage_status"),
        "coverage_checks": report.get("coverage_checks"),
        "duration_target_seconds": report.get("measurement_window", {}).get("target_seconds"),
        "measurement_duration_seconds": report.get("measurement_window", {}).get("measured_seconds"),
        "duration_target_met": report.get("measurement_window", {}).get("target_met"),
        "requested_backend": report.get("requested_backend"),
        "actual_graphics_api": api,
        "backend_available": report.get("backend_available", False),
        "renderer_error": report.get("renderer_error"),
        "project_note_count": report.get("total_project_notes"),
        "gpu_driver": gpu_driver,
        "driver_selection": system.get("vulkan_driver_selection"),
        "screen": screen,
        "actual_resolution": {
            "width": geometry.get("width"),
            "height": geometry.get("height"),
            "device_pixel_ratio": screen.get("device_pixel_ratio"),
        },
        "vsync_requested_swap_interval": system.get("vsync_requested_swap_interval"),
        "frame_interval_ms": timing.get("frame_interval_ms"),
        "frame_p95_at_or_below_16_7_ms": report.get("performance_checks", {}).get(
            "frame_p95_at_or_below_16_7_ms"
        ),
        "performance_checks": report.get("performance_checks"),
        "gui_viewport_update_to_frame_swapped_ms": timing.get("gui_viewport_update_to_frame_swapped_ms"),
        "visible_notes": {
            "actual_min": timing.get("actual_visible_notes_min"),
            "actual_max": timing.get("actual_visible_notes_max"),
            "mismatch_frames": timing.get("visible_note_count_mismatch_frames"),
            "pixels_per_quarter_min": timing.get("pixels_per_quarter_min"),
            "pixels_per_quarter_max": timing.get("pixels_per_quarter_max"),
        },
    }


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {Path(sys.argv[0]).name} RUN_DIR")
    run_dir = Path(sys.argv[1])
    backends: dict[str, Any] = {}
    for name in ("opengl", "vulkan"):
        path = run_dir / name / "report.json"
        backends[name] = selected(json.loads(path.read_text(encoding="utf-8"))) if path.is_file() else {
            "status": "no_report",
            "backend_available": False,
            "report_path": str(path),
        }
    comparison = {
        "schema_version": 2,
        "status": (
            "both_backends_measured"
            if all(
                backends[name].get("backend_available") is True
                and backends[name].get("status") == "measurement_complete"
                for name in backends
            )
            else "partial_backend_coverage"
            if not all(backends[name].get("backend_available") is True for name in backends)
            else "measurement_incomplete"
        ),
        "comparison_basis": "same production PianoRollCanvas, deterministic note-count JSON, QHD Xvfb, software rendering requested",
        "backends": backends,
        "retention_policy": "OpenGL remains the default unless Vulkan is available and measured performance/latency justifies a change.",
    }
    destination = run_dir / "comparison.json"
    destination.write_text(json.dumps(comparison, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(destination)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
