#!/bin/bash
# Builds bluetooth.xex from this source tree, inside WSL, with xsdk at $XSDK (default ~/xsdk).
#
#   bash tools/build_plugin.sh     -> build/bluetooth.xex
#
# Applies src/plugins/xsdk-changes/xsdk.patch to xsdk first if it is not there yet.
set -e
ROOT=$(dirname "$(cd "$(dirname "$0")" && pwd)")
XSDK=${XSDK:-$HOME/xsdk}
PATCH="$ROOT/src/plugins/xsdk-changes/xsdk.patch"
cd "$XSDK"
if ! grep -q 'build/bluetooth.xex' Makefile; then
	git apply --whitespace=nowarn "$PATCH"
fi
mkdir -p plugins/bluetooth "$ROOT/build"
# The Bluetooth sound's encoder (the CELT part of libopus) has its rules in the Makefile in place of the plain object list.
if ! grep -q 'OPUS_DIR' Makefile; then
	python3 - "$ROOT/src/plugins/xsdk-changes/bluetooth-opus.mk" <<'PY'
import sys
text = open('Makefile').read()
line = 'BLUETOOTH_MODULE_OBJECTS := $(BUILD)/plugin/bluetooth_module.o\n'
assert line in text
open('Makefile', 'w').write(text.replace(line, open(sys.argv[1]).read()))
PY
fi
rm -rf plugins/bluetooth/opus
cp -r "$ROOT/src/plugins/opus" plugins/bluetooth/opus
cp "$ROOT/src/plugins/bt_opus.c" "$ROOT/src/plugins/bt_opus.h" plugins/bluetooth/
cp "$ROOT/src/plugins/bluetooth_module.c" plugins/bluetooth/bluetooth_module.c
make build/bluetooth.xex
cp build/bluetooth.xex "$ROOT/build/bluetooth.xex"
sha256sum "$ROOT/build/bluetooth.xex"
