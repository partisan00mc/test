# Changelog

## v0.3.2
- Corrected FMOD callback lifetime accounting so teardown waits for the full callback and retains the DSP object if callbacks do not quiesce.
- Serialized best-run finalization to prevent overlapping sessions from racing score/video updates.
- Added unique per-transaction best-run temporary and backup filenames; corrupted/missing best-video state no longer blocks a new best.
- Promotes a successfully encoded pending best-run clip to a regular recording if best-run indexing/storage fails.
- Allows a bounded number of previous FFmpeg sessions to finalize while the next automatic attempt starts.
- Keeps video/audio stream durations aligned: short render stalls are represented by duplicate frames; extreme stalls fail the clip instead of silently time-warping it.
- Handles WaitForSingleObject failures by terminating the FFmpeg process and reporting process launch failures to the session log.
- Limits framebuffer size and FMOD sample rate before allocating large buffers.
- Uses NV12 for hardware H.264 encoders and yuv420p for libx264.
- Uses collision-resistant recording filenames and validates that an existing best-run clip actually exists before trusting its saved score.
- Updated source documentation and capture description to match the actual pre-swap GL_BACK path.

## v0.3.1
- Added stronger OpenGL state preservation and first-frame capture diagnostics.
- Added temporary MP4 muxing and only publishes the final file after successful encoding/mux.

## v0.3.0
- Added a floating in-game REC/STOP button.
- Added optional automatic recording per level attempt.
- Added optional Keep My Best Runs, indexed by level ID and best progress percentage.
- Added FFmpeg auto-discovery and explicit settings for recording folder, resolution, FPS, and encoder.
- Added bounded frame/audio queues and per-session FFmpeg diagnostics.
