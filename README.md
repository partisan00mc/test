# Record-able for Windows — v0.3.2

Windows Geode mod for Geometry Dash 2.2091 / Geode 6.x.

## Features

- Manual recording with configurable hotkey (default F6).
- Floating in-game REC/STOP button.
- Optional automatic recording for every attempt; pending attempts retry while a previous clip is being finalized.
- Optional Keep My Best Runs, indexed by online level ID or a stable hash of a local level's name and data.
- Configurable recordings folder and folder hotkey (default F7).
- FFmpeg executable auto-discovery from the Geometry Dash folder, the mod save folder, `ffmpeg/bin`, and Windows `PATH`; explicit file selection is also supported.
- OpenGL capture reads the completed `GL_BACK` buffer before the native swap, restores the pixel-pack/read-buffer/framebuffer state it changes, and fails the clip rather than silently accepting a failed readback.
- A bounded video queue and lock-free FMOD callback-to-audio-writer ring keep file I/O off the real-time audio callback.
- FFmpeg process monitoring, write-stall timeout, per-recording log files, stream validation, and temporary-file muxing before publishing the final MP4.
- Output sizes: Source, 720p, 1080p, 1440p and 2160p. Requested FPS is capped to the measured game frame rate.
- Software H.264 (libx264) and hardware encoder selections (NVENC, AMF and QSV). Hardware selections use NV12 output; libx264 uses yuv420p.

## FFmpeg

The mod does not bundle FFmpeg. Install a Windows FFmpeg build and either:

1. select `ffmpeg.exe` in Record-able settings, or
2. put `ffmpeg.exe` in the Geometry Dash folder, the mod save folder, a local `ffmpeg/bin` folder, or a directory in Windows `PATH`.

Hardware encoders require a compatible FFmpeg build, GPU and driver. If a hardware encoder is not available, select `libx264`.

## Build

Set `GEODE_SDK` to your Geode SDK directory and run the Geode CLI build command, or use the included GitHub Actions workflow. The artifact is a Windows `.geode` mod.

## Verification status

This source revision was statically checked with Clang C++23 using local Windows/Geode API stubs, and its metadata/archive structure was validated. These checks are not a substitute for compiling against the actual Windows Geode SDK or running Geometry Dash 2.2091 on Windows. The following still require an in-game Windows test: WGL driver readback correctness, hardware encoder availability, FMOD callback lifecycle under load, overlay input behavior, automatic attempt boundaries, and best-run persistence across game restarts. A successful Actions build confirms compilation only.

## Capture details

Capture runs in the `CCEGLView::swapBuffers` hook before the original native swap and reads `GL_BACK`, which contains the completed frame on the game's double-buffered OpenGL context. It does not read `GL_FRONT` after swap. It also checks the viewport dimensions remain stable during a clip.
