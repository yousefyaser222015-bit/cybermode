# Cybermode Lite Desktop V8 — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## What changed in V8

**A note is no longer capped at 1 KB.** The Notes editor held its text in a 1024-byte buffer, so a note could not grow past about a kilobyte, and a longer `notes.txt` was silently cut when it loaded. The buffer is now 8 KB, and the QEMU test types past 1 KB, captures that frame (`11-notes-big.png`), and fails the run if the note does not pass 1100 bytes. The test also checks that Files reports exactly the byte count the editor saved, so the note is proven written and read back, not just held in memory.

## What changed in V7

**The QEMU test now proves the long-note behaviour on the board.** It used to type five characters and stop, which never exercised the case the Notes panel was fixed for. The test now keeps typing until the note is longer than the panel, captures that frame (`10-notes-long.png`), and fails the run if the note did not reach fourteen wrapped lines. Ten screenshots come out of every run.

**The file preview reports its size.** Opening a text file in Files now shows how many wrapped lines the file has next to the byte count, so a long file that runs past the panel is obvious instead of looking truncated.

**Long notes stay readable.** The Notes panel used to fill from the top and drop everything past the last visible line, so a note longer than about a dozen lines disappeared below the panel while still being saved. The panel now follows the end of the note, where the caret already was, and the footer reports the line count (`LAST 13 OF 21 LINES`). Nothing else about typing changed: Enter adds a line, Backspace deletes, every keystroke autosaves.

**The System page reads the board.** It opens `/proc/uptime` when you enter the page and shows real uptime (seconds, minutes, or hours and minutes). It also tries `/proc/meminfo` for free and total memory; this LiteOS-A small image has no `meminfo`, so the page keeps the configured `1 GB` there instead of inventing a number. The fallback is what the test run shows.

**Files browses folders.** The Files app opens directories instead of only listing `/storage/data`. The panel header shows the current path, every folder gets a `..` row at the top, directories and files have different icons, and file sizes show on the right. Entering a folder and going back up work with the pointer and with Enter/Escape.

**A real icon interface.** The desktop is a launcher of five drawn app icons — Notes, Calculator, Files, Clock, System — with a status bar, a quick-facts strip and a dock that highlights the open app. Each app screen has a title bar, a framed content panel and a hint line. Every icon and glyph is drawn from primitives, so the build still carries no image assets and no font.

**The flicker is gone, and it was a real defect.** An earlier build drew straight into the mapped scanout and repainted the whole 960×480 frame every 60 ms. QEMU samples that memory while the app is still writing, so the display showed partially drawn frames. The app now composes each frame in an off-screen buffer and publishes only finished rectangles to the framebuffer; the visible framebuffer is never cleared, and nothing is repainted while the screen is idle. The QEMU test proves it: consecutive idle frames must be byte-identical and the full-redraw counter must not move.

**Smaller fixes.** The Files list is sorted (directories first) so its order no longer depends on the filesystem; the Clock app has an analog face with hands driven by the PL031 time; the calculator and file screens report byte counts; the dock and the System page now say V8 so the running image and the release tag agree.

## Included apps

- Notes with automatic saving to `/storage/data/notes.txt` (notes up to about 8 KB).
- Four-function Calculator with pointer and keyboard input.
- Files browser for `/storage/data` with folder navigation and read-only text previews up to 2 KB.
- Africa/Cairo Clock with UTC comparison and an analog face.
- System information page with live uptime.

## Verification

The GitHub Actions QEMU test boots the ARM image and drives it through the real input path: Calculator (`7 + 2 = 9`), Notes persistence (`HELLO`), a note long enough to overflow the panel, a note past 1 KB, Files list, Files text preview, entering a folder and coming back up, Clock, and System. It captures eleven 960×480 screenshots, verifies they are full-size, nonblank and visibly distinct, then captures three idle frames and checks that the display is not being repainted.

This is a single-process, full-screen desktop without overlapping windows or a compositor. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
