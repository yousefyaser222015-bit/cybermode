A small-system OpenHarmony build (LiteOS-A, board `arm_virt`) that boots on QEMU ARM and
puts a Cybermode desktop on the virtio-gpu screen. One app, `/bin/cybermode`, draws every
frame straight into `/dev/fb0` and reads its input from `/dev/cyberinput`. There is no
window manager, no service manager and no graphics framework in the image.

Built from `OpenHarmony-5.0.3-Release` (`qemu_small_system_demo`) by
`.github/workflows/ohos-small-arm.yml`.

## Files

| file | size | what it is |
| --- | --- | --- |
| `OHOS_Image.bin` | 1,261,568 B (1.2 MB) | the LiteOS-A kernel, passed to QEMU as `-bios` |
| `smallmmc.img.xz` | 3,881,432 B (3.7 MB) | the 100 MiB disk image, xz compressed |
| `SHA256SUMS` | 163 B | checksums for the two files above |

```bash
unxz -k smallmmc.img.xz
sha256sum -c SHA256SUMS
```

`SHA256SUMS` lists `smallmmc.img.xz`, not the unpacked image.

## Run it

This is the exact line the build boots the image with. The display goes to a VNC server
on the loopback interface, which is also how you see it on a phone in Termux:

```bash
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 \
  -smp cpus=1 -m 1G -bios OHOS_Image.bin \
  -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 \
  -device virtio-tablet-device -device virtio-keyboard-device \
  -display none -vnc 127.0.0.1:20 -nic none \
  -drive if=none,file=smallmmc.img,format=raw,id=mmc \
  -device virtio-blk-device,drive=mmc \
  -device virtio-rng-device
```

Point a VNC viewer at `127.0.0.1:5920`. `-vnc 127.0.0.1:20` is display `:20`, which is
TCP port 5920, and the `127.0.0.1` prefix keeps it off the network. On a desktop with a
graphical QEMU, drop `-display none -vnc 127.0.0.1:20` and you get a window instead.

Both `virtio-tablet-device` and `virtio-keyboard-device` are needed: without them the
desktop still draws, but the pointer never moves.

## What works

Each of these was checked on a frame captured from a running emulator.

- The desktop: CYBERMODE header with the clock, four tiles (DISPLAY, KERNEL, INPUT,
  CLOCK), a hint line, and a status bar with input device, pointer position and event
  counters.
- Pointer: moving the mouse in the VNC viewer moves the pointer, and the `X`/`Y` readout
  follows it.
- Click: clicking a tile opens that tile's screen. All four were opened this way.
- Back: the on-screen `BACK` button returns to the desktop, and so does `ESC`.
- Keys: `1` to `4` open the four tiles.
- Clock: Africa/Cairo local time and date in the taskbar, read from QEMU's PL031 RTC
  through `/dev/mem`, following the Egyptian DST rule rather than a fixed offset. The
  CLOCK screen shows local time and UTC side by side.

## Not yet

- No Notes and no Calculator. The desktop has the four information tiles only.
- The 5x7 block font has no `+` or `(` glyphs, so `UTC+2` renders as `UTC 2`.
- The status bar's second line is clipped at the bottom edge in some frames.
- Speed on a phone (Termux) or on ARM hardware is untested. It was built and booted on
  x86_64 runners only.
- One full-screen app: no overlapping windows, no task switching.
