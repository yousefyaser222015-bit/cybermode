# Cybermode Lite Desktop — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## Included apps

- Notes with automatic saving to `/storage/data/notes.txt`.
- Four-function Calculator with pointer and keyboard input.
- Files view for `/storage/data`.
- Africa/Cairo Clock with UTC comparison.
- System information page.
- An HTTPS text browser with URL entry, basic HTML-to-text conversion, scrolling, and certificate-chain, hostname, and date validation.

## HTTPS browser scope and verification

The Web tile accepts an HTTPS URL or hostname, resolves IPv4 addresses through QEMU user networking DNS at `10.0.2.3`, validates TLS with SNI against the embedded ISRG Root X1, and converts basic HTML into readable text. It supports keyboard input and scrolling. It does not execute JavaScript, render CSS or images, follow links or redirects, support IPv6, or trust roots other than ISRG Root X1.

[GitHub Actions run 49138225784](https://github.com/yousefyaser222015-bit/cybermode/actions/runs/49138225784) successfully fetched the expected public page text from inside QEMU via guest DNS (`10.0.2.3`), and the local HTTPS fixture passed. That run predates the interactive browser implementation. The updated QEMU workflow now types the public HTTPS URL into Web and requires a successful guest-side browser fetch; this newer path still needs a successful Actions run to be considered verified.

## Verification

The earlier GitHub Actions run built OpenHarmony ARM, booted it in QEMU, and passed the desktop and app checks: Calculator (`7 + 2 = 9`), Notes persistence (`HELLO`), Files, Clock, System, the guest TCP probe, and both local and public HTTPS tests. It captured nine full-size 960×480 screenshots and refreshed image checksums after the guest wrote its test data. Release publishing was disabled for that run.

This remains a single-process, full-screen desktop without overlapping windows or a compositor. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
