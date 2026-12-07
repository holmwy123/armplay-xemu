# armplay-xemu

The original Xbox emulator [xemu](https://github.com/xemu-project/xemu) built as a libretro core for
[ArmPlay](https://github.com/holmwy123/armplay), Android arm64.

Work in progress. It builds on izzy2lost's Android port of xemu (https://github.com/izzy2lost/xemu), which has the
Android-specific fixes, and adds a libretro front end (`armplay/`) in place of the port's SDL app.

You need files from your own Xbox (BIOS, MCPX boot ROM, hard drive image). They are not included.

Licence: GPL-2.0-or-later, like xemu and QEMU.
