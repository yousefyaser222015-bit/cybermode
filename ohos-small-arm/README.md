# Cybermode Lite Desktop for OpenHarmony ARM QEMU

Cybermode is a very small OpenHarmony 5.0.3 / LiteOS-A build for QEMU's `arm_virt` board. One native app draws the desktop directly into the 960×480 virtio framebuffer. It keeps the image lean by avoiding a window manager, compositor, graphics framework, and service manager.

## Built-in apps

- **Notes** — type with the virtual keyboard; text is saved automatically to `/storage/data/notes.txt`.
- **Calculator** — click the keypad or use the keyboard for addition, subtraction, multiplication, and division.
- **Files** — lists files and folders in `/storage/data`; regular files have a read-only text preview (up to 2 KB).
- **Clock** — shows Africa/Cairo local time and UTC, including the configured Egyptian daylight-saving rule.
- **System** — shows the OpenHarmony version, ARM board, framebuffer, and build details.
- **Web** — fetches one fixed public HTTPS test page and displays the start of its raw text after validating the certificate chain, hostname, and dates.

The desktop is intentionally single-process and full-screen. It has an app launcher, pointer input, a taskbar-style footer, and Back/Esc navigation, but it does not have overlapping windows or a general-purpose browser engine.

## Browser and connectivity status

The product includes OpenHarmony's `drivers_peripheral_wlan` component and a QEMU `virtio-net-device` attached to user-mode networking. At boot, Cybermode checks TCP to a deterministic local endpoint at QEMU's host gateway (`10.0.2.2:18080`) and tests a local HTTPS fixture at `10.0.2.2:18443` with a CI-only CA. Separately, it requests `https://valid.x1.test-certs.letsencrypt.org/` over public HTTPS. It first queries QEMU user networking's DNS service (`10.0.2.3`); if that fails, the CI runner's resolved IPv4 addresses are embedded as a fallback. In either route, TLS uses SNI and verifies the ISRG Root X1 chain, hostname, and certificate dates against QEMU's RTC.

GitHub Actions run [49138225784](https://github.com/yousefyaser222015-bit/cybermode/actions/runs/49138225784) verified the public page from inside QEMU using guest DNS (`10.0.2.3`); the guest received the expected page text after CA, hostname, and date checks. This proves access to that fixed public HTTPS test endpoint in that run, not general Internet browsing.

The **Web** tile remains a limited text probe/viewer, not a full browser: it fetches one fixed URL, does not accept arbitrary addresses, has no HTML engine, page layout or scrolling, and has no general-purpose production CA store. It displays only the start of the raw response text. The public test trusts only ISRG Root X1, while the separate local fixture CA and server key in `test-fixtures/` are for CI only.

## Build and verification

GitHub Actions workflow: [`.github/workflows/ohos-small-arm.yml`](../.github/workflows/ohos-small-arm.yml). It builds the `qemu_small_system_demo` product from `OpenHarmony-5.0.3-Release`, restores the existing `ccache` and prebuilts cache, builds the ARM kernel/app and disk image, then boots it with QEMU.

The QEMU test drives mouse clicks and keys through QMP and checks that the desktop and app screens render, Calculator produces `9` for `7 + 2`, `HELLO` is saved and opened in the Files preview, the guest TCP probe succeeds, and both local and public HTTPS checks pass. The public check requires the expected page text and logs whether guest DNS or the runner-resolved IP fallback was used. It captures nine 960×480 screenshots and rejects incomplete VNC frame updates; `SHA256SUMS` is refreshed after QEMU because the guest writes to the MMC image during testing.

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
  -display none -vnc 127.0.0.1:20 \
  -netdev user,id=net0 -device virtio-net-device,netdev=net0,mac=12:22:33:44:55:66 \
  -drive if=none,file=smallmmc.img,format=raw,id=mmc \
  -device virtio-blk-device,drive=mmc -device virtio-rng-device
```

Connect a VNC viewer to `127.0.0.1:5920`. For a graphical QEMU window, omit `-display none -vnc 127.0.0.1:20`. The local test server is only needed to run `boot-and-shoot.sh`; it is not part of the OS image.

A previous baseline is available at [release `ohos-small-arm-v1`](https://github.com/yousefyaser222015-bit/cybermode/releases/tag/ohos-small-arm-v1). The latest app-enabled build and its screenshots are produced as artifacts by the workflow on this branch.
