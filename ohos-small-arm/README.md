# Cybermode Lite Desktop for OpenHarmony ARM QEMU

Cybermode is a very small OpenHarmony 5.0.3 / LiteOS-A build for QEMU's `arm_virt` board. One native app draws the desktop directly into the 960×480 virtio framebuffer. It keeps the image lean by avoiding a window manager, compositor, graphics framework, and service manager.

## Built-in apps

- **Notes** — type with the virtual keyboard; text is saved automatically to `/storage/data/notes.txt`.
- **Calculator** — click the keypad or use the keyboard for addition, subtraction, multiplication, and division.
- **Files** — lists files and folders in `/storage/data`; regular files have a read-only text preview (up to 2 KB).
- **Clock** — shows Africa/Cairo local time and UTC, including the configured Egyptian daylight-saving rule.
- **System** — shows the OpenHarmony version, ARM board, framebuffer, and build details.
- **Web** — an offline start page that explains the current networking/browser limitation.

The desktop is intentionally single-process and full-screen. It has an app launcher, pointer input, a taskbar-style footer, and Back/Esc navigation, but it does not have overlapping windows or a general-purpose browser engine.

## Browser and connectivity status

The current small-system product omits both a web rendering engine and a QEMU network device. The **Web** tile is therefore an offline information page, not an Internet browser. Adding real browsing needs a network stack/device configuration and a browser renderer; neither is part of this build. This is kept explicit in the UI so it is not mistaken for a working web browser.

## Build and verification

GitHub Actions workflow: [`.github/workflows/ohos-small-arm.yml`](../.github/workflows/ohos-small-arm.yml). It builds the `qemu_small_system_demo` product from `OpenHarmony-5.0.3-Release`, restores the existing `ccache` and prebuilts cache, builds the ARM kernel/app and disk image, then boots it with QEMU.

The QEMU test drives mouse clicks and keys through QMP and checks that the desktop and app screens render, that Calculator produces `9` for `7 + 2`, and that `HELLO` is saved and opened in the Files app preview. It captures nine 960×480 screenshots and fails the build if the app did not boot, if the expected interactions did not occur, or if the screenshots are missing/blank.

To run the test in the workflow artifact environment, the command is:

```bash
bash ohos-small-arm/boot-and-shoot.sh /mnt/oh /mnt/shots qemu_small_system_demo
```

## Run the image

The exact QEMU arguments used by CI:

```bash
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 \
  -smp cpus=1 -m 1G -bios OHOS_Image.bin \
  -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 \
  -device virtio-tablet-device -device virtio-keyboard-device \
  -display none -vnc 127.0.0.1:20 -nic none \
  -drive if=none,file=smallmmc.img,format=raw,id=mmc \
  -device virtio-blk-device,drive=mmc -device virtio-rng-device
```

Connect a VNC viewer to `127.0.0.1:5920`. For a graphical QEMU window, omit `-display none -vnc 127.0.0.1:20`.

A previous baseline is available at [release `ohos-small-arm-v1`](https://github.com/yousefyaser222015-bit/cybermode/releases/tag/ohos-small-arm-v1). The latest app-enabled build and its screenshots are produced as artifacts by the workflow on this branch.
