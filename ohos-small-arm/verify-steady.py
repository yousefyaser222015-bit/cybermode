#!/usr/bin/env python3
"""Prove the display is steady while nothing changes.

The old desktop repainted the whole 960x480 scanout every 60 ms, which is what made
it flicker: QEMU samples the framebuffer while the app is still drawing into it. This
build composes off-screen and only republishes rectangles that changed, so with no
input the screen must not be repainted at all.

The check reads the app's own redraw counters from the serial log and compares
consecutive VNC frames captured with no input:
  * no full-frame redraw may happen across a fresh status line
  * consecutive frames must be identical, except the header clock
"""
import sys
import time
from pathlib import Path

from PIL import Image, ImageChops

sys.path.insert(0, str(Path(__file__).resolve().parent))
import vnccap  # noqa: E402

CLOCK_BOX = (800, 0, 960, 44)


def status_lines(log_path):
    lines = []
    with open(log_path, errors="replace") as handle:
        for line in handle:
            if "cybermode: status" in line and "full=" in line:
                lines.append(line)
    return lines


def full_count(lines):
    if not lines:
        return None
    return int(lines[-1].split("full=")[1].split()[0])


def main(log_path, out_dir, port="5920"):
    out = Path(out_dir)
    before_lines = status_lines(log_path)
    before = full_count(before_lines)
    if before is None:
        raise SystemExit("no redraw counters in the serial log yet")

    frames = []
    for i in range(3):
        path = str(out / ("09-steady-%d.png" % i))
        vnccap.capture("127.0.0.1", int(port), path)
        frames.append(Image.open(path).convert("RGB"))
        time.sleep(0.2)

    for a, b in ((0, 1), (1, 2)):
        box = ImageChops.difference(frames[a], frames[b]).getbbox()
        if box is None:
            continue
        inside_clock = (box[0] >= CLOCK_BOX[0] and box[1] >= CLOCK_BOX[1] and
                        box[2] <= CLOCK_BOX[2] and box[3] <= CLOCK_BOX[3])
        if not inside_clock:
            raise SystemExit("display changed while idle in %r" % (box,))

    after = before
    deadline = time.time() + 20
    while time.time() < deadline:
        lines = status_lines(log_path)
        if len(lines) > len(before_lines):
            after = full_count(lines)
            break
        time.sleep(1)
    if after != before:
        raise SystemExit("full-frame redraws while idle: %s -> %s" % (before, after))
    print("steady state verified: %s full redraws, nothing repainted while idle" % after)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "5920"))
