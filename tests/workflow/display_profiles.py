#!/usr/bin/env python3
"""Exercise opt-in per-screen display profiles on a private QHD Xvfb screen.

This verifies the real QML switch, first-use inheritance, per-profile edits,
legacy global restoration, and persistence across restart. A single Xvfb screen
cannot validate moving a window between physical Wayland monitors.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "tests" / "workflow") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests" / "workflow"))
from paths import OUTPUT_DIR  # noqa: E402

sys.path.insert(0, str(ROOT / "tests" / "screen"))
import acceptance as screen  # noqa: E402

Desktop = screen.Desktop
require = screen.require
nearly_equal = screen.nearly_equal
OUT_ROOT = OUTPUT_DIR / "r2dp"


def menu_state(desktop: Desktop) -> dict:
    desktop.open_display_menu()
    per_screen = desktop.read("display.perScreen", ["checked"]).get("checked") is True
    percent = int(desktop.read("display.scale", ["value"]).get("value", "100"))
    compact = desktop.read("display.compact", ["checked"]).get("checked") is True
    comfortable = desktop.read("display.comfortable", ["checked"]).get("checked") is True
    return {"perScreen":per_screen, "percent":percent,
            "density":0 if compact else 2 if comfortable else 1}


def profile_key_from_settings(config_root: Path) -> tuple[str, str]:
    text = "\n".join(path.read_text(encoding="utf-8", errors="replace")
                     for path in config_root.rglob("*") if path.is_file())
    require("screenProfiles" in text, "bounded per-screen profile store was not persisted")
    keys = sorted(set(re.findall(r"(?<![0-9a-f])[0-9a-f]{32}(?![0-9a-f])", text)))
    require(len(keys) == 1, f"expected one opaque screen hash in private settings, got {keys}")
    return keys[0], text

def require_values(desktop: Desktop, percent: float, density: float, label: str) -> dict:
    state = desktop.display_state()
    require(nearly_equal(state["textScale"], percent / 100.0)
            and nearly_equal(state["densityScale"], density),
            f"{label}: expected text={percent}% density={density}, got {state}")
    return state


def run() -> dict:
    screen.prepare_output_root(OUT_ROOT)
    stamp = f"d{os.getpid():x}"
    out = OUT_ROOT / stamp
    out.mkdir(mode=0o700, parents=True, exist_ok=False)
    desktop = Desktop(out, "a", 2560, 1440, 1.0)
    result: dict = {"test": "tests/workflow/display_profiles.py", "screen": "isolated Xvfb 2560x1440"}
    try:
        desktop.start()
        initial = menu_state(desktop)
        require(initial.get("perScreen") is False, f"fresh settings unexpectedly enabled per-screen mode: {initial}")
        require(initial.get("percent") == 100 and initial.get("density") == 1,
                f"fresh settings changed the existing global defaults: {initial}")

        # Establish a recognizable global baseline before enabling profiles.
        desktop.set_scale(110)
        desktop.click("display.comfortable")
        require_values(desktop, 110, 1.18, "global baseline")
        desktop.click("display.perScreen")
        inherited = menu_state(desktop)
        require(inherited.get("perScreen") is True and inherited.get("percent") == 110
                and inherited.get("density") == 2,
                f"first screen profile did not inherit the last global settings: {inherited}")

        # Edits in profile mode must remain local to this screen.
        desktop.set_scale(125)
        desktop.click("display.compact")
        profile = menu_state(desktop)
        require(profile.get("perScreen") is True and profile.get("percent") == 125
                and profile.get("density") == 0,
                f"per-screen edits were not retained in the active profile: {profile}")
        require_values(desktop, 125, 0.84, "screen profile")

        # Turning the opt-in mode off immediately restores the untouched legacy global pair.
        desktop.click("display.perScreen")
        global_state = menu_state(desktop)
        require(global_state.get("perScreen") is False and global_state.get("percent") == 110
                and global_state.get("density") == 2,
                f"disabling per-screen mode did not restore global settings: {global_state}")
        require_values(desktop, 110, 1.18, "restored global settings")
        desktop.click("display.perScreen")
        reread = menu_state(desktop)
        require(reread.get("perScreen") is True and reread.get("percent") == 125
                and reread.get("density") == 0,
                f"re-enabling did not restore the screen profile: {reread}")
        bounds = desktop.bounds("display.perScreen")
        root = desktop.request("tree", maxDepth=1).get("tree", {}).get("bounds", {})
        rect = bounds.get("bounds", {})
        left, top = float(rect.get("x", 0)), float(rect.get("y", 0))
        right, bottom = left + float(rect.get("width", 0)), top + float(rect.get("height", 0))
        require(bounds.get("visible") is True and bounds.get("enabled") is True
                and rect.get("width", 0) > 0 and rect.get("height", 0) > 0
                and left >= float(root.get("x", 0)) - 1 and top >= float(root.get("y", 0)) - 1
                and right <= float(root.get("x", 0)) + float(root.get("width", 0)) + 1
                and bottom <= float(root.get("y", 0)) + float(root.get("height", 0)) + 1,
                f"new display option is clipped or unreachable on QHD: {bounds}, root={root}")
        controls = desktop.ensure_control_geometry()
        _, screenshot = desktop.screenshot(out / "display-menu-qhd.png")
        profile_key, config_text = profile_key_from_settings(desktop.xdg / "config")
        result["interactive"] = {
            "first_use_inherited_global": inherited,
            "profile_after_edits": profile,
            "disabled_restored_global": global_state,
            "enabled_restored_profile": reread,
            "control_bounds": bounds.get("bounds"),
            "qhd_menu_screenshot": screenshot,
            "existing_control_bounds": controls,
        }
        require(desktop.stop(orderly=True), "first app did not exit cleanly for persistence check")

        require(profile_key in config_text, "opaque screen profile key was not persisted in private settings")

        restarted = Desktop(out, "b", 2560, 1440, 1.0, private=desktop.private)
        try:
            restarted.start()
            restored = menu_state(restarted)
            require(restored.get("perScreen") is True and restored.get("percent") == 125
                    and restored.get("density") == 0,
                    f"per-screen preference did not survive restart: {restored}")
            restarted_key, _ = profile_key_from_settings(restarted.xdg / "config")
            require(restarted_key == profile_key,
                    f"same isolated screen did not resolve to its stored key: {profile_key} -> {restarted_key}")
            require_values(restarted, 125, 0.84, "restarted profile")
            restarted.click("display.perScreen")
            require_values(restarted, 110, 1.18, "global values after restart")
            result["restart"] = {"profile": restored, "global_after_disabling": menu_state(restarted)}
            result["physical_wayland_move"] = "not tested; reserve for user multi-monitor session"
        finally:
            restarted.stop(orderly=True)
        return result
    finally:
        desktop.stop()

def main() -> int:
    require(shutil.which("xvfb-run") is not None, "required executable not found: xvfb-run")
    result = run()
    result["status"] = "passed"
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
