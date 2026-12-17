# Cybermode V16 — https, .cmap system apps, smooth pointer, lowercase ui

- **Real HTTPS**: browser, `curl`/`wget` and `cypkg update` speak TLS
  through OpenHarmony's mbedtls with SNI and certificate verification
  against an embedded root bundle (no insecure fallback). The default
  `cypkg update` source is the GitHub index over https.
- **`.cmap` + `.hap` read only**: Files inspects both package formats
  (bounded zip parsing, manifest shown, unsafe paths flagged, nothing
  extracted or executed). Built-in system apps ship as real `.cmap`
  packages under `/system/apps` (`notes.cmap`, `browser.cmap`,
  `terminal.cmap`), discoverable from Files, the terminal (`ls
  /system/apps`, `apps`) and `file`/`stat`.
- **Smooth pointer**: the cursor is composited with save-under at
  publish time and never baked into the composed frame, so it leaves
  no trail in windows; pointer-only motion skips scene recomposition.
- **Lowercase ui** throughout (app names, logo, status, headings).
- **More unix**: `stat`, `file`, `hexdump`, `du`, `find`, `basename`,
  `dirname`; reads may enter `/system/apps`, writes stay jailed in
  `/storage/data`. Binary-safe file previews.

Boundaries: no JavaScript, no `.cmap`/`.hap` code execution or HAP
runtime, no Wi-Fi/Bluetooth radio, `su` switches the prompt only
(no real root). The surprise stays behind the v16 badge.

## previous release notes

# Cybermode V15 — real http networking, cypkg update, unix terminal, lowercase ui

V15 attaches a virtio-net card (QEMU user networking) and uses the kernel
virtnet driver plus lwIP POSIX sockets that were already in the image:

- Browser loads real `http://` pages in the background and renders their
  text; local `cybermode://` pages remain. `https://` reports the missing
  TLS library honestly.
- Terminal gains `ifconfig`, `netstat`, `ping`, `curl`, `wget` plus more
  unix commands on native POSIX calls: `mkdir`, `rmdir`, `rm`, `touch`,
  `cp`, `mv`, `head`, `tail`, `grep`, `wc`, `env`, `id`, `hostname`,
  `uptime`, `history`, `which`.
- `cypkg update` fetches a package index over HTTP, `cypkg repo` sets the
  source, and `cypkg doctor` / `cypkg fix` check and repair package paths,
  the registry and manifests from the terminal.
- Interface text is mostly lowercase now, with capitals kept for the
  wordmark and acronyms.
- QEMU command adds `-netdev user,id=net0 -device
  virtio-net-device,netdev=net0,mac=12:22:33:44:55:66`.

Boundaries: no TLS/https or JavaScript yet, no Wi-Fi/Bluetooth radio
(virtio-net is wired ethernet emulation), no HAP runtime, and `su` still
switches the prompt only. The surprise stays behind the v15 badge.

## previous release notes

# Cybermode V14 — boot splash, dark theme, Terminal, Browser, Calendar, Tasks

- **Boot splash**: Cybermode logo with staged progress (clock/storage,
  settings/apps, connectivity probe, ready) for about a second, then the
  desktop. Published as finished rectangles like every frame; no flicker.
- **Familiar dark theme**: graphite greys with Windows-blue accent instead of
  the navy/teal palette, closer to Windows 11 Dark / GNOME Adwaita Dark.
- **Straight, even type**: one advance per size, one baseline (descenders for
  g/j/p/q/y), full symbol set for terminal and addresses, vertically centred
  button text everywhere.
- **Ten built-in apps**: Notes, Calculator, Files, Clock, System, Settings,
  plus new Terminal, Browser, Calendar and Tasks. Dock at the bottom with ten
  slots, 5x2 START grid, six pinned desktop shortcuts, keys 1-0.
- **Terminal**: Unix-style commands on the real local filesystem — help, ls,
  cd, pwd, cat, echo, clear, uname, ps, free, df, date, whoami, su, exit,
  apps — with history (up/down), Ctrl+C/Ctrl+L and scrolling. `su` switches
  the prompt to root (simulated; uid unchanged, and it says so).
- **cypkg**: local package manager — list/info/install/remove of data
  bundles, registry and manifests persisted in `/storage/data`.
