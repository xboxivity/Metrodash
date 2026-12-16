# Metrodash — Technical Documentation

A custom Xbox 360 dashboard written in C on the open-source **xsdk** toolchain. It replaces the stock dashboard (through PeerPressure's `DashboardPath`), lists installed games with covers and art, launches them, and includes a file explorer, a torrent client, a game installer, a Bluetooth plugin front-end, a few minigames and a hardware-accelerated video player ("Videos").

Audience: developers continuing the project. Everything here was derived from the source in `src/`; where something is unverified on real hardware it is marked **(PC-tested only)**.

---

## 1. Repository layout

```
Metrodash-source/
  README.md
  docs/TECHNICAL.md           this file
  build/Metrodash.xex         a verified build (SHA-256 A29B6068…258C60), same as what was uploaded;
                              from the source before the loading-speed changes
  build/Metrodash-optimized.xex  the current source built (SHA-256 141CE780…5DE2BD) (PC-tested only)
  src/
    dash/                     the dashboard program (one translation unit set, built with the player)
      main.c                  ~8,500 lines: startup, frame loop, tabs, games, launching, settings, installer UI, minigames
      apps_ui.h               file explorer, torrent screens, web/FTP screens (included by main.c)
      media_ui.h              the Videos app screen (included by main.c)
      video_ui.h              player overlay: bar, menus, subtitle/track UI, input (included by main.c)
      video.c / video.h       glue between the player library and the dashboard
      font.c/.h, *.vert/.frag text + quad shaders, stb_truetype atlas, Cyrillic
      icons_data.c/.h         generated icon atlas data (from assets/svg via tools/make_icons.py)
      sfx.c/.h                menu sounds (WAV from game:/sounds)
      torrent.c/.h, tweb.c/.h BitTorrent client and its web interface
      ftp.c/.h                the FTP server (port 21)
      fileops.c/.h, fsx.c/.h  copy/move/delete helpers; exFAT/FATX/NTFS-ish filesystem helpers
      iso2god.c/.h, zipiso.c/.h, god_template.h   disc image → Games on Demand conversion; ISO inside zip
      stub.c                  the launcher: a small title of its own that starts a Content game (§6)
      stub_data.c             embeds the built stub.xex in the dashboard
      launch_request.h        what the dashboard hands the launcher
      xexpatch.h              patches a game's title ID into the launcher xex (the launch "stubs")
      qr.c/.h                 QR code generator (used for the web interface address)
      stb_image.h, stb_impl.c, zlib/   third-party
    player/                   the video player library (FFmpeg based) + standalone test player main.c
      player.c/.h  subs.c/.h  screen.vert yuv.frag
    plugins/bluetooth_module.c   the Bluetooth plugin (bluetooth.xex)
    plugins/                     also exfat/, bluetooth-audio-experimental/, xsdk-changes/ (see plugins/README.md)
  tools/                      build scripts (see §2)
  tests/                      PC test harnesses (see §13)
  assets/                     fonts, SVG and PNG icon sources, menu sounds (sounds/, originals in sounds-original/), names.txt
  docs/mockups/               design mockups
```

`main.c` is intentionally one big file with `// ---- section` banners (`grep -n "^// ----" src/dash/main.c` gives the table of contents). The three `*_ui.h` files are headers that are *included once* and contain `static` code; they are not separate compilation units.

## 2. Setting up the build machine

Everything builds inside **WSL (Debian) as root**.

1. **`.wslconfig`** — on this PC WSL must be limited to **2 GB** of memory (`%UserProfile%\.wslconfig`: `[wsl2]` / `memory=2GB`), otherwise builds starve the machine.
2. `bash tools/setup_pkgs.sh` — apt packages (cmake, ninja, build-essential, python3, python3-fonttools, …).
3. `bash tools/build_toolchain.sh` — builds the xsdk GCC 15.3 cross toolchain into `~/xsdk-gcc`. xsdk itself lives in `~/xsdk` (`cmake/xsdk.cmake` is the toolchain file).
4. `bash tools/build_ffmpeg.sh` — cross-builds **FFmpeg 8.1.3** for the console to `/root/ffmpeg-x360`. Uses the `tools/ffmpeg_xenon/` patches (360-specific H.264 routines; no AltiVec).
5. `bash tools/build.sh` — builds the dashboard+player together and writes `build/Metrodash.xex`. Environment overrides: `XSDK`, `TOOLCHAIN`, `FFMPEG`, `WORK` (default `~/metrodash-build`).
   * `bash tools/build_plugin.sh` builds the Bluetooth plugin to `build/bluetooth.xex`, applying `src/plugins/xsdk-changes/xsdk.patch` to xsdk first if needed. On a new machine apply that patch **before** step 3, as it also changes the compiler patch.
   * `build_dash.sh`, `build_exfat.sh` (exFAT driver), `zip_build.sh`, `make_icons.sh/.py` are the older/auxiliary scripts.
   * CMake builds the launcher (`stub`) first, then `dash`, which embeds `stub.xex`; a change to `stub.c` re-embeds it.
   * Output is ~10.58 MB. The reproducibility check: `sha256sum build/Metrodash.xex` should be `141CE7804583D44AA6A8C87674F22AD6482C00F3F6C2284ECE2E66A3A65DE2BD` for the current source. (`A29B6068…258C60` is the verified build of the source before the loading-speed changes; `build.sh` overwrites it.)

Compiler flags: `-Wall -Wextra -Werror -Wno-unused-const-variable` — **any warning fails the build**. Keep buffers big enough for `snprintf` (format-truncation is an error; e.g. `place[24]` had to become `place[48]`).

Icons: `src/dash/icons_data.c` (49 icons) is the **master copy**. `tools/make_icons.py` (`make_icons.sh`) only makes the first 14, into `build/icons`; the later ones were appended by the one-off scripts in `tools/icon-additions/`. Never overwrite `icons_data.c` with the generator's output. To add an icon, append it the way those scripts do (they still contain old temporary-folder paths).

**Not yet portable:** several scripts in `tools/` (including `build_ffmpeg.sh` and `ffmpeg_xenon/`) and `tests/` still point at a temporary folder on the original PC, `videotest/` and others, which is not part of this tree. Fix those paths before relying on them. `build.sh` and `build_plugin.sh` are portable.

## 3. Deployment

Console `192.168.1.100`, FTP `xbox`/`xbox`. FTP **only works while the console is on the dashboard** (the dashboard runs the server; it is off in games and in the video player).

```
Hdd1/PeerPressure/Metrodash/
  Metrodash.xex          the dashboard (this build)
  bluetooth.xex          Bluetooth plugin (loaded only when enabled in settings)
  exfat.xex              exFAT driver (loaded as a system DLL next to the dashboard)
  fonts/selawk.ttf selawkl.ttf cyr.ttf     UI fonts (cyr.ttf = Cyrillic subset of Noto Sans)
  sounds/<name>.wav      menu sounds
  covers/ stubs/ logs/ torrents/           created at runtime
  *.txt, *.dat, *.cache, video.ini         settings and state (§9)
```

`game:/` in the code is the folder Metrodash.xex runs from. `hdd:/` is the console hard disk root.

Procedure used for every build: upload the xex by FTP, **download it back and compare hashes** (standing user instruction: upload each new build without asking, then verify). Filenames on FATX are limited to **42 characters** — an FTP upload of a longer name fails with 550.

PeerPressure integration: `hdd:/PeerPressure/System/Config.ini` gets `DashboardPath` set to the dashboard (a backup is kept as `Config.ini.beforedash`); `hdd:/PeerPressure/SideLoading/<titleid>.ini` is written for launched titles (see §6).

## 4. Runtime architecture

### 4.1 Startup (`main()` in main.c) **(PC-tested only)**
1. `restart_once_after_boot()` — only the first start after the console is turned on performs a restart cycle (marker `bootrestart.txt`), as the Guide button crashed in that first dashboard. `first_start_since_boot()` tells: clock time minus uptime is the moment of power-on, kept in `boot.id`; within 10 s of it means no reboot since. (Until 2026-12-03 this used a `\??\` symbolic link, which vanishes with the title, so **every** start did the cycle and `play_collect` threw away every play time.) `play_collect(boot_cycle)` then folds `playing.txt` into `played.txt` (discarded on a boot cycle).
2. Accent and button settings, then Bluetooth (`bt_start`). A start that still has to load the plugin waits out the settle time first. Then the failed-starts check (§6) counts this start.
3. Unless this is a boot cycle, two threads get the first screen ready:
   * `prepare_games` (hardware thread 2): `games.cache` (or a full scan if there is none), the tile lists, the HidLoader ini files, and the first screen's covers decoded into memory (`cover_decode`);
   * `prepare_assets` (hardware thread 4): the font atlas baked into memory (`font_prepare`: Selawik, Cyrillic from `fonts/cyr.ttf` if present, the icon rows) and, if sound is on, the sounds read (`sfx_preload`).
4. On a boot cycle or the start that follows a dashboard restarting itself (`after_a_dashboard`), the main thread waits until `SETTLE_MS` (1 s from the start of `main`) has passed, so the display of the process that just ended is given back. A start from a game does not wait. Then it opens the GPU and display and shows black. The first screen's covers are decoded on three hardware threads (2, 3, 5).
5. It joins the two threads, starts (no rescan: since 2026-12-04 the drives are scanned only when there is no `games.cache`, that is after "Rescan games", an install or a delete) FTP and the cover downloads, creates the textures and sound output (`font_init`, `sfx_init`, `cover_upload`) and enters the frame loop.

Rules for what runs in those two threads: files and CPU only. GPU calls belong to the main thread, and nothing the main thread uses while drawing the black frames may be written. The threads start only after `write_startup_count`, so a crash in them still counts towards the recovery. If a thread can't be created, its work runs on the main thread.

### 4.2 Frame loop
Single main thread: read pad → update state → draw. Threads exist for: game scan, cover/art downloads, size computation, installs, torrents, FTP, Videos scan, and the player's pipeline. All UI drawing is immediate-mode in one pass per frame.

### 4.3 Screens
Top-level tabs (games, apps, settings, library…) plus overlay "screens" (`app_screen`: `APP_NONE`, `APP_FILES`, `APP_MEDIA`, torrents, web, minigames…). While `vid_on` (video playing) the player overlay takes input instead.

### 4.4 Drawing and animation primitives
- `rect`, `txt`, `txt_scaled`, `icon_draw`, `draw_quad`, `ct_circle`, `ct_rrect`, `draw_wrapped` (+ `text_zoom`).
- Global modifiers: `g_alpha` (fade), `g_dx`/`g_dy` (offset) — set before drawing a group, restore afterwards.
- Animation: `Slide`/`slide_step` (critically-damped value following a target), `bezier_ease`.
- Flyout menus: `FlyItem`, `fly_set`, `draw_flyout_rows`, `draw_flyout_title`; the same system draws the dashboard options menu and the Videos menus (`vid_draw_menu`).
- Button hints: `hints_show`, `hints_show_under` (under a flyout's left corner), `apps_hints`.
- Themes: `THEME_DARK`, `THEME_XBOX` (a `Theme` struct of colours); accent from `accent.txt`.
- Settings pages: `draw_settings` grid of tiles → per-page lists (`draw_settings_page_for`).

### 4.5 Input
Gamepad via xsdk. A/B/X/Y, bumpers switch tabs, D-pad/left stick navigate, `START` etc. contextual. Each screen has its own `*_input()` that returns whether it consumed the press. Button hints are drawn per screen.

## 5. Games: scanning, cache, names, covers, art
- Scan: `hdd:/Content/0000000000000000/<titleid>/...` (installed/GOD/XBLA), `hdd:/Games` (folders with default.xex), other drives. Results cached in `games.cache`.
- `scan()` lists each title folder once and opens only the content-type folders that are there: in xsdk every failed `opendir`/`open` costs a disk search and a log line.
- Covers load in two halves: `cover_decode` (any thread, no GPU) and `cover_upload` (main thread).
- Names: `names.txt` (overrides), `skipnames.txt`; box art `covers/%08x.*` downloaded in a background thread (`art.log`); `skipcovers.txt`; custom launch background art per game (chosen via the "choose a picture" flow).
- Hidden/moved tiles: `hidden.txt`, `moved.txt`.
- Game details panel (options flyout): large cover, then lines **Played**, **Last launched** (local date, "December 3, 2026"), **Size** (last). Size is computed on a background thread.

## 6. Launching games
Folder games (a loose `default.xex`) are started directly with `xsdk_launch`. Content games (installed/GOD/XBLA) go through a **stub**, because XAM starts a package's `default.xex` only for a title with the same title ID: the launcher (`stub.c`) with that ID patched in (`xexpatch.h`), stored in `stubs/` and started with a `LaunchRequest` (`launch_request.h`, magic `0x44415348`, "DASH"). It calls `XamContentLaunchImage` for the real target. **(PC-tested only)**
- The launcher is a separate ~400 KB program carried inside the dashboard (`stub_data.c`), so the console doesn't have to write and load a 10 MB copy of the dashboard on the way to a game. Keep it small: it should link nothing it doesn't need to launch.
- `make_stub()` patches the embedded launcher in memory and writes the file only if what is on disk differs byte for byte. Stubs left by older builds are overwritten the next time their game is launched.
- `launch()` only returns on failure. After **3 failed starts** the dashboard recovers to the stock dashboard (`set_stock_dashboard`, "the way back to the stock dashboard" section).
- First start after boot triggers the restart cycle (§4.1).
- **Play time**: just before `launch()` the title and time are noted in `playing.txt` (`play_note_launch`). On the next dashboard start `play_collect()` adds the elapsed time to `played.txt`. Known gap: if the console is powered off or crashes during a game, the time is lost/approximate. A Bluetooth-plugin heartbeat (writing a timestamp periodically) was proposed and **deferred by the user**.

## 7. Subsystems

### 7.1 File explorer (apps_ui.h)
Dual-tab explorer (`fm_tabs`, `explorer.txt` persists state), copy/move/delete via `fileops.c`, drive list, hex/text/image viewers, "open in Videos" for video files.

### 7.2 Torrent client (torrent.c, tweb.c)
BitTorrent with web UI (QR code of the address via `qr.c`), settings in `torrents/settings.txt`, torrent files in `torrents/`. Test harness: `tests/torrenttest`.

### 7.3 FTP server (ftp.c)
Port 21, user `xbox`/`xbox`; `skipftp.txt` disables.

### 7.4 Installers
Games on Demand package install from a drive; ISO (also split `.iso.0…`) → GOD via `iso2god.c` (`god_template.h` is the header template); ISOs inside zips, 7z files (`sevenzip.c` with the LZMA SDK in `lzma/`: LZMA, LZMA2 or stored) and RAR files (`rarpack.cpp` with unrar in `unrar/`, patched to read through the installer's 64-bit reader; one file, no password, no volumes) are unpacked and converted in one pass (`zipiso.c`, test `tests/ziptest`); loose title updates (STFS type 000B0000) are listed and copied to `Content/0000000000000000/<title>/000B0000/` (they do not yet take effect when the game is started from here: the stock dashboard applies them, our launch does not, still open); an install **queue**; minigames (Snake, Tetris) while an install runs; a guard asks before anything ends an install in progress.

**Title updates do not apply when a game is started from here (open, 2026-12-15).** The installer copies a loose update (STFS type `000B0000`) to `Content\0000000000000000\<title>\000B0000\tu<a>_<b>` and the stock dashboard then starts the game updated (Minecraft shows its hunger bar); our start leaves it on the old version. XAM does look for the file there (format string `%sContent\%.16I64X\%08X\%.8X\tu%08x_%08x`, also `$TitleUpdate`, `$TitleUpdateAlt`, `$TitleUpdateEmbedded` on the device roots, mount `\System??\UPDATE:`). Every start below goes through the same XAM routine and ends in `XamLoaderLaunchTitleEx(path, "XSYSLAUNCH:\", command line, flags)`, and none made the update take effect, with the update mounted first or not (the launcher's ways, chosen with `game:\launch_variant.txt`, all of them still in `stub.c` and off by default):
- 0 `XamContentLaunchImage` (ours); 1, 3 mounting the game package first with `XamContentCreateEx` (XAM refuses it for every user, 0x65B); 2 the update mounted first; 4, 5 the launcher carrying the game's media ID and versions; 6, 7 `XamContentLaunchImageInternalEx` (ordinal 0x294, as Silverdash360 starts packages); 8, 9 `XamContentOpenFile` (0x269) mounting the package by device path as `xbla:` and `XamLoaderLaunchTitle("xbla:\default.xex")` (as Emerald does; the `\??\hdd:` forms fail with error 2, `\Device\Harddisk0\Partition1\...` works).
- Silverdash360 and the Emerald dashboard source have no title-update code. XAM's code cannot be read from a title (its code pages come back encrypted, entropy 8.0); the plugin `xamdump.xex` (`src/plugins/xamdump_module.c`, `tools/build_xamdump.sh`, base 0x93000000 because 0x91680000 gave 0xC0000018, switch `game:\xamdump_on.txt`, loaded by `xamdump_start` in `main.c`) reads them decrypted and writes `xamdump\xam.bin` and `xboxkrnl.bin` for a PC disassembly (`powerpc-xsdk-elf-objdump -D -b binary -m powerpc:common64 -EB --adjust-vma=0x815F0000`). Found so far: `XamContentLaunchImage` (0x816f00a8) and its variants are thunks into 0x816efed0, which mounts the package and calls `XamLoaderLaunchTitleEx` (0x816a0d70).
- A hooking plugin on `XamLoaderLaunchTitleEx` (`launchlog.xex`) was tried on 2026-12-15 and the console hung twice with it loaded; it is no longer started by the dashboard. `launchwatch.xex` (`src/plugins/launchwatch_module.c`, switch `launchwatch_on.txt`) only reads: the kernel's image name and XAM's launch request (the loader object at 0x81A9F850, request at +848). It logged the stock dashboard launch's request words (+0x0 3 to 2, +0x8 FFFE07D1, +0xC 20449700, +0x34 1 to 3), then the console froze while the stock dashboard started (cause unknown).
- Ghidra 12.2 with a portable Temurin 25 is in `Tools\` (not part of the source; `Tools\decomp.ps1 <out> <address...>` decompiles XAM functions from the dump in `Tools\work\xam.bin`, base 0x815F0000, language `PowerPC:BE:64:64-32addr`). The register-save helpers (0x8172D3A0 on) must be marked as returning or functions come out empty; the script does that.
- What the decompiled XAM shows (kernel 17559): the loader worker (0x816A0C90 loop, 0x816A0980 per request) runs its first step 0x8169E684 on the request's drive, path and command strings; that step queues 0x8169CBC8, which calls **0x816D2480**, the package mount. For the launched package it scans the devices for update packages of the same title (0x816CEF28 builds the paths: `$TitleUpdate`, `$TitleUpdateAlt`, `$TitleUpdateEmbedded` or `Content\<user>\<title>\000B0000\tu<version>_<base>`), reads each candidate with 0x816CF9E8 (must be a `LIVE` or `PIRS` package, content type 0xB0000, title and media id matching, and a `TUPD` or `SUPD` marker; a `CON ` package is refused), picks the highest version and mounts it as `\System??\UPDATE:` and `\??\UPDATE:`. The Minecraft update file on the console passes the header checks it can be seen to make (LIVE, 000B0000, title 584111F7, same media id as the game); what keeps it from being used on our launches is not yet found.
- Result of that attempt (2026-12-15, evening): with `launchwatch.xex` loaded, starting Minecraft from our dashboard ended in a black screen or a frozen console in three of four tries (the fourth ran the game but the log stopped growing); the stock dashboard from Metrodash's row and the Guide menu froze the console as well. Changes tried, none of which helped: no `MmIsAddressValid`, no `XamGetCurrentTitleId`, lines kept in memory and written only after 20 quiet seconds. Nothing about the update state was recorded. Whether the plugin or the console is at fault is not known; it was switched off (`launchwatch_on.txt` deleted).
- More from Ghidra (evening, nothing on the console): the update lookup in 0x816D2480 does not look at who called; it only needs the launched package's title id and media id, and a word at 0x81A82ED8 that is not zero (set elsewhere, not found yet) before it searches. The search order is the cached table, then `\Device\UpdateStorage0` to `15` (the kernel has those devices too), then the content tree of every content device when a title id is given. 0x65B is XAM's catch-all error for a content call that fails outside its own error range, so the stub's 0x65B on mounting a package says little. There are two launch drives in XAM, `XSYSLAUNCH:` (content launches) and `XAMLOADERLAUNCH:\default.xex` (no longer traced). `TitlePatchList` (0x816FE620) is read from a file of 0x2AAD bytes; what it holds is not known.
- The Minecraft update file itself (read over FTP, first 0xB000 bytes and the start of its file table): header size 0xAD0E, content type 0xB0000, `TUPD` at 0x971A (the check at 0x818EAEC0 in XAM's installer), and it holds `default.xexp` (the patch) and the game's changed data files (music `.bin` files and more, hence 1.3 GB). So the file is a valid title update. No text `UPDATE:\default.xexp` or `.xexp` exists in the XAM or kernel dump (only a wide `supdate.xexp` in the kernel, for system updates), so the patch's path is built in code; the kernel has no reference to `UPDATE:` at all.
- The kernel side (Ghidra on `xboxkrnl.bin`, same base 0x80040000; `DECOMP_PROGRAM=xboxkrnl.bin` for `Tools\decomp.ps1`): the executable loader (0x8007C4F0) has a path for patches. For a load from a path it asks 0x8007DA20 for the patch's path, opens it with 0x80079398, loads it as a second image (reads its header key 0x5FF, the delta patch descriptor) and applies it (0x8007F460, 0x8007F0C0). 0x8007DA20 does not look at the image path it is given: it takes a path prefix recorded for the **calling thread** and looks for the entry in a list (head 0x8017075C) whose prefix it matches; the entry holds the update's device path. The list is filled by 0x8007DB18, which XAM calls (as a kernel import, from the package mount 0x816D2480, with the record at 0x81A827E0 and the path string at 0x81AA2608) after mounting the update. So an update is applied when XAM's mount ran for the launch in a way that left an entry for the loading thread; and `default.xexp` is then read from the update's device. Nothing in this explains why our launches (which go through the same XAM mount) do not get one; what is still open is whether the mount finds the update at all (flag at 0x81A82ED8) and which prefix it records.
- The word at 0x81A82ED8 is not a "launch allowed" gate. Every call of 0x816CF8C0 in XAM passes 0 (clear), including the end of the loader request handler 0x816A0980. The other users (0x816CFCC0, 0x816CFDE0, 0x816D1E44) do lwarx/stwcx compare-and-swap on it, so it is a busy/owner token around the update search. Nothing found that depends on the caller being the stock dashboard. Reading of the update code has not shown why our launches skip the update.
- Kernel 0x8007DB18(record, on) registers or removes the global record 0x81A827E0 in the list at 0x8017075C. It is not per thread (Ghidra's FUN_8010cbbc/cbc0 are register-save helpers, not thread lookups; r3 is the record). 0x8007DA20(path descriptor, out) finds the entry whose path prefix (length at +8, text at +0xC, compared case-insensitively by 0x8007D9C8) starts the image path being loaded, then returns the update path for it. So the update is keyed by path prefix, and the prefix is built by XAM (0x816CF680) from the launched package's path in 0x816D2480. XAM registers it only when the new package's device or type bytes (+0x12/+0x13) differ from the previous mount; otherwise the old prefix stays.
- Prefix builder 0x816CF680(path): copies the path up to and including its last backslash into 0x81AA2658 and stores the length at 0x81A827E8. The path is the first word of the work item given to 0x816D2480 (r3 in the disassembly; Ghidra shows it as the result of the register-save helper 0x8172D390, so treat that decompiled variable with care). It is therefore the path of the launched content, and it is not checked against our launch yet.
- Correction on the flag at 0x81A82ED8 (later the same evening): it is a "launch request being handled" marker, and it does gate the update search. 0x816D2480 returns at once (no update) unless 0x816CFCB8 or 0x816CFD68 says yes. For a path that is not on a system partition (0x816CF718 tests `\Device\Harddisk0\SystemAuxPartition`, `SystemExtPartition`, `\Device\Flash`, `\SystemRoot`), 0x816CFD68 simply returns "flag is non-zero"; for system paths only dash.xex / Title.Zune.xex / Xna_TitleLauncher.xex qualify. Games therefore get an update lookup only while the flag is 1. The flag is set to 1 by 0x816C6470 (the function that builds a launch request; four places: 0x816C6AC4 and 0x816C6E98 on error paths with result 0x65B, 0x816C6C20 on the normal tail, 0x816C6E14), cleared at 0x816C6A90 and 0x816EB448, and the loader worker 0x816A0980 saves it at the start (0x8169EAB0) and restores that saved value at 0x816A0C00 (so it may end up 0 after the worker). A launch that never reaches the 0x816C6C20 tail of 0x816C6470 would silently get no update. Which branches of 0x816C6470 (its second argument holds flags; the test of that argument at the branches 0x816C6B38 to 0x816C6C00) our XamContentLaunchImage call takes versus the stock one is not worked out; Ghidra cannot decompile that function (it stops after the prologue), so it has to be read in the disassembly.
- 0x816C6470 read by hand (disassembly, no decompile): arguments are r3 user (0..3 or 0xFF), r4 flags (low 4 bits = launch type 1..., bit 0x100 and 0x200 tested, 0x8000/0x4000 also read), r5 path (260 bytes copied to +312 of its 1068-byte request), r6 a 24-byte block, r7/r8 strings (256 bytes each), r9 extra. It is reached from the queued-request taker 0x816C6D80 and from the wrapper 0x816C6EB8 (user 0xFF), which five places call: 0x816D1838 (flags 0x4200 or 0x20800, plus 0x8000 when r7 is 0), 0x816D2374, 0x817FA7C0 (flags 0x40005, string at 0x815FA8A8), 0x818C9E64 (flags 0x901, all else 0) and a tail branch at 0x816727D0. Anything with flags type 0 or flags bit 0x1000/0x80000 (tests at 0x816C64F0 to 0x816C6510) ends with error 0x57 (87, bad parameter). Both main branches (word at +584 of the request zero or 0xFFFE07D1, the dashboard's id, take 0x816C6B38; any other id takes 0x816C6618) reach the common tail 0x816C6C00, which sets the flag, unless 0x816CAC60(1) fails. So the flag is expected to be 1 for our launch too; no difference between the stock and our start shows in this function by reading. The remaining way to find out is a capture of the request that reaches 0x816C6470 (r3..r9) in both cases.
- Kernel prefix compare read (0x8007D9C8 with 0x80086390): the entry matches when the image path is at least as long as the registered prefix and its first prefix-length bytes equal the prefix, byte by byte, ignoring case (parameter 1 of 0x80086390 turns on the case folding). Nothing else is done to either string: no device name resolving, no symbolic-link following, no trailing-slash handling. So a launch gets its update only if the path the loader opens literally begins with what XAM cut from its path argument (0x816CF680). A different spelling of the same folder (for example `\Device\Harddisk0\Partition1\...` against `\??\hdd:\...`, or a package device name against a content path) would silently not match.
- Open question from this: whether the path the loader opens for our launch has the prefix XAM registered. Needs the stock and our launch compared on the console.
- Next (not done): read XAM's globals for the mounted update (0x81AA2608 package path, 0x81AA275C, 0x81AA276C title id, 0x81AA2788) with the read-only plugin after one of our launches, and compare with the stock dashboard's.

### 7.5 Bluetooth
`bluetooth.xex` (our plugin, source `src/plugins/bluetooth_module.c`; also handles USB DualShock 4 / DualSense and DualSense sound over USB; variants and xsdk changes in `src/plugins/README.md`) loaded only when the user enables Bluetooth in settings. Dashboard side talks via small files: `bluetooth.txt`, `bluetooth_auto.txt`, `_pair`, `_scan`, `_rescan`, `_relight`, `_lights`, `_quiet`, `_speaker`, `bluetooth.status`, `bluetooth.tries`.

### 7.5a Debugging plugin (debuglink) — confirmed on the console: status, ls, put/get/del, dash, reboot
`debuglink.xex` (`src/plugins/debug_module.c`; build `bash tools/build_debuglink.sh`, which appends `tools/debuglink.mk` to xsdk's Makefile) is a system DLL at `0x91430000`–`0x91440000`, listening on TCP **7360**. The dashboard loads it (`debuglink_start`) only when `debug.txt` is beside it (`token=`, optional `allow=<PC address>`). PC client: `tools/dbg.py` (`status`, `ls`, `get`, `tail`, `log`, `put` with verify, `del`, `dash`, `reboot`), configured by `tools/debuglink.json`. Its log is `logs/debuglink.log`. After three loads that don't last 30 s it is left out until `debug.tries` is deleted. To switch it off: delete `debug.txt` and restart the console.

It gives full control of the hard disk over unencrypted TCP: home network only. **Do not share `tools/debuglink.json` or `build/debug.txt`**; they hold the token. The plugin can't open the running dashboard's `Metrodash.log` (0xC0000022); `dbg.py log` then reads it over the dashboard's FTP. A new `debuglink.xex` takes effect only after a console restart. Not done yet: remote button presses (would have to share input hooks with the Bluetooth plugin), screenshots, starting a chosen game.

### 7.5b Timing, remote input and launch speed (2026-12-03)
- `boot.log` has `launch:` lines (animation, sound close, apps stop, launcher written) and `slow frame:` lines (over 40 ms, at most one a second, 60 a start).
- While debuglink is loaded, `remote_poll` takes `press <button>` / `launch <title id>` from `game:/debug_cmd.txt` (`dbg.py press|launch`). **A remote `press a` on the games tab starts a game.** Test launches change `played.txt`/`last.txt`: back them up first.
- Game launches took ~10 s because stopping the torrent engine waited for tracker name lookups on the engine's thread (7.8 s measured). Lookups now run on detached threads (`look_up` in torrent.c). Measured after: ~3 s from choosing to the game's title, of which ~1 s animation and ~0.5 s stopping the engine (saving its state).
- `PRESS_OPENS` is 5 frames (was 9).
- Open: the engine's disk work (checking, saving) contends with the scan and the interface.

### 7.5c Screenshots
`tools/screenshot.ps1 [out.png]` takes one frame from the UGREEN capture card with FFmpeg 9.1 (in `%LOCALAPPDATA%\Metrodash-tools\ffmpeg`, outside this tree). Close OBS first.

### 7.6 Sound
`sfx.c` plays `sounds/<name>.wav`. Known: menu sounds are not played while video plays.

### 7.7 Fonts and icons
`font.c` bakes an atlas **4096×1024** with stb_truetype: Latin from `selawk(l).ttf`, optionally **Cyrillic U+0400–U+04FF (256 glyphs)** from `fonts/cyr.ttf` (flag `cyrillic`, `cyr_chars`, `cyrillic_baked`; `bake()` takes the Cyrillic font data), then icon rows from `icons_data.c`. Selawik has no Cyrillic, hence the Noto Sans subset (OFL). To extend: add ranges in `font.c` and rebuild the subset with `python3 -m fontTools.subset`.

### 7.5d Start-up, flicker and tabs (2026-12-03)
- Measured with the capture card: leaving a game went from 6.2 s of black to 3.1 s; a dashboard start without the boot cycle takes about 1.6 s from `main` to the first screen; covers of the first screen 0.35 s (was 0.65–1.1 s).
- A 2-frame screen of noise on leaving a game: `xsdk_display_open` filled the LUT (turning a blanked picture back on) while the display still pointed at freed memory. Now filled after the title's first surface is shown (`xsdk-changes/display-lut.patch`).
- **Still there:** at power-on, with the "signed in" notification up, the boot logo flashes back for about 2 frames during the boot cycle. Hiding XAM's surface and moving `describe_display` after the first show did not stop it.
- **Not yet tested with a real controller:** the Guide button after leaving a game (those starts no longer do the restart cycle). Previous build without these changes: `build/Metrodash-before-flicker-fix.xex`.
- Tabs (main, settings pages, torrents, videos) take a press at any time; `pan_cut()` has the leaving page carry on from where it was.
- `dbg.py burst <buttons>` presses several buttons a few frames apart. A command sent while a game runs is carried out when the dashboard next starts. Do not end a blind burst with `a`.

### 7.5f Video player: skipping, marks, stutter (2026-12-03, not yet seen on screen)
- Skip showed on the right going left because `vid_skip_from` was never set, so the "amount" was the target time. Now: step 5 s (`VID_SKIP_S`), only `-N` / `+N` is drawn, near the left or right edge; presses the same way within `VID_PILE_MS` add up (`vid_skip_sum`); held, steps still grow (5, 15, 30).
- Pause and play marks share a place; the finished one is now cleared at once.
- Stutter reported: **cause not found**. `player.c` and `video.c` are identical to the pre-optimizing backup. Logs show main-loop stalls (up to 276 ms before asking for the screen) and downloads running during every recent playback; 1080p h264 also decodes late on its own. The slow-frame boot log line is no longer written while a video plays. Next: compare with downloads paused.

### 7.5e Guide crash after power-on: test switch (2026-12-03, results pending)
- Test 1, `off` (user, power button): **froze**. The log shows XAM reporting the Guide open (61.760), XAM's picture on screen (61.964), then one frame that spent 297 ms in `xsdk_present_end`, and nothing more. So the freeze comes after XAM's first picture is shown, not at the button press.
- Known: the Guide button froze the console in the first dashboard after power-on. Exit and relaunch alone did not help; opening the display, showing black, closing it and relaunching did. The cause is **not known**.
- Test 2, `inplace` (user, power button): **froze**. XAM reported the Guide open; its picture never reached the screen. The second `xsdk_gpu_open` took 4.2 s (0.12 s after a remote reboot). So reopening the display in one process is not enough.
- **Test 3 result (first run): the program does not freeze.** For 16 s after the Guide opened (until the user rebooted) frames, vblanks, flips and XAM's system frames all kept counting (system 1 → 926); only one frame stalled (290 ms, the opening). So the fault is in what the display shows, not a hang. The next run also logs display registers (`before:` / `beat:` lines); the heartbeat now runs in every start so a working start can be compared. Console to be left on for a capture-card screenshot.
- **Test 4, console left frozen (2026-12-03 10:54):** TV (capture card) shows one frame partway through the Guide's opening animation and never changes. Display registers are sane and constant (surface 01C0B000, pitch 864, 864x480, view 852x480, no update lock, line counter moving); the dashboard ran on for minutes (flips and `system_frames` counting); FTP still served. `debuglink` hung on its first request, `STATUS`, which calls `XamGetCurrentTitleId` (it serves one connection at a time). Reading: **XAM itself is stuck** while opening the Guide; why, in the first title after power-on only, is unknown. Ideas: log `VdGetSystemCommandBuffer`'s words each frame (do XAM's command buffers still change?); compare a boot without plugins.
- **Test 5 (armed 2026-12-03, `off`, results pending):** tests the stuck-XAM theory. Six threads each repeat one XAM call every 100 ms (`calls:` lines: `title` XamGetCurrentTitleId, `ui` XamIsUIActive, `signin`, `pad` XamInputGetState, `name`, `device` XamContentGetDeviceData; count of answers, `+WAITING` if the latest has not returned, then its value). `xam draws:` lines show what XAM hands each swap (`xsdk_gpu_guide_words`, SDK patch `gpu-guide-words.patch`; XAM's buffers themselves are not read). Healthy start, Guide closed: all six answer (`ui=0`), and XAM hands commands on **every** swap, Guide closed or not. When frozen, leave the console on; try debuglink `ls`, then `status`, then `ls` again, and read `logs/boot.log` over FTP.
- **Test 5 result (frozen):** all six calls kept answering for the whole 60 s logged, so **XAM as a whole is not stuck** (and `XamGetCurrentTitleId` is not what hangs debuglink, as test 4 had guessed). XAM stopped **making new drawing** about 0.7 s after the Guide opened: before that its command address changed on every swap; afterwards every swap got the same `01DA0000`, length `ABF` (`moved` stayed 168 while swaps went past 3000). The dashboard ran on, replaying that last picture. debuglink: the TCP connect succeeds but no command appears in `debuglink.log`, so its thread (system process) was not getting to read them; cause unknown (guess: a system thread busy-looping on its hardware thread). Next: healthy-Guide reference (does `moved` keep climbing, also while the Guide sits still?), with `meter.txt` on for per-thread load; then the same load figures in a frozen run. User also notes the Guide button does nothing for the first few seconds after boot.
- **Healthy reference attempt failed:** on a normal (restarted) start with the probes, heartbeat and `meter.txt` on, the opened Guide did not respond, and FTP and debuglink stopped answering too. A normal start with this instrumentation had never been confirmed to work, so the instrumentation itself is suspect.
- **Since then:** heartbeat, probes and `watch_guide` run only in a boot test or with `guidediag.txt` beside the XEX. New `debug_cmd.txt` commands for testing without the user: `reboot`, and `sysui` (calls `XamShowSigninUI(1, 0)` after setting a restart for 90 s later). **Unverified:** whether `sysui` freezes the way the Guide button does, and whether a remote reboot counts the same as a power-on for this fault.
- **Self-tests with `sysui` (2026-12-03, no one at the console; heartbeat off on normal starts, no meter):**

  | Start | Bluetooth | Downloads | Result |
  |---|---|---|---|
  | normal (restarted) | on | on | blank white sign-in panel, stuck; FTP and debuglink dead |
  | normal | on | off (`skiptorrents.txt`) | same, button legend also drawn; network dead |
  | normal | **off** | on | **screen opens fully and stays live**; FTP answers |
  | first, no restart (`boottest.txt` = `off`) | off | on | stuck at the first strip of the opening animation; XAM command length stuck at `ABF` as in test 5; FTP answers |

- Reading: **two separate faults.** (A) the first-start freeze, which a remote reboot reproduces and which does not need the Bluetooth plugin; (B) a freeze on normal starts that goes away with Bluetooth off (two runs with it on, one with it off). What in the Bluetooth plugin causes B is not known, and it has only been shown with the sign-in screen, though the user's report of an unresponsive Guide on a normal start fits. debuglink not answering while a system screen is up happens in the working case too, so it is **not** a sign of a freeze.
- **Repeats (same day): single runs are meaningless, the freeze is random.** The "two faults" reading above stands only as far as these counts (sign-in screen, normal start; frozen / total):

  | Plugin setting | Frozen |
  |---|---|
  | loaded, any audio setting (including both audio halves off) | 9 / 11 |
  | plugin off (`enabled=0`) | 0 / 6 |
  | loaded, no input hooks (`bluetooth_nohooks.txt`) | 1 / 5 |
  | loaded, game hooks only, no virtual controller (`bluetooth_novpad.txt`) | 3 / 5 |
  | the same, hooks only passing calls on (`+ bluetooth_passthrough.txt`) | 0 / 1 (stopped after one run) |

  So the audio code is not the cause, and the `XamInputGetState` / `XamInputGetCapabilities` hooks are a large factor, perhaps not the only one. Small samples. **Paused here.** Next: finish the pass-through runs (frozen = the patching itself; not = the logic inside the hooks). Untested guess: the plugin's image range (0x91440000 up) near where system UI modules load.
- **Resumed at the new location (2026-12-03): no new results.** Software restarts became unreliable: of three, one took about 4 minutes (a power-button start takes about 30 s) and two never came back (no video signal). Cause unknown; the same restart worked every time at the old location. Unattended runs need this solved first. The console has `bluetooth-test-switches.xex` with no switch files, so it behaves as the normal plugin.
- The five `bluetooth_no*` / `passthrough` switch files exist only in `build/bluetooth-test-switches.xex` and the current `src/plugins/bluetooth_module.c`; the console has the earlier plugin again (`build/bluetooth-before-guide-fix.xex`).
- How to run one: arm `boottest.txt` if a first start is wanted, `dbg.py reboot`, wait for the dashboard, write `sysui` + newline to `debug_cmd.txt`, watch with `tools/screenshot.ps1` (OBS closed) and FTP; the console restarts itself after 90 s.
- **Keeper thread (2026-12-03, not yet tried on a video):** the decoding thread now hands each picture (one at a time, `hand_*` in `Player`) to `keeper_main` on hardware thread 3, which does the late check and the copy; the end of the video waits for the last copy. Compare `late` in `video.log` against 41–127 per session before.
- User report after the keeper: **1080p seems to lag more** (no `left at` statistics yet). Load meter added: with `meter.txt` beside the XEX, `logs/cores.log` gets busy % per hardware thread every 5 s (idle-priority spinning threads reading the time base; remove the file afterwards, it keeps the CPU from resting and may itself slow things a little).
- **Measured (2026-12-03):** during 1080p, hardware thread 2 (torrent engine + a decoder worker) climbed from ≈30% to 99–100% and stayed ≈93% on the idle home screen afterwards; other threads 40–93% during video. That session: late 538 of 1289 (keeper on). Fix tried: the torrent engine now runs at priority −1 (`tr_on_thread`). **Not yet measured.** `nocopythread.txt` beside the XEX copies pictures on the decoding thread again, for comparing; `cores.log` also records download/upload rate, peers, checking.
- With priority −1: late 124 of 785 (16%), thread 2 still 82–100% even on the home screen at 0–1.4 MB/s. **Cause:** one torrent has **475,087 pieces** (64 MiB each, ≈30 TB, a few files selected); `fill_requests` and `new_piece` searched the whole bitfield for each peer on each pass. Fix: `Torrent::todo`, one byte per 64 bitfield bytes saying whether anything wanted is missing there, remade each second; `drop_peer` skips empty bytes. **Not yet measured.** Also note: 64 MiB pieces are held whole in memory (a `NtAllocateVirtualMemory(65540 KB)` failure was logged).
- **Confirmed fixed (user + logs):** same 1080p episode, late **1** of 1257 (was 124–538), with downloads at 0.5–2.2 MB/s. Thread 2: 63–81% during video, ≈40–50% on the home screen afterwards (was ≈90%). Copy thread and priority −1 both kept (not compared separately). `meter.txt` removed from the console.
- **Pause for videos** (download settings, row 7, default Off; ninth number in `torrents/settings.txt`): `torrent_hold()` lets go of peers and skips hashing, connecting, trackers and DHT while `vid_on`; torrent states aren't changed.
- 1080p stutter: Teen Titans shows 41–127 late pictures per session across several days; storing a decoded picture takes ≈10 ms (max ≈40) on the decode thread, against 3.8 ms at 720p. Possible: store on another hardware thread; pause downloads during playback. Not done.
- Earlier plan for test 3 (for reference): `off` again with a heartbeat (`beat N: frames, stage, vblanks, flips, missed, system` lines from a second thread once the Guide opens), and the console left frozen to see whether the network still answers.
- `boottest.txt` beside the XEX is read and removed by the next first start after power-on (so a frozen console is normal again after power off/on). `off` = no boot cycle. `inplace` = display opened, closed and opened again in one process, no restart. While a test runs, `boot.log` gets "guide test:" lines for XAM's Guide open/close notice and for XAM's picture reaching the screen.
- `inplace` was checked to start and show the dashboard (after a remote reboot, Guide not pressed). Previous build: `build/Metrodash-before-guide-test.xex`.

## 8. The Videos app and the player

### 8.1 Videos screen (`media_ui.h`)
Tabs: `MEDIA_TAB_CONTINUE`, `MEDIA_TAB_VIDEOS`, `MEDIA_TAB_SETTINGS` (Music/Photos were removed deliberately: "the app is called Videos and focuses on video").
- **Scan** in a background thread over `hdd:/Videos` and attached drives → `media_lib`; `media_scanned` flag.
- **Folder view**: the Videos tab lists folders then files; `media_k(tab)` picks the selection/scroll arrays: 0 = Continue, 1 = in-folder, 2 = folder list.
- **Continue tab**: built by `media_continue_build()` from `resume.dat`; options menu offers "Remove from this list".
- **Resume**: `resume.dat` stores positions; A on a started video asks Resume / From the beginning.
- **Settings** (dashboard settings template): `MS_RESUME`, `MS_PICTURE` (fit/fill), `MS_SUBTITLES`, `MS_NEXT` (autoplay next), `MS_NOTES` ("Messages on the screen").

### 8.2 Player (`src/player/player.c`, `video.c`, `video_ui.h`)
FFmpeg demux/decode, YUV→RGB in `yuv.frag`. Threads: **reader, picture, sound, feeder**. Seeks are **run-numbered** so stale packets after a seek are dropped. Subtitles: embedded tracks and external `.srt` (UTF-8, UTF-16, cp1251) via `subs.c` / `player_subtitle(p, ahead, …)`; Cyrillic needs the font. Audio/subtitle track menus; **subtitle delay** (`vid_sub_delay_q`, row `VID_ROW_SUBDELAY`). Playback speed intentionally **not** implemented (user declined). `video.log` in `logs/` records stats; 1080p was checked and judged acceptable.

### 8.3 Overlay (`video_ui.h`) — behaviour
- Pause/play mark: top-right, fade in/out, no circle.
- Skip animation: appears on the left or right side depending on direction.
- Neither skip nor pause shows the progress bar.
- **D-pad/stick down** shows and pins the bar (`vid_bar_pinned`); **up** hides it. No hints for these.
- Bottom shade is a smooth gradient; progress knob has no circle; no "ends at" chip.
- **X** only toggles subtitles on/off (remembers `vid_last_subtitles`); changing the track is only in the options menu.
- "Messages on the screen" (`vid_notes_on`) disables the transient notices (e.g. when changing subtitles).
- Overlay state variables: `vid_osd_e`, `vid_pause_e`, `vid_flash`, `vid_skip_e`, `vid_msg_e`.
All of this is **PC-tested only** (the harness), not yet confirmed on the console.

## 9. Persistent files (in `game:/`)
| File | Purpose |
|---|---|
| `games.cache` | last scan result |
| `names.txt`, `skipnames.txt` | custom/skipped names |
| `covers/`, `skipcovers.txt` | box art cache, skip list |
| `hidden.txt`, `moved.txt` | tile hiding/ordering |
| `last.txt` | last launched title |
| `played.txt`, `playing.txt` | play time totals / current session |
| `startup.cnt`, `bootrestart.txt` | boot-cycle logic |
| `accent.txt`, `buttons.txt`, `sound.txt` | appearance/input prefs |
| `explorer.txt` | explorer state |
| `video.ini`, `resume.dat` | Videos settings and resume positions |
| `bluetooth*.txt/.status/.tries` | Bluetooth control |
| `hidloader.txt` | controller loader state |
| `skipftp.txt`, `skiptorrents.txt`, `torrents/settings.txt` | service toggles |
| `logs/boot.log`, `logs/art.log`, `logs/video.log`, `Metrodash.log` | diagnostics |

## 10. Logs and debugging
- Main log: `Metrodash.log` next to the xex (not `dash.log`). Fetch by FTP.
- `logs/video.log` — decoder statistics per playback.
- Load times are in `logs/boot.log`: `step: ready: …` (time for the games, first covers, font and sounds, and how long the main thread still waited for them) and `scan: … took …` (where a scan's time goes).
- PC build of the UI with sanitizers: §13.
- If the dashboard misbehaves on the console and FTP is down, it is probably not on the dashboard screen.

## 11. Conventions and pitfalls
- `-Werror`: fix all warnings. Mind `snprintf` sizes.
- Scripted edits use an exact-unique-match helper; **tab depth matters** (the source uses tabs). A "NOT UNIQUE (0)" error nearly always means wrong indentation.
- FATX: names ≤ 42 chars, no special characters.
- Restore `g_alpha/g_dx/g_dy` after changing them.
- Don't block the main thread on disk or network; use the existing worker patterns.
- A new thread starts on its creator's hardware thread. Move CPU-heavy work off hardware thread 0 with `xsdk_thread_move` (see `PLACE_PICTURES`, `PLACE_ASSETS`), after checking it is safe to run alongside the main thread.
- The CPU's memory ordering is weak: a flag that publishes data between cores needs release/acquire (`__atomic_store_n`/`__atomic_load_n`, as `bg_state` does).

## 12. Licenses and notices
Selawik (MIT/OFL, see `assets/fonts/OFL-LICENSE.txt`), Noto Sans subset (OFL), stb_image/stb_truetype (public domain/MIT), zlib (zlib licence, `src/dash/zlib/LICENSE`), LZMA SDK 25.01 (public domain), unrar 7.3.3 (RARLAB's licence, `src/dash/unrar/license.txt`: may be used to read RAR files, not to make them; modified here, as the licence requires to say), FFmpeg 8.1.3 (LGPL — dynamic/static linking obligations apply when redistributing), iso2god port, Xbox controller icons (community set, see `assets/svg`), xsdk (its own licence).

## 13. Testing
- `tests/uitest` — PC harness compiling the real UI code (`vbody.c`, `ui.c`) with stubs; run `python3 tests/uitest/vrun.py` under ASan/UBSan. Last result: **FAILURES: 0**. Adding a screen/option row usually requires updating scenario step counts here.
- `tests/torrenttest` — torrent engine; `tests/ziptest` — zip/ISO; `tests/player_pc` — player pipeline on PC with sample clips (`build.sh`, `episode.sh`, `races.py` for seek races).

## 14. Known limitations / future work
- `main.c` should be split into modules (it is ~380 KB).
- Menu sounds don't play during video.
- Play time is lost on power-off/crash during a game (Bluetooth-plugin heartbeat idea, deferred).
- Video thumbnails in the Videos list.
- Cyrillic, folder view, Continue tab and the new player UI are not yet confirmed on real hardware.
- The loading-speed changes (new launcher, parallel startup, shorter scan) are not yet confirmed on real hardware, and their gain has not been measured.
- Possible next steps for loading speed: a shorter launch animation, decoding the library's other covers off the main thread.
- Music/Photos intentionally removed.
- **The plugin freeze was the load address (2026-12-16).** A plugin loaded at `0x93xxxxxx` and left running froze every game start from our dashboard (launchwatch at `0x93200000`, launchlog at `0x93100000`; even debuglink moved to `0x93300000` froze it, though it runs fine at `0x91430000`). The same idle launchwatch at `0x914C0000` (inside the Bluetooth plugin's reserved range, whose image ends at `0x914B1158`) loads and the game starts. Free slots below debuglink do not exist: loading at `0x91420000` and `0x91410000` gave `0xC0000018` (conflicting addresses). xamdump (a one-off) is not affected, since it ends before a game starts. Not known: why `0x93` breaks the start. New plugins that stay loaded go at `0x914C0000` to `0x91580000`. Also found: kernel export ordinal `0x1A2` is 0x8007DB18 (registers or removes an update prefix record; takes `(record, on)`); a title could call it, but XAM re-registers the same global record on every start, so it was not tried. The stub can read the update state before its launch call (`stubwatch_on.txt` beside the dashboard; it showed flag 1 and an empty prefix and update path), but not after: the stub ends within a second.
- **Title updates now apply (2026-12-16), cause and fix.** The launchwatch recorder (at `0x914C0000`) showed XAM's update-state word at `0x81AA276C` (the title ID XAM last searched an update for) change from the dashboard's to the game's when the **launcher** starts: the launcher carries the game's title ID, so XAM records "no update" for it, and when the game itself starts a moment later XAM sees the same title as cached and skips the search (0x816D2480 searches only when the cached title differs; the stock dashboard has another title cached). The launcher now clears that word before `XamContentLaunchImage` when it holds the game's ID (`cache_reset` in `stub.c`, kernel 17559 only). Minecraft then loads its update. Checked on the console with Minecraft only; a game with no update still starts. The old suspicions (path prefix, flag) were not the cause.
- **Update file names (2026-12-16).** An update under its Live name (Resident Evil 6: `TU_11K620P_000000C000000.00000000001G3`) was found by the launcher but not applied by the game; the same file named `tu00000003_00000000` applied. The installer now names a `TU_` file `tu<version>_00000000`, the version from header offset 0x358 (`update_target_name` in `main.c`). Updates that already have a `tu` name (Minecraft, Terraria) are kept. Also recognised: a download laid out as `<title ID>\000B0000\<file>`, listed as UPDATE.
