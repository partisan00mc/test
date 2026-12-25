# Record-able for Geometry Dash (Windows)

Windows port for Geometry Dash 2.2091 and Geode 6. The mod captures the game framebuffer using synchronous OpenGL readback and FMOD master audio, then uses the configured FFmpeg executable to encode and mux an MP4. Synchronous readback is used for compatibility with Windows OpenGL drivers that report PBO support but fail during PBO mapping.

## Features

- MP4 recording with game audio
- Output resolution: Source, 720p, 1080p, 1440p, or 2160p (4K), preserving aspect ratio
- Requested output FPS: 30, 60, 120, 240, 360, or 480 (capture rate remains limited by the game)
- FFmpeg encoder selection: x264, NVIDIA NVENC, AMD AMF, Intel QSV
- Configurable bitrate and recording folder
- F6 start/stop and F7 open recordings folder by default

## Build

Requires the Windows Geode SDK/toolchain for Geode 6. Set `GEODE_SDK` to the SDK path, then configure and build with CMake using the Geode-supported Windows toolchain. The resulting `.geode` is placed in the build output directory.

Select `ffmpeg.exe` in the mod settings before recording. Leave Recording folder empty to use the mod's default `recordings` directory, or enter an absolute/relative path.
