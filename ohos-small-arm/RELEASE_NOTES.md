# Cybermode Lite Desktop — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## Included apps

- Notes with automatic saving to `/storage/data/notes.txt`.
- Four-function Calculator with pointer and keyboard input.
- Files view for `/storage/data`.
- Africa/Cairo Clock with UTC comparison.
- System information page.
- A fixed public HTTPS text probe/viewer with certificate-chain, hostname, and date validation.

## Public HTTPS test and browser limitation

The Web tile fetches the fixed URL `https://valid.x1.test-certs.letsencrypt.org/` and displays the start of its raw response text. It first resolves the hostname through QEMU user networking DNS at `10.0.2.3`; the CI runner's resolved IPv4 addresses are the fallback. TLS uses SNI, verifies the ISRG Root X1 chain and hostname, and checks certificate dates using the QEMU RTC.

[GitHub Actions run 49138225784](https://github.com/yousefyaser222015-bit/cybermode/actions/runs/49138225784) successfully fetched the expected public page text from inside QEMU via guest DNS (`10.0.2.3`). The local HTTPS fixture also passed. This validates one public HTTPS test endpoint; Web is **not a full browser**—it has no address entry, arbitrary navigation, HTML engine, page layout, scrolling, or general-purpose CA store.

## Verification

The GitHub Actions run built OpenHarmony ARM, booted it in QEMU, and passed the desktop and app checks: Calculator (`7 + 2 = 9`), Notes persistence (`HELLO`), Files, Clock, System, the guest TCP probe, and both local and public HTTPS tests. It captured nine full-size 960×480 screenshots, including the Notes and Web screens, and refreshed image checksums after the guest wrote its test data. Release publishing was disabled for this run.

This remains a single-process, full-screen desktop without overlapping windows or a compositor. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
