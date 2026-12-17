# Cybermode Lite Desktop for OpenHarmony ARM QEMU

Cybermode is a lightweight OpenHarmony 5.0.3 / LiteOS-A build for QEMU's `arm_virt` board. A single native application draws the desktop directly into the 960×480 virtio framebuffer. The image avoids a compositor, graphics framework, and service manager; the app itself is the window manager.

## Built-in apps

- **Notes** — type with the virtual keyboard; notes are saved to `/storage/data/notes.txt`.
- **Calculator** — click the keypad or use the keyboard; decimal point and backspace included.
- **Files** — browse `/storage/data` (up to 32 entries, PgUp/PgDn or wheel to scroll) and preview regular text files up to 2 KB with scrolling. The list is sorted, directories first.
- **Clock** — an analog face plus digital seconds for Africa/Cairo, next to UTC and Egypt's daylight-saving rule.
- **System** — the OpenHarmony version, ARM board, framebuffer, input device, and build details.
- **Settings** — accent colour, 12/24-hour clock, desktop cards, and a Connectivity tab that probes for network/Bluetooth hardware and saves Wi-Fi/Bluetooth preferences.
- **Terminal** — a Unix-style command console (`help`, `ls`, `cd`, `pwd`, `cat`, `echo`, `clear`, `uname`, `ps`, `free`, `df`, `date`, `whoami`, `su`, `exit`) over the real local filesystem, plus the `cypkg` local package manager (`list`/`info`/`install`/`remove`).
- **Browser** — an offline viewer for local `cybermode://` pages with address bar, history and links.
- **Calendar** — month view for Africa/Cairo with today highlighted.
- **Tasks** — a persistent to-do list saved to `/storage/data/tasks.txt`.

## The interface

The desktop is window based, with a multitasking window manager since V13: several app windows can be open on the desktop at once, stacked in z-order. Clicking a window raises and focuses it; the focused window has a coloured frame, the others sit underneath intact. A glass status bar carries the wordmark, a v16 badge, the active app, free RAM read from `/proc/meminfo`, a running-app count and the clock. The left column holds shortcut cards for six pinned apps; the middle carries a hero panel, three live widgets (system, display, input) and a window-controls guide; the bottom is a dock with start plus one slot per app. A filled dot under a dock icon means the app is running, a hollow dot means it is minimised, and a pill behind the icon marks the active window. Clicking a running app restores it with its content and window geometry intact; clicking the active app minimises it. Switching apps keeps every other window open underneath; minimising reveals and focuses the next window.

START opens a glass launcher panel with a user/system card, a search box (type to filter, Enter opens the first match) and a 5x2 grid of large app tiles, each with its identity-colour icon, name, tag and a running indicator. Every app has one identity colour that follows it across shortcuts, launcher, dock, status bar and window frame.

Every window has three large controls at the top right — minimise, maximise/restore and close — plus a labelled red **EXIT APP** button in the footer, so leaving an app is unmissable with the pointer alone over VNC. Maximised windows fill the desktop between the status bar and the dock and restore to their previous size and position. Windows drag by the title bar (clamped to the desktop; dropping one against the top edge maximises it), resize by the bottom-right corner grip down to each app's minimum layout size, and open with a short slide-in transition composed off-screen. F1 minimises, F2 maximises, F3 (or Ctrl+Tab) opens the task switcher, ESC closes, and keys 1-0 open apps from the desktop. A toast line confirms actions such as saved settings. Hover, pressed and selected states repaint only the damaged rectangle.

This is an ArkUI-inspired look, drawn by the app itself. It is not ArkUI: there is no compositor, widget toolkit, layout engine or GPU. Overlapping windows, z-order, focus, drag, resize, minimise/maximise and dock switching are real, composed back-to-front into the off-screen frame; each window is clipped to its own frame so content never spills onto a window underneath.

## Presentation: why it does not flicker

The previous build wrote straight into the mapped scanout. Every 60 ms it filled the whole background and redrew every element into visible memory, so QEMU could sample a half-drawn frame — visible flicker, worse under TCG where a full redraw takes longer than the frame interval.

This build separates composition from presentation:

- `g_back` is a full 960×480 off-screen frame. `DrawScene()` is a pure function of the app state and paints into it, clipped.
- `DrawOverlays()` paints the parts that move on their own: the pointer, the header clock, the clock app's seconds.
- `FlushRect()` is the only code that writes to `/dev/fb0`, and it copies one finished rectangle at a time. The visible framebuffer is never cleared.
- Redraws are damage driven. A pointer move republishes the union of the old and new cursor rectangles; a clock tick republishes the clock rectangle; a keypress or screen change republishes the frame. With no input, nothing is repainted unless a displayed value changes (the clock minute, or the whole-MB free-RAM reading in the status bar and SYSTEM widget), and then only that value's rectangle.
- Since V11, hover and press states are damage driven too: crossing a control repaints only that control's rectangle (old and new), and touching dirty rectangles are coalesced into one publish. Before, every hover change recomposed and republished the whole 960×480 frame, which was the main source of visible lag while moving the pointer under TCG.

