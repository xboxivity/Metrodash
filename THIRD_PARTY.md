# Third-party code and files

The MIT licence in `LICENSE` covers the Metrodash code. It does not cover the third-party items below or the sound effects.

| What | Where | Licence |
|---|---|---|
| xsdk (homebrew Xbox 360 SDK, commit 9e6de98), https://github.com/xenosworks/xsdk | linked in; changes in `src/plugins/xsdk-changes/` | MIT, see `licenses/` |
| FFmpeg 8.1.3, https://ffmpeg.org | statically linked into `Metrodash.xex` | LGPL 2.1 or later, see `licenses/`. Built with `tools/build_ffmpeg.sh`; the Xbox 360 H.264 changes are in `tools/ffmpeg_xenon/` |
| zlib 1.3.1 (unpacking part) | `src/dash/zlib/` | zlib licence, in `zlib.h` |
| UnRAR source, https://www.rarlab.com | `src/dash/unrar/`, linked into `Metrodash.xex` | UnRAR licence (freeware; may not be used to create a RAR compressor), see `licenses/UnRAR-license.txt` |
| LZMA SDK (7z unpacking), https://7-zip.org/sdk.html | `src/dash/lzma/` | public domain |
| stb_image, stb_truetype | `src/dash/stb_*.h` | public domain or MIT, in each file |
| Selawik font | `assets/fonts/` | SIL Open Font Licence, see `licenses/` |
| Opus (CELT part of libopus 1.5.2), https://opus-codec.org | `src/plugins/opus/`, linked into `bluetooth.xex` | BSD 3-clause, see `licenses/` and `src/plugins/opus/COPYING` |

The sound effects in `assets/sounds/` are recordings of interface sounds.

Cover art is downloaded from XboxUnity (xboxunity.net) and Xbox Live at run time; none is included.

Xbox and Xbox 360 are trademarks of Microsoft. This project is not affiliated with or endorsed by Microsoft.
