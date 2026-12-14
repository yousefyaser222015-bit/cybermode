#!/usr/bin/env python3
"""Check that QEMU produced distinct, full-size screenshots of the desktop and apps."""
from pathlib import Path
import sys
from PIL import Image, ImageChops

EXPECTED = (
    "01-desktop.png",
    "02-calculator.png",
    "03-calculator-result.png",
    "04-notes.png",
    "05-files.png",
    "06-files-preview.png",
    "07-files-dir.png",
    "08-clock.png",
    "09-system.png",
    "10-notes-long.png",
    "11-notes-big.png",
)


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
        images[name] = image

    desktop = images[EXPECTED[0]]
    for name, image in list(images.items())[1:]:
        changed = ImageChops.difference(desktop, image).convert("L").point(lambda p: 255 if p > 20 else 0)
        changed_pixels = sum(changed.histogram()[1:])
        if changed_pixels < 2_000:
            raise SystemExit(f"screen did not visibly change from desktop: {name}")
    print(f"verified {len(images)} distinct 960x480 QEMU screenshots")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "/tmp/shots"))