The QEMU test checks this instead of trusting it: `verify-steady.py` captures consecutive frames with no input, requires them to be identical except the header clock, and requires the app's own full-redraw counter to stay unchanged across a fresh status line.

## Build and verification

GitHub Actions workflow: [`.github/workflows/ohos-small-arm.yml`](../.github/workflows/ohos-small-arm.yml). It builds the `qemu_small_system_demo` product from `OpenHarmony-5.0.3-Release`, restores the existing `ccache` and prebuilts cache, builds the ARM kernel and Cybermode app, packages a boot disk image, and starts it under QEMU ARM.

The QEMU interaction test drives the desktop with the pointer only, and every tap is computed from the rectangle the app logs on the serial console (`cybermode: ui <what> [index] <cx> <cy>`), so the test carries no copy of the layout. It clicks START, picks each app from the launcher, types a note past the panel and past 1 KB, closes every window by clicking the title-bar X and asserts the app's own `cybermode: close <NAME>` line, enters `3 + 4 = 7` on the calculator keys, opens the saved note in Files, returns with the LIST button, enters and leaves a folder, and finally checks the keyboard path (key 5 opens System, ESC closes it). It captures thirty-four 960×480 screenshots, including minimise-to-dock, dock restore, maximise, size restore and EXIT APP, rejects incomplete VNC frames, then runs the steady-state check. QEMU runs with a temporary disk snapshot, so test writes are discarded and the packaged MMC image stays clean.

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
  -device virtio-blk-device,drive=mmc -device virtio-rng-device \
  -netdev user,id=net0 -device virtio-net-device,netdev=net0,mac=12:22:33:44:55:66
```

Connect a VNC viewer to `127.0.0.1:5920`. For a graphical QEMU window, omit `-display none -vnc 127.0.0.1:20`.

The image boots to the desktop in about 10–25 seconds under TCG on a phone, and takes a few seconds more before the first click registers.

## Releases

- Latest UI build: release `ohos-small-arm-v16` when published (https via mbedtls with verified certificates, .cmap system apps in /system/apps, .hap/.cmap read-only inspection, smooth save-under pointer, lowercase ui); previous `ohos-small-arm-v15` (real http over virtio-net/lwIP, cypkg update/doctor/fix, expanded unix terminal); previous release `ohos-small-arm-v14` (`OHOS_Image.bin`, `smallmmc.img.xz`, `SHA256SUMS`) — coloured per-app icon tiles, a Settings icon, a static wallpaper, and hover/press repaints limited to the control under the pointer instead of the whole frame.
- Draggable windows and a Settings app whose toggles survive a reboot: release `ohos-small-arm-v10`.
- Window desktop with a taskbar, launcher and per-window close button: release `ohos-small-arm-v9`.
- Icon desktop with the first Files browser: release `ohos-small-arm-v4`.
- Earlier baseline: release `ohos-small-arm-v3`, and `ohos-small-arm-v1` for the pre-app build.

Filenames in the release are `OHOS_Image.bin`, `smallmmc.img.xz` and `SHA256SUMS`. After `unzip` and `xz -d smallmmc.img.xz` you boot with `-bios OHOS_Image.bin` and `-drive file=smallmmc.img`. Older builds were published as `cybermode-ohos-small-arm-v2.bin`; that name is not part of the current release and QEMU will fail with `Could not find ROM image` if it is passed to `-bios`.


## V16 https, packages and pointer (honest boundaries)

Browser, `curl`/`wget` and `cypkg update` load `https://` through
OpenHarmony's mbedtls (`//third_party/mbedtls:mbedtls_shared`) with SNI
and certificate verification against an embedded root bundle; a failed
verify aborts the fetch. System apps are `.cmap` packages (stored zip +
`manifest.txt`) seeded under `/system/apps` and inspected read-only by
Files and the terminal; `.hap` packages get the same read-only
inspection. Neither format executes code. The pointer is composited
with save-under and never baked into the composed frame, so partial
repaints cannot leave cursor ghosts in windows.

## V15 networking (honest boundaries)

With `-netdev user,id=net0 -device virtio-net-device,netdev=net0` attached,
the guest uses the kernel virtnet driver and lwIP stack: the interface comes
up with a static 10.0.2.x address, gateway 10.0.2.2 and DNS at 10.0.2.3
(QEMU user networking NAT). The Browser and Terminal (`curl`, `wget`,
`ping`, `ifconfig`, `netstat`) speak real HTTP/1.0 and manual DNS over
POSIX sockets; fetches run on a background thread so the desktop stays
responsive. `cypkg update` downloads a package index over HTTP
(`cypkg repo <url>` changes the source, `cypkg doctor`/`cypkg fix` check
and repair storage paths, the registry and manifests from the terminal).

Since V16, `https://` loads through mbedtls with verified
certificates. No JavaScript, no Wi-Fi/Bluetooth radio (virtio-net is wired
ethernet emulation), and no HAP runtime: Files recognises `.hap` packages
and registers them, but they do not execute. The Terminal is a built-in
command console on native POSIX calls inside the Cybermode process, not a
system shell; `su` switches the session prompt only.
