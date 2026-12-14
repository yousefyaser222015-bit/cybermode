# Cybermode Lite Desktop for OpenHarmony ARM QEMU

Cybermode is a lightweight OpenHarmony 5.0.3 / LiteOS-A build for QEMU's `arm_virt` board. A single native application draws the desktop directly into the 960×480 virtio framebuffer. The image avoids a window manager, compositor, graphics framework, and service manager.

## Built-in apps

- **Notes** — type with the virtual keyboard; notes are saved to `/storage/data/notes.txt`.
- **Calculator** — click the keypad or use the keyboard for addition, subtraction, multiplication, and division.
- **Files** — browse `/storage/data` and preview regular text files up to 2 KB. The list is sorted, directories first.
- **Clock** — an analog face plus digital seconds for Africa/Cairo, next to UTC and Egypt's daylight-saving rule.
- **System** — the OpenHarmony version, ARM board, framebuffer, input device, and build details.

## The interface

The desktop is icon based. A status bar carries the wordmark, the current screen and the clock; a five-icon launcher fills the middle with a quick-facts strip under it; a dock repeats the five apps, highlights the open one, and shows the input device and version.

Every icon is drawn from primitives (rounded rectangles, rings, lines) in a 0–100 unit box, so the same artwork renders at 64 px on the launcher and 26 px in the dock without an image asset or a font. Text uses a 5×7 block font drawn as horizontal runs. There is no compositor and no window manager: apps are full-screen views and Back/Esc returns to the desktop.

Colour is the Cybermode dark palette: near-black background, deep panel blue, cyan accent (`#19D2C8`), and a warm amber for warnings.

## Presentation: why it does not flicker

The previous build wrote straight into the mapped scanout. Every 60 ms it filled the whole background and redrew every element into visible memory, so QEMU could sample a half-drawn frame — visible flicker, worse under TCG where a full redraw takes longer than the frame interval.

This build separates composition from presentation:

- `g_back` is a full 960×480 off-screen frame. `DrawScene()` is a pure function of the app state and paints into it, clipped.
- `DrawOverlays()` paints the parts that move on their own: the pointer, the header clock, the clock app's seconds.
- `FlushRect()` is the only code that writes to `/dev/fb0`, and it copies one finished rectangle at a time. The visible framebuffer is never cleared.
- Redraws are damage driven. A pointer move republishes the union of the old and new cursor rectangles; a clock tick republishes the clock rectangle; a keypress or screen change republishes the frame. With no input, nothing is repainted.

The QEMU test checks this instead of trusting it: `verify-steady.py` captures consecutive frames with no input, requires them to be identical except the header clock, and requires the app's own full-redraw counter to stay unchanged across a fresh status line.

## Build and verification

GitHub Actions workflow: [`.github/workflows/ohos-small-arm.yml`](../.github/workflows/ohos-small-arm.yml). It builds the `qemu_small_system_demo` product from `OpenHarmony-5.0.3-Release`, restores the existing `ccache` and prebuilts cache, builds the ARM kernel and Cybermode app, packages a boot disk image, and starts it under QEMU ARM.

The QEMU interaction test checks that the desktop and app screens render, Calculator produces `9` for `7 + 2`, Notes saves `HELLO`, Files opens the saved note preview, and Clock and System screens open. It captures eight 960×480 screenshots, rejects incomplete VNC frames, and then runs the steady-state check. QEMU runs with a temporary disk snapshot, so test writes are discarded and the packaged MMC image stays clean.

To run the interaction test in the workflow artifact environment:

```bash
bash ohos-small-arm/boot-and-shoot.sh /mnt/oh /mnt/shots qemu_small_system_demo
```

## Preview the UI without a build

The app compiles on a normal Linux host against the same source, with the framebuffer replaced by an in-memory frame. `preview-frames.c` walks the same interaction sequence the QEMU test uses and writes one PPM per screen, so layout, icon artwork and hit targets can be checked in seconds:

```bash
mkdir -p /tmp/cm-data/log /tmp/cm-frames
gcc -std=gnu99 -O1 -pthread -o /tmp/preview ohos-small-arm/preview-frames.c
/tmp/preview frames /tmp/cm-frames          # 01-desktop.ppm ... 08-system.ppm
/tmp/preview hit 294 190                    # which widget is at a pixel
```

Point `NOTES_PATH` and `STORAGE_DIR` at a scratch directory with `-include` to preview against sample files.

## Run the image

The QEMU arguments used by CI:

```bash
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 \
  -smp cpus=1 -m 1G -bios OHOS_Image.bin \
  -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 \
  -device virtio-tablet-device -device virtio-keyboard-device \
  -display none -vnc 127.0.0.1:20 \
  -drive if=none,file=smallmmc.img,format=raw,id=mmc \
  -device virtio-blk-device,drive=mmc -device virtio-rng-device
```

Connect a VNC viewer to `127.0.0.1:5920`. For a graphical QEMU window, omit `-display none -vnc 127.0.0.1:20`.

The image boots to the desktop in about 10–25 seconds under TCG on a phone, and takes a few seconds more before the first click registers.

## Releases

- Latest UI build: release `ohos-small-arm-v6` (`OHOS_Image.bin`, `smallmmc.img.xz`, `SHA256SUMS`).
- Icon desktop with the first Files browser: release `ohos-small-arm-v4`.
- Earlier baseline: release `ohos-small-arm-v3`, and `ohos-small-arm-v1` for the pre-app build.

Filenames in the release are `OHOS_Image.bin`, `smallmmc.img.xz` and `SHA256SUMS`. After `unzip` and `xz -d smallmmc.img.xz` you boot with `-bios OHOS_Image.bin` and `-drive file=smallmmc.img`. Older builds were published as `cybermode-ohos-small-arm-v2.bin`; that name is not part of the current release and QEMU will fail with `Could not find ROM image` if it is passed to `-bios`.
