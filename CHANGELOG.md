# Changelog

## v0.3.0
- Added a floating in-game REC/STOP button.
- Added optional automatic recording per level attempt.
- Added optional Keep My Best Runs, indexed by level ID and best progress percentage.
- Added FFmpeg auto-discovery so an empty settings path can still work when `ffmpeg.exe` is installed in a searched location or on PATH.
- Fixed the unsupported integer `one-of` setting declaration by making FPS a string selector with explicit options.
- Added fail-fast OpenGL capture handling, first-frame diagnostics, frame-count validation, and explicit MP4 stream mapping.
- Hardened Windows FFmpeg process launching and logging, including a valid NUL stdin handle for the mux process.
- Preserved resolution, encoder and custom output-folder options.
