# Running the Cybermode ARM image on a phone (Termux / proot-distro Debian)

This is the checklist for booting `ohos-small-arm-v4` (or v3) with QEMU inside Debian under
`proot-distro` on Android, and for reading what QEMU is telling you when the VNC window is
not showing the desktop yet.

## First: what "Display output is not active" actually means

It is a QEMU message, not a QEMU crash and not a VNC failure. It comes from
`ui/console.c`:

```c
static const char placeholder_msg[] = "Display output is not active.";
...
new_surface = qemu_create_placeholder_surface(width, height, placeholder_msg);
```

QEMU swaps that placeholder onto the console when a graphics device has no active scanout.
For `virtio-gpu` that happens at device reset, before the guest driver has told the device
which framebuffer to scan out. Source:
<https://github.com/qemu/qemu/blob/master/ui/console.c> (`qemu_console_set_surface`).

So the sequence on a healthy boot is:

1. QEMU starts, virtio-gpu resets, the VNC client shows **Display output is not active.**
2. LiteOS-A boots, the `virtgpu` driver registers `/dev/fb0`.
3. The `cybermode` app maps the framebuffer and starts drawing.
4. The scanout becomes active and the VNC client switches to the Cybermode desktop.

If you are still on step 1 after a long wait, the guest has not reached step 3. That is a
boot problem (wrong files, wrong arguments), not a display problem. Two things prove where
you are, and neither needs VNC:

```bash
# the kernel and the app both print to the serial console
qemu-system-arm ... -serial stdio 2>&1 | tee qemu.log
grep 'cybermode: /dev/fb0 mapped' qemu.log   # kernel up, driver registered the framebuffer
grep 'cybermode: frame 1' qemu.log           # app is drawing; the scanout is live
```

## The three different failures, and which one you hit

| What you saw | What it means |
| --- | --- |
| `Could not find ROM image 'cybermode-ohos-small-arm-v2.bin'` | QEMU never started. That is the old v2 asset name; the current release ships `OHOS_Image.bin`. Fix the `-bios` argument. |
| PipeWire / PulseAudio warnings, no display | QEMU started with a local display or audio backend (`-display gtk`, `-display default`, `-soundhw`). Inside proot there is no X11 server and no sound server, so those backends fail noisily. Use `-display none -vnc ...` and no audio options. |
| VNC connects, shows **Display output is not active** | QEMU is running and the VNC server works. The guest has not activated the scanout yet: either it is still booting (normal on a phone) or it never booted (wrong files). Check the serial log as above. |

## Setup: Debian under proot-distro

```bash
# Termux
pkg update
pkg install proot-distro
proot-distro install debian
proot-distro login debian
```

Inside Debian:

```bash
apt update
apt install -y qemu-system-arm xz-utils curl unzip
```

## Get the image

Each ARM release publishes a zip plus the same three files loose. Use whichever you prefer;
the names inside are always `OHOS_Image.bin`, `smallmmc.img.xz` and `SHA256SUMS`.

```bash
mkdir -p ~/cybermode && cd ~/cybermode
TAG=ohos-small-arm-v4
BASE="https://github.com/yousefyaser222015-bit/cybermode/releases/download/$TAG"

# option A: the release zip
curl -L -O "$BASE/cybermode-$TAG.zip"
unzip -o "cybermode-$TAG.zip"

# option B: the loose files
# curl -L -O "$BASE/OHOS_Image.bin"
# curl -L -O "$BASE/smallmmc.img.xz"
# curl -L -O "$BASE/SHA256SUMS"

sha256sum -c SHA256SUMS          # both entries must print OK
xz -d smallmmc.img.xz            # -> smallmmc.img
ls -l OHOS_Image.bin smallmmc.img
```

If `file OHOS_Image.bin` reports HTML, the download saved an error page instead of the image
(private repository, wrong tag, or a rate-limited redirect). Re-download and check the size.

## Run it

```bash
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 \
  -smp cpus=1 -m 1G -bios OHOS_Image.bin \
  -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 \
  -device virtio-tablet-device -device virtio-keyboard-device \
  -display none -vnc 127.0.0.1:6 \
  -drive if=none,file=smallmmc.img,format=raw,id=mmc \
  -device virtio-blk-device,drive=mmc \
  -device virtio-rng-device \
  -serial stdio 2>&1 | tee qemu.log
```

Then point a VNC viewer at `127.0.0.1:5906` (port 5900 + display 6).

Notes on the arguments:

- `-bios OHOS_Image.bin` — this is the LiteOS-A kernel image. Do not pass the old
  `cybermode-ohos-small-arm-v2.bin` name; that file does not exist in the current release.
- `-drive ... file=smallmmc.img` — the decompressed disk image, not the `.xz`. Passing the
  `.xz` gives `Image format was not specified`.
- `-display none -vnc 127.0.0.1:6` — VNC only, no local window, no audio backend. This is
  what the CI run uses (with display `:20`), so it is the configuration the screenshots come
  from.
- `-smp cpus=1` — TCG gets slower with more guest CPUs, and the image is built for one.
- Add `-snapshot` if you want writes (Notes, Files) thrown away when QEMU exits.

## Timing

`-serial stdio` is the honest progress bar. On the GitHub runner the test allows up to 180
seconds for the first frame. A phone under TCG is several times slower, so expect minutes,
not seconds, before the placeholder is replaced by the desktop. Watch for these lines in
`qemu.log`:

```
cybermode: /dev/fb0 mapped at 0x..., 960x480
cybermode: input /dev/cyberinput opened
cybermode: frame 1 ptr 480,240 ev 0 clicks 0 keys 0 screen 0
cybermode: status full=1 partial=0 rects=0 ptr=480,240 ...
```

`frame 1` means the desktop is on screen. If you get `frame 1` but the VNC viewer still shows
the placeholder, the problem is the viewer connection, not the guest.

## If the placeholder never goes away

1. Check the files: `sha256sum -c SHA256SUMS`, and `file OHOS_Image.bin` (should not be
   HTML — a GitHub error page saved as a file is a common cause).
2. Check the serial log. Nothing at all after the QEMU banner means the kernel never started:
   wrong `-bios` file or wrong machine type.
3. Check memory: the guest needs 1 GB. `free -m` on the phone; close other apps or drop to
   `-m 512` only if you also rebuild the image.
4. Keep the process alive: run `termux-wake-lock` in Termux before starting, and keep the
   screen on. Android can freeze background processes, which looks exactly like a hung boot.
5. If it still fails, capture a frame without VNC:
   ```bash
   qemu-system-arm ... -monitor unix:/tmp/mon.sock,server,nowait
   # in another terminal
   printf 'screendump /tmp/frame.ppm\nquit\n' | socat - UNIX-CONNECT:/tmp/mon.sock
   ```
   `screendump` reads the same scanout VNC does, so it separates "guest has no picture" from
   "viewer cannot show it".

## Connecting from another device

`127.0.0.1:6` binds the VNC server to the phone's loopback only, which is all you need from a
viewer running on the same phone. To look at it from a laptop on the same Wi-Fi, bind all
interfaces instead:

```bash
-vnc :6          # 0.0.0.0:5906
```

then connect to `<phone-wifi-ip>:5906`.

## Faster option: QEMU from Termux itself

Termux ships a native `qemu-system-arm` (aarch64 host binaries, in the `x11-repo`). Running it
outside proot removes the proot syscall interception:

```bash
pkg install x11-repo
pkg update
pkg install qemu-system-arm
```

The guest is still emulated (an arm32 guest on an aarch64 phone cannot use KVM), so expect
the same order of magnitude of speed; the win is fewer layers, not acceleration.
