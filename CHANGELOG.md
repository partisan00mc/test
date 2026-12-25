# Changelog

## v0.2.0
- Added Source / 720p / 1080p / 1440p / 2160p output resolution choices.
- Added configurable recording output directory; relative paths resolve from the mod save directory.
- Expanded FPS choices to 30 / 60 / 120 / 240 / 360 / 480.
- Added rolling median game-frame-rate measurement and cap the requested output FPS to the measured game refresh rate to avoid excessive duplicate-frame output.
- Kept FFmpeg, x264, NVENC, AMF, QSV, bitrate, and F6/F7 controls.

## v0.2.2
- Replaced Windows asynchronous pixel-pack-buffer capture with synchronous CPU framebuffer readback to avoid driver/context combinations that yielded audio-only recordings.
- Added explicit video/audio stream mapping during the final FFmpeg mux; a missing video stream now fails visibly instead of silently creating an audio-only MP4.
- Added Geode log messages for capture mode, first successful frame, and OpenGL readback errors.
