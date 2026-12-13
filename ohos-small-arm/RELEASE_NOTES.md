# Cybermode Lite Desktop — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## Included apps

- Notes with automatic saving to `/storage/data/notes.txt`.
- Four-function Calculator with pointer and keyboard input.
- Files view for `/storage/data`, including read-only text previews up to 2 KB.
- Africa/Cairo Clock with UTC comparison.
- System information page.

## Verification

The GitHub Actions QEMU test boots the ARM image and checks the desktop and core app interactions: Calculator (`7 + 2 = 9`), Notes persistence (`HELLO`), Files preview, Clock, and System. It captures eight 960×480 screenshots and verifies they are full-size, nonblank, and visibly distinct.

This is a single-process, full-screen desktop without overlapping windows or a compositor. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
