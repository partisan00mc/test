# Record-able for Windows — v0.3.0

Windows Geode mod for Geometry Dash 2.2091 / Geode 6.x.

## Features in this source revision

- Manual recording with the configurable record key (default F6).
- Configurable recordings folder and folder hotkey (default F7).
- FFmpeg executable auto-discovery from the Geometry Dash folder, the mod save folder, common local `ffmpeg/bin` folders, and `PATH`; an explicit FFmpeg file setting is also supported.
- Synchronous OpenGL frame capture with error checks. If frame capture fails, the recording is stopped rather than silently producing an audio-only MP4.
- FMOD game audio capture and FFmpeg MP4 muxing with explicit video/audio stream mapping.
- Output sizes: Source, 720p, 1080p, 1440p and 2160p; requested FPS options 30–480 are capped to measured game FPS.
- Floating clickable REC/STOP button in gameplay.
- Optional automatic recording on level entry, stopped on death, level completion, or leaving the level.
- Optional Keep My Best Runs: retains only clips that beat the previous best percentage for a level in `recordings/best-runs/`.

## FFmpeg

The mod does not bundle FFmpeg. Install a Windows FFmpeg build and either:

1. select `ffmpeg.exe` in Record-able settings, or
2. put `ffmpeg.exe` in the Geometry Dash folder, the mod save folder, a local `ffmpeg/bin` folder, or a directory in your Windows `PATH`.

For H.264, `libx264` is the software encoder. NVENC, AMF and QSV require the corresponding FFmpeg build and compatible hardware drivers.

## Build

Set `GEODE_SDK` to your Geode SDK directory and run the Geode CLI build command, or use the included GitHub Actions workflow. The artifact is a Windows `.geode` mod.

## Notes

The source project has not been compiled or runtime-tested on a Windows machine in this environment. A successful GitHub Actions build confirms compilation only; test recording, overlay interaction, auto recording and best-run replacement in Geometry Dash 2.2091 before relying on it.
