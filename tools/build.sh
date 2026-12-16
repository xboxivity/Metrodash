#!/bin/bash
# Builds Metrodash.xex from this source tree, inside WSL (Debian) with xsdk's toolchain.
#
#   bash tools/build.sh            -> build/Metrodash.xex
#
# Needs (see docs/TECHNICAL.md, "Setting up the build machine"): xsdk at $XSDK (default ~/xsdk), its GCC toolchain at $TOOLCHAIN
# (default ~/xsdk-gcc), and FFmpeg for the console at $FFMPEG (default /root/ffmpeg-x360, made by tools/build_ffmpeg.sh).
set -e
# a failed compile must stop here, not leave the last build to be copied as if it were this one
set -o pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(dirname "$HERE")
XSDK=${XSDK:-$HOME/xsdk}
TOOLCHAIN=${TOOLCHAIN:-$HOME/xsdk-gcc}
FFMPEG=${FFMPEG:-/root/ffmpeg-x360}
WORK=${WORK:-$HOME/metrodash-build}
mkdir -p "$WORK/zlib" "$WORK/lzma" "$ROOT/build"
# Our fix to the SDK's display (without it a screen of noise flashes as the dashboard opens): applied once, then the SDK's
# library is made again.
if ! grep -q lut_filled "$XSDK/src/display.c"; then
	git -C "$XSDK" apply --whitespace=nowarn "$ROOT/src/plugins/xsdk-changes/display-lut.patch"
	make -C "$XSDK" TOOLCHAIN="$TOOLCHAIN/bin/powerpc-xsdk-elf-" build/libxsdk.a
fi
# What XAM hands the swap, for the Guide crash investigation (docs/TECHNICAL.md 7.5e).
if ! grep -q xsdk_gpu_guide_words "$XSDK/src/gpu.c"; then
	git -C "$XSDK" apply --whitespace=nowarn "$ROOT/src/plugins/xsdk-changes/gpu-guide-words.patch"
	make -C "$XSDK" TOOLCHAIN="$TOOLCHAIN/bin/powerpc-xsdk-elf-" build/libxsdk.a
fi
# the dashboard and the player are built as one program, from one flat folder
cp "$ROOT"/src/dash/*.c "$ROOT"/src/dash/*.cpp "$ROOT"/src/dash/*.h "$ROOT"/src/dash/*.vert "$ROOT"/src/dash/*.frag "$ROOT"/src/dash/CMakeLists.txt "$WORK"/
cp "$ROOT"/src/dash/zlib/* "$WORK"/zlib/
cp "$ROOT"/src/dash/lzma/* "$WORK"/lzma/
mkdir -p "$WORK/unrar"
cp "$ROOT"/src/dash/unrar/* "$WORK"/unrar/
cp "$ROOT"/src/player/player.c "$ROOT"/src/player/player.h "$ROOT"/src/player/subs.c "$ROOT"/src/player/subs.h \
	"$ROOT"/src/player/screen.vert "$ROOT"/src/player/yuv.frag "$WORK"/
cd "$WORK"
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE="$XSDK/cmake/xsdk.cmake" -DXSDK_TOOLCHAIN="$TOOLCHAIN" \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo -DFFMPEG="$FFMPEG" > cmake.log 2>&1 || { cat cmake.log; exit 1; }
cmake --build build 2>&1 | { grep -v rldic || true; } | tail -25
cp build/dash.xex "$ROOT/build/Metrodash.xex"
ls -l "$ROOT/build/Metrodash.xex"