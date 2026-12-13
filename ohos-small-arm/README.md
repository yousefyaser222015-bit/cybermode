# Cybermode Lite Desktop for OpenHarmony ARM QEMU

Cybermode is a lightweight OpenHarmony 5.0.3 / LiteOS-A build for QEMU's `arm_virt` board. A single native application draws the desktop directly into the 960×480 virtio framebuffer. The image avoids a window manager, compositor, graphics framework, and service manager.

## Built-in apps

- **Notes** — type with the virtual keyboard; notes are saved to `/storage/data/notes.txt`.
- **Calculator** — click the keypad or use the keyboard for addition, subtraction, multiplication, and division.
- **Files** — browse `/storage/data` and preview regular text files up to 2 KB.
- **Clock** — shows Africa/Cairo local time and UTC, including Egypt's daylight-saving rule.
- **System** — shows the OpenHarmony version, ARM board, framebuffer, and build details.

The desktop has a five-app launcher, pointer input, a taskbar-style footer, and Back/Esc navigation. Apps are full-screen views rather than overlapping windows.

## Build and verification

GitHub Actions workflow: [`.github/workflows/ohos-small-arm.yml`](../.github/workflows/ohos-small-arm.yml). It builds the `qemu_small_system_demo` product from `OpenHarmony-5.0.3-Release`, restores the existing `ccache` and prebuilts cache, builds the ARM kernel and Cybermode app, packages a boot disk image, and starts it under QEMU ARM.

The QEMU interaction test checks that the desktop and app screens render, Calculator produces `9` for `7 + 2`, Notes saves `HELLO`, Files opens the saved note preview, and Clock and System screens open. It captures eight 960×480 screenshots and rejects incomplete VNC frames. QEMU runs with a temporary disk snapshot, so test writes are discarded and the packaged MMC image stays clean.

To run the interaction test in the workflow artifact environment:

```bash
bash ohos-small-arm/boot-and-shoot.sh /mnt/oh /mnt/shots qemu_small_system_demo
```

## Run the image

The QEMU arguments used by CI:

```bash
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 \
  -smp cpus=1 -m 1G -snapshot -bios OHOS_Image.bin \
  -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 \
  -device virtio-tablet-device -device virtio-keyboard-device \
  -display none -vnc 127.0.0.1:20 \
  -drive if=none,file=smallmmc.img,format=raw,id=mmc \
  -device virtio-blk-device,drive=mmc -device virtio-rng-device
```

Connect a VNC viewer to `127.0.0.1:5920`. For a graphical QEMU window, omit `-display none -vnc 127.0.0.1:20`.

A prior baseline is available at [release `ohos-small-arm-v1`](https://github.com/yousefyaser222015-bit/cybermode/releases/tag/ohos-small-arm-v1). The latest app-enabled build and its screenshots are produced as workflow artifacts.