- **Browser**: offline `cybermode://` page viewer with address bar, back/
  forward/home, clickable links and an explicit offline page for web URLs.
- **Calendar** month view and **Tasks** persistent to-do list.
- **Connectivity settings**: Wi-Fi/Bluetooth preference toggles saved across
  reboot, with a hardware probe that honestly reports no radio/controller
  in this image (QEMU attaches no NIC or radio). Nothing connects yet.
- **.hap support (preparatory)**: Files recognises `.hap`, shows package
  info and ZIP entries, and INSTALL copies + registers it. No HAP runtime,
  ability loader or signature check exists in this image; packages do not
  execute. A demo.hap is seeded on first boot so this can be tried at once.
- Multitasking, overlapping windows, damage-driven repaint and silent idle
  are unchanged; the surprise stays behind the V14 badge.

Limits, unchanged and explicit: no guest networking, Wi-Fi, Bluetooth,
Internet, DNS, JavaScript, ArkUI/WebView, HAP execution, system shell, real
root, Arabic text shaping, host clipboard or sound.


V13 turns the single visible window into a real multitasking desktop and
fixes the black gaps and inconsistent text reported in V12.

## Multitasking window manager

- Several app windows open on the desktop at the same time, stacked in
  z-order. Clicking a window raises and focuses it; the focused frame is
  coloured, covered windows stay intact underneath.
- Dragging the top window repaints the exposed strip from the composed
  scene, so the window below is revealed without black trails or flicker.
- Minimise reveals and focuses the next window; restore from the dock puts
  the window back on top. Maximise/restore, EXIT APP and per-app geometry
  work per window, as before.
- Windows resize by the bottom-right corner grip (down to each app's
  minimum layout size) and maximise when dropped against the top edge.
- F3 or Ctrl+Tab opens a task switcher over the visible windows; Enter or
  a click focuses the chosen one.

## No more black gaps, consistent text

- The palette is lifted from near-black to a deep HarmonyOS-like blue;
  measured near-black pixels fell from about 65% of a window frame in V12
  to under 1%.
- Shadows are translucent rounded layers instead of solid black slabs,
  glass panels blend only inside their rounded shape, and title-bar
  gradients are clipped to the rounded frame, so panel corners no longer
  show dark square gaps.
- The font gained real lowercase glyphs and punctuation, body text uses one
  consistent spacing, and dim text is bright enough to read.

## Daily-use additions

- START search: type to filter the launcher, Enter opens the first match.
- Toast notifications confirm actions such as saved settings.
- Calculator decimal point (on-screen key and keyboard) and backspace.
- Files lists up to 32 entries with PgUp/PgDn and wheel scrolling, and
  text previews scroll too.
- Input: a key queue with key repeat (holding Backspace keeps deleting),
  Ctrl/Alt tracking, and mouse-wheel events.
- The Clock app's right panel now shows real UTC instead of Cairo time
  under a UTC label.
- The V12 idle-repaint fix is included: with no input nothing repaints
  unless a displayed value changes, and then only its rectangle.

Still honest limits: no browser, no network, no Arabic text shaping, no
host clipboard or sound, and app layouts keep a minimum window size.
The six apps, 960x480 framebuffer and OpenHarmony Small / LiteOS-A base
are unchanged, and the build reuses the existing Actions cache.


This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## What changed in V12

**A real window manager.** Every window now has three large controls — minimise, maximise/restore and close — plus a labelled red **EXIT APP** button in the footer. Minimised apps stay running in the dock with a hollow indicator; clicking them restores the window with its content, position and size intact. Maximised windows fill the desktop between the status bar and the dock and restore to their previous geometry. Switching apps keeps the previous app running. F1 minimises, F2 maximises, ESC closes.

**A dock and a launcher grid.** The taskbar is now a glass dock with one slot per app, running/minimised/active indicators and hover labels. START opens a glass panel with a user/system card and a 3x2 grid of large app tiles. All six apps also have desktop shortcut cards.

