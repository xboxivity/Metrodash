# Metrodash 1.2.1

A custom dashboard for the Xbox 360, written in C with the open-source [xsdk](https://github.com/xenosworks/xsdk)
toolchain (no Microsoft XDK).

**Download:** the ready-to-copy files and install steps are in the [latest release](../../releases/latest).

## Screenshots

![Games tab](screenshots/games.png)

![Apps tab](screenshots/apps.png)

![Settings tab](screenshots/settings.png)

## Features

- Games and apps library with cover art from XboxUnity (with a picker) or Xbox Live, or your own picture
- Video player (FFmpeg), file manager, torrent client with a web page, FTP server
- Game installers (ISO to Games on Demand, from folders, zip, 7z and RAR files) and title update installing
- A few minigames, themes and sounds
- Optional plugins: Bluetooth controllers and audio devices, exFAT drives

## Building

Linux or WSL (Debian). You need xsdk at `~/xsdk`, its GCC toolchain at `~/xsdk-gcc` and FFmpeg 8.1.3 built for the
console at `/root/ffmpeg-x360`.

1. `bash tools/setup_pkgs.sh`
2. Apply `src/plugins/xsdk-changes/xsdk.patch` to xsdk, then `bash tools/build_toolchain.sh`
3. Put `ffmpeg-8.1.3.tar.xz` in `/root/ffmpeg-dl/`, then `bash tools/build_ffmpeg.sh`
4. `bash tools/build.sh` makes `build/Metrodash.xex`; `bash tools/build_plugin.sh` makes `build/bluetooth.xex`
5. `bash tools/build_exfat.sh` makes `exfat.xex` in xsdk's `build/` folder

`docs/TECHNICAL.md` describes how it works. It was written during development, so some numbers and addresses in it are
out of date. Some scripts in `tests/` and `tools/` still expect folders from the development machine and need their
paths edited before they run.

The sound effects are in `assets/sounds/`; copy them to `sounds/` beside the dashboard. Without them it makes its own tones.

## Licence

The Metrodash code is under the [MIT licence](LICENSE). Third-party code and files, and the sound effects, are not covered
by it: see [THIRD_PARTY.md](THIRD_PARTY.md).
