# Plugins

| Path | What it is |
|---|---|
| `bluetooth_module.c` | Our plugin, `bluetooth.xex`: Bluetooth and USB DualShock 4 / DualSense, and DualSense sound over USB and over Bluetooth |
| `bt_opus.c`, `bt_opus.h` | The sound over Bluetooth's encoder: a wrapper round the CELT part of libopus, in fixed point, for the DualSense (200 bytes, 160 kbit/s, every 10.667 ms) |
| `opus/` | The CELT part of libopus 1.5.2 (BSD licence, `opus/COPYING`) |
| `exfat/` | The exFAT driver, `exfat.xex`: xsdk's own plugin, unchanged, copied for completeness |
| `xsdk-changes/` | Our changes to xsdk (commit 9e6de98): `xsdk.patch`, `bluetooth-opus.mk` (the encoder's build rules) and the changed files in full. Needed to build |

Build the Bluetooth plugin (WSL, from the source folder's root): `bash tools/build_plugin.sh` writes `build/bluetooth.xex`. It
copies the encoder's sources into xsdk's `plugins/bluetooth/` and adds the rules in `xsdk-changes/bluetooth-opus.mk` to xsdk's
Makefile if they are not there.

`xsdk-changes/display-lut.patch` (with `src/display.c` in full) is a fix the dashboard itself needs: the SDK turned the
picture on before its own first surface was up, which flashed a screen of noise. `tools/build.sh` applies it if missing.

`xsdk-changes/` also holds our change to the compiler patch (`tools/toolchain/gcc-xsdk.patch`): apply `xsdk.patch` before
building the toolchain on a new machine.

## The sound over Bluetooth

Over Bluetooth a DualSense is sent the console's sound as Opus packets inside its output report (0x35, no haptics block). The
sound goes to one controller at a time, and a USB headset or a controller on a cable has it first. What was found on the way:

- One packet every 10.667 ms. The thread that encodes waits for each frame of the console's sound (a sleep ends only at the
  kernel's tick, about 16 ms, which sent the packets in uneven bursts and made the sound stutter).
- The report must be a single radio packet: with the (empty) haptics block it needed two, and a third of the packets were lost.
- While it plays, the dongle does not listen for a controller's page: that listening took radio time and lost packets.
  It is on again when the sound stops.
- A game's changes of vibration are not sent as reports of their own while the sound plays; each packet carries the motors.
- The DualSense's long input report arrives in two pieces from the dongle; they are put together again.
- The encoder's thread needs the highest priority, or games delay it.