**Glass desktop.** Gradient wallpaper with colour glows, translucent glass panels (alpha-blended in the off-screen frame), a hero panel, live system/display/input widgets, a window-controls guide on the desktop, and a status bar showing free RAM from `/proc/meminfo` and the running-app count. Window opening and the launcher slide in with a short off-screen-composed transition; hover/press damage tracking from V11 is unchanged, so the display still does not flicker and idle frames repaint nothing unless a displayed value (the clock minute or the whole-MB free-RAM reading) actually changes, and then only its own rectangle.

**Colour fix.** The gradient and blend helpers extracted red and blue from the wrong bytes of `0x00RRGGBB`, so every gradient and glass panel rendered brown instead of blue. V12 extracts channels correctly.

**App polish.** Notes gained line numbers and a margin rule with wrapping that fits the window; calculator keys size to the window height; the Clock face centres and grows in a maximised window; System rows spread over taller windows. No browser was added. The QEMU test now captures twenty-three screenshots and proves minimise, dock restore, maximise, size restore and EXIT APP with the pointer alone, on a copy of the disk image so the shipped image stays clean.

# Cybermode Lite Desktop V11 — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## What changed in V11

**Hover no longer repaints the whole screen.** Composition was already off-screen, so the desktop did not flicker, but every hover or press change still recomposed and republished the entire 960×480 frame. Under TCG that made the pointer feel heavy while crossing the desktop. V11 repaints only the rectangle of the control the pointer left and the one it entered, and coalesces touching dirty rectangles into a single publish. The idle proof is unchanged: with no input nothing repaints, and the QEMU steady-state check still requires identical frames and a still full-redraw counter.

**Every app has an identity colour and an icon tile.** Notes, Calculator, Files, Clock, System and Settings each keep the same coloured tile on the desktop shortcut cards, in the START launcher, on the taskbar chip and in the window title bar, whose accent line now uses the app colour too. Settings previously drew no icon at all; it now has a sliders glyph. Shortcut entries are proper cards with hover and pressed states instead of bare text rows.

**A static wallpaper.** Gradient, ring clusters and a dot grid, drawn from primitives with no image assets. It is a pure function of position, so a clipped partial repaint reproduces exactly the pixels it overwrites, and the decoration is skipped when the repaint rectangle cannot see it.

No browser was added, no app or layout rectangle moved, and the 960×480 framebuffer, window size and pointer-only test contract are unchanged.

# Cybermode Lite Desktop V10 — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## What changed in V10

**Windows can be dragged by their title bar.** Press the title bar and the window follows the pointer, then stays where it is dropped. It is clamped to the desktop, so it cannot be dragged off the screen edge or down under the taskbar. The title bar fills with the accent colour while it is held. A drag publishes only two rectangles to the scanout, the frame's old position and its new one, so the rest of the desktop is not repainted.

The QEMU test proves the drag on the board rather than assuming it: it grabs the title bar where the app logged the rectangle, moves the pointer in twelve steps, and releases. The run fails unless the app's own `cybermode: drag start` and `cybermode: drag end` lines show the window moved by the same distance as the pointer (60,40 in this run), and a second drag 400 px past the corner must stop at exactly `160,112`, the right and bottom limit for an 800×320 window.

**A Settings app with three toggles that really change the machine.** A sixth app in the start menu, opened like the others:

- **Accent colour**: cyan, amber or green. It re-colours the header dot and clock, the taskbar, the open-window chip, the title bar, the calculator's equals key and the start menu.
- **Clock format**: 24-hour or 12-hour. The header clock and the Clock app follow it.
- **Desktop cards**: show or hide the three quick-fact cards, which leaves the shortcut column and the date.

Every click is written to `/storage/data/settings.txt` straight away, then read back with a fresh open so the serial log shows what the file really holds, and a summary line on the page reports the live values next to a colour swatch. The test clicks the three buttons, checks `setting accent amber`, `setting clock 12`, `setting cards hidden` and the readback line, then reboots the guest for real: it stops the QEMU process and starts a fresh one on the same disk image, so the second boot is a cold boot rather than an in-place reset. (QMP `system_reset` was tried first and does not reboot this guest, the app simply keeps running, so the test no longer relies on it.) The run fails unless the second boot prints `settings loaded accent=amber clock24=0 cards=0` and the frame captured after the reboot shows the amber desktop with the cards gone. The settings file is fsynced before the reboot so the proof is about the storage partition, not the page cache.

