# Cybermode Lite Desktop V5 — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## What changed in V5

**Files browses folders.** The Files app now opens directories instead of only listing `/storage/data`. It shows the current path in the panel header, keeps a `..` row at the top of every folder, marks directories and files with different icons, and shows a file's size on the right. Entering a folder and going back up both work with the pointer and with Enter/Escape.

**A real icon interface.** The desktop is a launcher of five drawn app icons — Notes, Calculator, Files, Clock, System — with a status bar, a quick-facts strip and a dock that highlights the open app. Each app screen has a title bar, a framed content panel and a hint line. Every icon and glyph is drawn from primitives, so the build still carries no image assets and no font.

**The flicker is gone, and it was a real defect.** The earlier build drew straight into the mapped scanout and repainted the whole 960×480 frame every 60 ms. QEMU samples that memory while the app is still writing, so the display showed partially drawn frames. The app now composes each frame in an off-screen buffer and publishes only finished rectangles to the framebuffer; the visible framebuffer is never cleared, and nothing is repainted while the screen is idle. The QEMU test proves it: consecutive idle frames must be byte-identical and the full-redraw counter must not move.

**Smaller fixes.** The Files list is sorted (directories first) so its order no longer depends on the filesystem; the Clock app has an analog face with hands driven by the PL031 time; the calculator and file screens report byte counts; the dock and the System page now say V5 so the running image and the release tag agree.

## Included apps

- Notes with automatic saving to `/storage/data/notes.txt`.
- Four-function Calculator with pointer and keyboard input.
- Files browser for `/storage/data` with folder navigation and read-only text previews up to 2 KB.
- Africa/Cairo Clock with UTC comparison and an analog face.
- System information page.

## Verification

The GitHub Actions QEMU test boots the ARM image and drives it through the real input path: Calculator (`7 + 2 = 9`), Notes persistence (`HELLO`), Files list, Files text preview, entering a folder and coming back up, Clock, and System. It captures nine 960×480 screenshots, verifies they are full-size, nonblank and visibly distinct, then captures three idle frames and checks that the display is not being repainted.

This is a single-process, full-screen desktop without overlapping windows or a compositor. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
