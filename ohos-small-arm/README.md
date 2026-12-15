# Cybermode Lite Desktop for OpenHarmony ARM QEMU

Cybermode is a lightweight OpenHarmony 5.0.3 / LiteOS-A build for QEMU's `arm_virt` board. A single native application draws the desktop directly into the 960×480 virtio framebuffer. The image avoids a window manager, compositor, graphics framework, and service manager.

## Built-in apps

- **Notes** — type with the virtual keyboard; notes are saved to `/storage/data/notes.txt`.
- **Calculator** — click the keypad or use the keyboard for addition, subtraction, multiplication, and division.
- **Files** — browse `/storage/data` and preview regular text files up to 2 KB. The list is sorted, directories first.
- **Clock** — an analog face plus digital seconds for Africa/Cairo, next to UTC and Egypt's daylight-saving rule.
- **System** — the OpenHarmony version, ARM board, framebuffer, input device, and build details.
- **Settings** — accent colour, 12/24-hour clock and desktop cards; saved to `/storage/data/settings.txt` and reloaded at boot.

## The interface

The desktop is window based. A status bar carries the wordmark, the open app and the clock. The left column is a shortcut list for the five apps; the middle carries three quick-fact cards (system, display, input); the bottom is a taskbar with a START button, a chip for the open app, a status message and the build label.

START opens a launcher panel listing the six apps with icons and subtitles. In V11 every app has one identity colour and a coloured icon tile that follows it across the desktop shortcut cards, the launcher, the taskbar chip and the window title bar (Settings included: it finally has its own sliders icon). The desktop sits on a static wallpaper of gradient, rings and a dot grid, drawn from the same primitives. Choosing one opens it as a window: a drop shadow, a rounded frame, a title bar with the app icon, name and a tag, and a red X at the right that closes the window. Content sits in a recessed panel inside the frame, and a hint strip at the bottom of the window carries the app's own key hints plus a second CLOSE control. Buttons, keys and list rows draw hover and press states; the calculator's equals key is accent-filled; the start menu, the shortcut list and the taskbar chip all react to the pointer.

Every window can be dragged by its title bar and dropped anywhere on the desktop, clamped so it cannot leave the screen or slide under the taskbar; only the frame's old and new rectangles are repainted while it moves. Every window can be closed with the pointer alone — the X in the title bar — which is what makes the desktop usable over VNC, where there is no keyboard. ESC still closes a window and the number keys 1–5 still open apps.

This is an ArkUI-inspired look, drawn by the app itself. It is not ArkUI: there is no compositor, no widget toolkit, no layout engine and no GPU. Windows are drawn rectangles in one process, only one window is on screen at a time, and the "window" can be dragged but not resized, stacked or re-ordered: there is no z-order and no window manager.

Every icon is drawn from primitives (rounded rectangles, rings, lines) in a 0–100 unit box, so the same artwork renders at 56 px in the launcher and 20 px in the title bar without an image asset or a font. Text uses a 5×7 block font drawn as horizontal runs.

Colour is the Cybermode dark palette: near-black background, deep panel blue, cyan accent (`#19D2C8`), and a warm amber for warnings.

## Presentation: why it does not flicker

The previous build wrote straight into the mapped scanout. Every 60 ms it filled the whole background and redrew every element into visible memory, so QEMU could sample a half-drawn frame — visible flicker, worse under TCG where a full redraw takes longer than the frame interval.

This build separates composition from presentation:

- `g_back` is a full 960×480 off-screen frame. `DrawScene()` is a pure function of the app state and paints into it, clipped.
- `DrawOverlays()` paints the parts that move on their own: the pointer, the header clock, the clock app's seconds.
- `FlushRect()` is the only code that writes to `/dev/fb0`, and it copies one finished rectangle at a time. The visible framebuffer is never cleared.
- Redraws are damage driven. A pointer move republishes the union of the old and new cursor rectangles; a clock tick republishes the clock rectangle; a keypress or screen change republishes the frame. With no input, nothing is repainted.
- Since V11, hover and press states are damage driven too: crossing a control repaints only that control's rectangle (old and new), and touching dirty rectangles are coalesced into one publish. Before, every hover change recomposed and republished the whole 960×480 frame, which was the main source of visible lag while moving the pointer under TCG.

The QEMU test checks this instead of trusting it: `verify-steady.py` captures consecutive frames with no input, requires them to be identical except the header clock, and requires the app's own full-redraw counter to stay unchanged across a fresh status line.

## Build and verification

GitHub Actions workflow: [`.github/workflows/ohos-small-arm.yml`](../.github/workflows/ohos-small-arm.yml). It builds the `qemu_small_system_demo` product from `OpenHarmony-5.0.3-Release`, restores the existing `ccache` and prebuilts cache, builds the ARM kernel and Cybermode app, packages a boot disk image, and starts it under QEMU ARM.

The QEMU interaction test drives the desktop with the pointer only, and every tap is computed from the rectangle the app logs on the serial console (`cybermode: ui <what> [index] <cx> <cy>`), so the test carries no copy of the layout. It clicks START, picks each app from the launcher, types a note past the panel and past 1 KB, closes every window by clicking the title-bar X and asserts the app's own `cybermode: close <NAME>` line, enters `3 + 4 = 7` on the calculator keys, opens the saved note in Files, returns with the LIST button, enters and leaves a folder, and finally checks the keyboard path (key 5 opens System, ESC closes it). It captures nineteen 960×480 screenshots, rejects incomplete VNC frames, then runs the steady-state check. QEMU runs with a temporary disk snapshot, so test writes are discarded and the packaged MMC image stays clean.

To run the interaction test in the workflow artifact environment:

```bash
bash ohos-small-arm/boot-and-shoot.sh /mnt/oh /mnt/shots qemu_small_system_demo
```

## Preview the UI without a build

The app compiles on a normal Linux host against the same source, with the framebuffer replaced by an in-memory frame. `preview-frames.c` walks the same interaction sequence the QEMU test uses and writes one PPM per screen, so layout, icon artwork and hit targets can be checked in seconds:

```bash
mkdir -p /tmp/cm-data/log /tmp/cm-frames
gcc -std=gnu99 -O1 -pthread -o /tmp/preview ohos-small-arm/preview-frames.c
/tmp/preview frames /tmp/cm-frames          # 01-desktop.ppm ... 17-reboot-desktop.ppm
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

- Latest UI build: release `ohos-small-arm-v11` (`OHOS_Image.bin`, `smallmmc.img.xz`, `SHA256SUMS`) — coloured per-app icon tiles, a Settings icon, a static wallpaper, and hover/press repaints limited to the control under the pointer instead of the whole frame.
- Draggable windows and a Settings app whose toggles survive a reboot: release `ohos-small-arm-v10`.
- Window desktop with a taskbar, launcher and per-window close button: release `ohos-small-arm-v9`.
- Icon desktop with the first Files browser: release `ohos-small-arm-v4`.
- Earlier baseline: release `ohos-small-arm-v3`, and `ohos-small-arm-v1` for the pre-app build.

Filenames in the release are `OHOS_Image.bin`, `smallmmc.img.xz` and `SHA256SUMS`. After `unzip` and `xz -d smallmmc.img.xz` you boot with `-bios OHOS_Image.bin` and `-drive file=smallmmc.img`. Older builds were published as `cybermode-ohos-small-arm-v2.bin`; that name is not part of the current release and QEMU will fail with `Could not find ROM image` if it is passed to `-bios`.