**Nineteen frames per run**, every one captured from the running QEMU display: the desktop, the start menu, the long note, the note past 1 KB, the dragged window, the clamped window, the desktop after closing, the calculator and its result, four Files frames, Clock, System, Settings before and after the toggles, the amber desktop, and the desktop after the reboot. Flicker and idle checks still run in the same pass: idle frames must be byte-identical and the full-repaint counter must not move.

## What this is not

This is an ArkUI-inspired look drawn by the app itself, and it should not be read as ArkUI. There is no compositor, no widget toolkit, no layout engine and no GPU in this image. Windows are rectangles drawn in a single process: one window is on screen at a time, it can be dragged but not resized, stacked or re-ordered, and there is no z-order or window manager. A real ArkUI port would need the OpenHarmony graphics stack this build deliberately leaves out.

# Cybermode Lite Desktop V9 — OpenHarmony ARM QEMU

This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

## What changed in V9

**You can leave an app with the pointer alone.** Until now the only way out of a screen was ESC, which is no use over VNC where there is no keyboard. Every window now has a red X button in its title bar, drawn by the app and hit-tested like any other control, with hover and press states. A second CLOSE control sits at the right of the window's hint strip. The QEMU test closes all five apps by clicking the X and fails the run unless the app prints its own `cybermode: close <NAME>` line, so the exit is proven on the board rather than assumed.

**The desktop is now a window desktop.** The icon launcher is gone. What is there instead:

- A taskbar along the bottom with a START button, a chip for the open app, a status message and the build label.
- A START menu that lists the five apps with icons and subtitles, closes when you click outside it, and opens the app you pick.
- A desktop with a shortcut column on the left, three quick-fact cards in the middle (system, display, input), the date, and a hint line.
- Windows: drop shadow, rounded frame, title bar with app icon, name and tag, the close button, a recessed content panel, and a hint strip at the bottom.
- Hover and press states on the calculator keys, the launcher items, the desktop shortcuts, the file rows and the taskbar chip; the equals key is accent-filled.

**Motion.** Opening and closing a window changes the whole frame in one composed pass, and the pointer, the header clock and the clock app's seconds keep updating on their own without repainting anything else.

**The Clock app got an analog face**: hour ticks, hour/minute/second hands driven by the PL031, and the digital readout with UTC, offset, DST state, time source and epoch beside it.

## What this is not

This is an ArkUI-inspired look drawn by the app itself, and it should not be read as ArkUI. There is no compositor, no widget toolkit, no layout engine and no GPU in this image. Windows are rectangles drawn in a single process: one window is on screen at a time, and V9 had no dragging yet (V10 adds it), no resizing, stacking or z-order. A real ArkUI port would need the OpenHarmony graphics stack this build deliberately leaves out.

## What changed in V8

**A note is no longer capped at 1 KB.** The Notes editor held its text in a 1024-byte buffer, so a note could not grow past about a kilobyte, and a longer `notes.txt` was silently cut when it loaded. The buffer is now 8 KB, and the QEMU test types past 1 KB, captures that frame (`04-notes-big.png`), and fails the run if the note does not pass 1100 bytes. The test also checks that Files reports exactly the byte count the editor saved, so the note is proven written and read back, not just held in memory.


This build is based on OpenHarmony 5.0.3 / LiteOS-A (`qemu_small_system_demo`, board `arm_virt`). The Cybermode app renders directly to the 960×480 virtio framebuffer to keep the system small.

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

The GitHub Actions QEMU test boots the ARM image and drives it with the pointer through the real input path: START, the launcher, Notes with a note long enough to overflow the panel and then past 1 KB, the title-bar X closing every window, Calculator `3 + 4 = 7` on the on-screen keys, Files list, the saved note's preview, the LIST button, entering and leaving a folder, Clock and System, then the keyboard path (key 5, ESC). Every tap is taken from the rectangle the app logs for itself, and every window close is proven by the app's own close line. It captures fourteen 960×480 screenshots, verifies they are full-size, nonblank and visibly distinct, then captures three idle frames and checks that the display is not being repainted.

This is a single-process desktop that draws one window at a time, with no compositor and no window manager. It is designed for QEMU ARM emulation; physical ARM hardware and phone performance have not been benchmarked.
