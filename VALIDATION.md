# v0.3.2 Validation Report

## Checks completed in the build-preparation environment

- `mod.json` parsed successfully and required settings were checked by `tools/validate_release.py`.
- CMake project version, mod version, Windows GD target, overlay/automatic/best-run settings, FFmpeg process checks, capture declarations, and required source assets were cross-checked.
- `src/main.cpp` passed Clang C++23 syntax checking with `-Wall -Wextra -Wpedantic -Werror` against local mock Geode/Windows headers.
- `src/Encoder.cpp` passed Clang C++23 syntax checking with `-Wall -Wextra -Wpedantic -Werror` against local mock Windows headers.
- The FFmpeg raw RGBA `pipe:0` video encoding and separate raw-float audio mux commands were exercised locally with libx264/AAC. `ffprobe` confirmed both H.264 video and AAC audio streams in the resulting MP4.

## Checks not possible here

- No compile against the actual Windows Geode SDK was run in this environment.
- No Geometry Dash 2.2091 game session or Windows OpenGL/WGL driver was available.
- FMOD callback scheduling, overlay mouse interaction, death/reset/completion hooks, and best-run persistence/recovery need in-game testing.
- NVENC, AMF and QSV hardware encoders were not runtime-tested; they require compatible hardware, drivers and FFmpeg builds.

A successful GitHub Actions build confirms compilation on the runner. It does not by itself prove capture pixels, game audio, overlay input, automatic attempt boundaries, or best-run behavior on the player's PC.
