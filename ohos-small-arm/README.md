# OpenHarmony small system on QEMU ARM, with a Cybermode desktop

A small-system build (LiteOS-A, board `arm_virt`) that boots on QEMU ARM and puts a
Cybermode desktop on the virtio-gpu screen. No graphics framework, no window
manager, no service manager: one app, `/bin/cybermode`, draws every frame straight
into `/dev/fb0` and reads its input from `/dev/cyberinput`, a ring that our own
virtio-tablet and virtio-keyboard driver fills.

Built from `OpenHarmony-5.0.3-Release` with the `qemu_small_system_demo` product by
the GitHub Actions workflow `.github/workflows/ohos-small-arm.yml`.

## Download

Release `ohos-small-arm-v1`:
<https://github.com/yousefyaser222015-bit/cybermode/releases/tag/ohos-small-arm-v1>

| file | size | what it is |
| --- | --- | --- |
| `OHOS_Image.bin` | 1,261,568 B (1.2 MB) | the LiteOS-A kernel, passed to QEMU as `-bios` |
| `smallmmc.img.xz` | 3,881,432 B (3.7 MB) | the 100 MiB disk image, xz compressed |
| `SHA256SUMS` | 163 B | checksums for the two files above |

Unpack the disk image first:

```bash
unxz -k smallmmc.img.xz
sha256sum -c SHA256SUMS
```

`SHA256SUMS` lists `smallmmc.img.xz`, not the unpacked image.

## Run it

This is the exact command the build uses to boot the image and take the screenshots,
with the display sent to a VNC server on the loopback interface:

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

Then point a VNC viewer at `127.0.0.1:5920`. `-vnc 127.0.0.1:20` means display `:20`,
which is TCP port 5920, and the `127.0.0.1` prefix keeps it on the loopback
interface. That is how you see the screen on a phone in Termux, where there is no
QEMU window: run the line above, open a VNC viewer app, connect to `127.0.0.1:5920`.
On a desktop with a graphical QEMU, drop `-display none -vnc 127.0.0.1:20` and you get
a window instead.

The serial console carries the app's own log (frame counter, pointer position, event
counts, the RTC reading). Add `-serial stdio` to see it, or `-serial file:serial.log`
to keep it.

The two devices that matter: `virtio-tablet-device` and `virtio-keyboard-device`.
Without them the desktop still draws, but the pointer never moves. `virtio-gpu-device`
with `xres=960,yres=480` matches the framebuffer the app maps.

## What works today

Every item below was checked on a frame captured from a running emulator, not on the
code alone.

- The desktop: a CYBERMODE header with the clock, a row of four tiles (DISPLAY,
  KERNEL, INPUT, CLOCK), a hint line and a status bar with the input device, the
  pointer position and the event counters.
- Pointer: moving the mouse in the VNC viewer moves the on-screen pointer, and the
  `X`/`Y` readout in the status bar follows it.
- Click: clicking a tile opens that tile's screen. All four tiles were opened this
  way.
- Back: the on-screen `BACK` button returns to the desktop, and so does `ESC`.
- Keys: `1` to `4` open the four tiles from the desktop.
- Clock: local time for Africa/Cairo in the taskbar, with the date, read from QEMU's
  PL031 real-time clock through `/dev/mem`. The CLOCK screen shows local time and UTC
  side by side. The offset follows the Egyptian rule (UTC+2, and UTC+3 from the last
  Friday of April to the end of the last Thursday of October), not a fixed number.

## What does not work yet

- **No Notes and no Calculator.** The desktop has the four information tiles only.
  Those two apps are not built.
- **The block font has no `+` or `(` glyphs.** `UTC+2` renders as `UTC 2`, and text
  that needs parentheses has to avoid them.
- **The status bar clips.** Its second line is cut at the bottom edge in some frames.
- **Speed on a phone is untested.** The image was built and booted on x86_64 GitHub
  runners and on one x86_64 machine here. Nothing was measured on Termux or on ARM
  hardware.
- **One app, one screen.** There is no window manager and no service manager in the
  image, so there are no overlapping windows, no task switching and no second process
  drawing.

## How it is put together

- `cybermode_fb.c` is the whole UI: it maps `/dev/fb0` (960x480x32, virtio-gpu) and
  redraws every frame itself, including the pointer, the tiles and the 5x7 block font.
  A second thread reads `/dev/cyberinput` and turns the events into pointer moves,
  clicks and keys. Clicks are hit-tested against the app's own rectangles.
- `cyberinput.c` registers `/dev/cyberinput`, a 512-record ring in the usual evdev
  layout (sec, usec, type, code, value), which a plain `read()` drains.
- `virtinput.c` replaces the stock QEMU virtio-input driver. The stock one claims only
  the first virtio input device and hands events to the HDF input manager, whose event
  node a plain `read()` cannot drain. Ours claims the tablet and the keyboard and
  pushes their events straight into that ring.
- `apply_cybermode.py` turns the stock `qemu_small_system_demo` product into this one:
  kernel plus HDF core plus init and a shell, no samgr, no window manager, no
  lite-graphic, and it installs the two driver files and the app.
- `mkimg.py` builds the vfat disk image at the byte offsets the kernel's bootargs
  expect (`rootaddr=10M rootsize=20M useraddr=30M usersize=50M`) without root.
- `boot-and-shoot.sh` boots the image, drives pointer, clicks and keys through QMP,
  and captures a frame after each step with `vnccap.py`.
