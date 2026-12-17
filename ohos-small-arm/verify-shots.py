#!/usr/bin/env python3
"""Check that QEMU produced distinct, full-size screenshots of the desktop and apps."""
from pathlib import Path
import sys
from PIL import Image, ImageChops

EXPECTED = (
    "01-desktop.png",
    "02-startmenu.png",
    "03-notes-long.png",
    "04-notes-big.png",
    "05-window-dragged.png",
    "06-window-clamped.png",
    "07-desktop-closed.png",
    "08-calculator.png",
    "09-calculator-result.png",
    "10-files.png",
    "11-files-preview.png",
    "12-files-list.png",
    "13-files-dir.png",
    "14-clock.png",
    "15-system.png",
    "16-settings.png",
    "17-settings-changed.png",
    "18-desktop-amber.png",
    "19-reboot-desktop.png",
    "20-notes-dock.png",
    "21-minimized.png",
    "22-maximized.png",
    "23-after-exit.png",
    "24-multi-window.png",
    "25-notes-raised.png",
    "26-start-search.png",
    "27-search-clock.png",
    "28-desktop-clean.png",
    "28b-mouse-sweep.png",
    "29-terminal.png",
    "29b-terminal-https.png",
    "30-browser.png",
    "30b-browser-web.png",
    "30c-browser-https.png",
    "31-calendar.png",
    "32-tasks.png",
    "33-connectivity.png",
    "34-hap-info.png",
    "34b-cmap-info.png",
)

# Frames that legitimately look like the desktop: they are the proof that a window
# closed, so they must not be required to differ from it.
DESKTOP_LIKE = {
    "01-desktop.png",
    "07-desktop-closed.png",
    "18-desktop-amber.png",
    "19-reboot-desktop.png",
    "21-minimized.png",
    "23-after-exit.png",
    "28-desktop-clean.png",
    "28b-mouse-sweep.png",
}


def main(directory: str) -> int:
    root = Path(directory)
    images = {}
    for name in EXPECTED:
        path = root / name
        if not path.is_file() or path.stat().st_size < 2_000:
            raise SystemExit(f"missing or too-small screenshot: {path}")
        image = Image.open(path).convert("RGB")
        if image.size != (960, 480):
            raise SystemExit(f"unexpected resolution for {name}: {image.size}")
        if len(image.getcolors(960 * 480) or []) < 6:
            raise SystemExit(f"screenshot appears blank: {name}")
        near_black = sum(
            1 for r, g, b in image.getdata() if r < 16 and g < 24 and b < 32
        )
        if near_black > 960 * 480 // 10:
            raise SystemExit(
                f"screenshot has black gaps: {name} ({near_black} near-black pixels)"
            )
        images[name] = image

    desktop = images["01-desktop.png"]
    for name, image in images.items():
        if name in DESKTOP_LIKE:
            continue
        changed = ImageChops.difference(desktop, image).convert("L").point(lambda p: 255 if p > 20 else 0)
        changed_pixels = sum(changed.histogram()[1:])
        if changed_pixels < 2_000:
            raise SystemExit(f"screen did not visibly change from desktop: {name}")
    print(f"verified {len(images)} distinct 960x480 QEMU screenshots")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "/tmp/shots"))
