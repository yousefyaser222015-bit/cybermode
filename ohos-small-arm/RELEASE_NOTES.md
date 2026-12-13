# Cybermode Lite Desktop — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## Included apps

- Notes with automatic saving to `/storage/data/notes.txt`.
- Four-function Calculator with pointer and keyboard input.
- Files view for `/storage/data`.
- Africa/Cairo Clock with UTC comparison.
- System information page.
- Fixed HTTPS plain-text test viewer with CA, hostname, and certificate-date checks.

## Browser limitation

The Web app fetches one fixed HTTPS test response from the QEMU host gateway and displays plain text. It trusts only the CI test CA bundled with the app and is not a general browser: there is no URL entry, DNS lookup, HTML renderer, or public CA store, and public Internet access has not been tested.

## Verification

The GitHub Actions workflow boots the image in QEMU ARM and exercises the pointer, app launcher, Calculator (`7 + 2 = 9`), Notes persistence (`HELLO`), Files, Clock, System, the guest TCP probe, and verified HTTPS text fetch. It captures nine 960×480 screenshots and refreshes image checksums after the guest writes its test data.

This remains a single-process, full-screen desktop without overlapping windows or a compositor. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
