# Cybermode Lite Desktop — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## Included apps

- Notes with automatic saving to `/storage/data/notes.txt`.
- Four-function Calculator with pointer and keyboard input.
- Files view for `/storage/data`.
- Africa/Cairo Clock with UTC comparison.
- System information page.
- Offline Web start page.

## Browser limitation

The small-system product does not include a network device/configuration or a web rendering engine. The Web app is an offline information page; it does not load Internet sites. A general browser requires a network stack/device configuration and a renderer, which are outside this build.

## Verification

The GitHub Actions workflow boots the image in QEMU ARM and exercises the pointer, app launcher, Calculator (`7 + 2 = 9`), Notes persistence (`HELLO`), Files, Clock, and System screens. The workflow uploads the image, serial log, and eight screenshots only after the interaction and screenshot checks pass.

This remains a single-process, full-screen desktop without overlapping windows or a compositor. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
