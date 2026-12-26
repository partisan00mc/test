#!/usr/bin/env python3
"""Dependency-free preflight checks for the Record-able Windows release."""
from __future__ import annotations

import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
errors: list[str] = []

def require(condition: bool, message: str) -> None:
    if not condition:
        errors.append(message)

try:
    metadata = json.loads((ROOT / "mod.json").read_text(encoding="utf-8"))
except Exception as exc:
    print(f"FAIL: cannot parse mod.json: {exc}")
    raise SystemExit(1)

version = metadata.get("version")
require(version == "v0.3.2", f"mod.json version must be v0.3.2, got {version!r}")
require(metadata.get("gd", {}).get("win") == "2.2091", "mod.json must target Geometry Dash Windows 2.2091")
require(metadata.get("geode") == "6.0.0", "mod.json Geode compatibility should remain 6.0.0+")

settings = metadata.get("settings", {})
for key in ("ffmpeg-path", "encoder", "fps", "bitrate", "record-key", "folder-key",
            "recording-folder", "resolution", "show-overlay", "auto-record", "keep-best-runs"):
    require(key in settings, f"missing required setting: {key}")
for key in ("encoder", "fps", "resolution"):
    setting = settings.get(key, {})
    require(setting.get("type") == "string", f"{key} selector must use string setting type")
    require(isinstance(setting.get("one-of"), list) and setting["one-of"],
            f"{key} must declare a non-empty one-of list")

cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
readme = (ROOT / "README.md").read_text(encoding="utf-8")
main = (ROOT / "src" / "main.cpp").read_text(encoding="utf-8")
encoder_cpp = (ROOT / "src" / "Encoder.cpp").read_text(encoding="utf-8")
encoder_hpp = (ROOT / "src" / "Encoder.hpp").read_text(encoding="utf-8")
workflow = (ROOT / ".github" / "workflows" / "build.yml").read_text(encoding="utf-8")

require(re.search(r"project\(RecordAble VERSION 0\.3\.2\)", cmake) is not None,
        "CMake project version must match v0.3.2")
require("v0.3.2" in readme, "README must document v0.3.2")
require((ROOT / "logo.png").is_file(), "logo.png asset is missing")
require("GL_BACK" in main and "glReadPixels" in main, "OpenGL GL_BACK frame capture is missing")
require("audioCallbacksInFlight" in main and "audioTargetEncoder" in main,
        "FMOD callback lifetime gate is missing")
require("bestRunFileMutex" in main and "updateBestRunFiles" in main,
        "serialized best-run persistence is missing")
require('"auto-record"' in main and '"keep-best-runs"' in main and '"show-overlay"' in main,
        "overlay/automatic/best-run settings are not wired into the main implementation")
require("MaxQueuedFrames" in encoder_hpp and "m_audioRing" in encoder_hpp,
        "bounded video and audio queues are missing")
require("waitAndClose" in encoder_cpp and "MoveFileExW" in encoder_cpp,
        "FFmpeg process monitoring / final atomic publish is missing")
require("nv12" in encoder_cpp and "yuv420p" in encoder_cpp,
        "hardware/software output pixel formats are not selected")
require("geode-sdk/build-geode-mod@main" in workflow,
        "GitHub Actions Geode build action is missing")

if errors:
    for error in errors:
        print(f"FAIL: {error}")
    raise SystemExit(1)

print(f"PASS: Record-able {version} release metadata and source invariants")
