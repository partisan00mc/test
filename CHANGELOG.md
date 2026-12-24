# Changelog

## v0.2.0
- Added Source / 720p / 1080p / 1440p / 2160p output resolution choices.
- Added configurable recording output directory; relative paths resolve from the mod save directory.
- Expanded FPS choices to 30 / 60 / 120 / 240 / 360 / 480.
- Added rolling median game-frame-rate measurement and cap the requested output FPS to the measured game refresh rate to avoid excessive duplicate-frame output.
- Kept FFmpeg, x264, NVENC, AMF, QSV, bitrate, and F6/F7 controls.
