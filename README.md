# OBS Timelapse

An OBS Studio plugin that records a time-lapse of your canvas: it captures one frame every N seconds, then renders the frames into an `mp4` with ffmpeg.

## Features

- A **Timelapse** dock with interval (seconds), output FPS and output folder settings.
- Captures the OBS program output as `frame_000001.png`, `frame_000002.png`, ...
- If OBS is recording when you press **Start**, the frame folder is named after the OBS recording file; otherwise a timestamp is used.
- **Stop & Render** builds `<name>_timelapse.mp4` next to (outside) the frame folder, then deletes the frames and the folder. If rendering fails, the frames are kept.
- UI translated into: en-US, zh-TW, zh-CN, ja-JP, ko-KR, de-DE, fr-FR, es-ES, pt-BR, ru-RU. Non-English translations are unreviewed by native speakers.

## Install

1. Download the release zip and extract the `obs-timelapse` folder.
2. Close OBS, then copy the folder so the DLL ends up at:
   `%ProgramData%\obs-studio\plugins\obs-timelapse\bin\64bit\obs-timelapse.dll`
3. Start OBS and open **View > Docks > Timelapse**.

Tested on Windows with OBS Studio 33.0.1. macOS and Linux builds are untested.

## ffmpeg

ffmpeg is **not bundled**. On first use the plugin looks for it in this order:

1. A copy previously downloaded by the plugin (OBS plugin config folder).
2. The system `PATH`. On macOS the Homebrew locations (including the keg-only `ffmpeg-full`) are also checked.

If none is found, a dialog offers to download it:

- **Windows / Linux (x86_64, arm64):** downloads the GPL build from [BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds) (about 200 MB) and extracts it with the system `tar`. The download is not checksum-verified because the `latest` release is a moving target.
- **macOS:** install it yourself with `brew install ffmpeg-full`.

The video is encoded with `libx264` (`yuv420p`), so the ffmpeg build must include x264.

## Build

Requirements: Visual Studio 2026 (generator `Visual Studio 18 2026`), Windows SDK 10.0.26100, CMake 3.28+. Dependencies (OBS 33.0.1 sources, obs-deps, Qt6) are downloaded by CMake into `.deps`.

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64
cmake --install build_x64 --config RelWithDebInfo --prefix release
```

The plugin is staged in `release\obs-timelapse`. Dependency versions are pinned in `buildspec.json`.

## License

Copyright (C) 2026 FocalSalt

Licensed under the GNU General Public License, version 2 or (at your option) any later version. See [LICENSE](LICENSE) for the GPL-2.0 text.

ffmpeg is a separate program with its own license (the downloaded BtbN build is GPL); it is not part of this repository.
