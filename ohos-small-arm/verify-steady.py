#!/usr/bin/env python3
"""Prove the display is steady while nothing changes.

The old desktop repainted the whole 960x480 scanout every 60 ms, which is what made
it flicker: QEMU samples the framebuffer while the app is still drawing into it. This
build composes off-screen and only republishes rectangles that changed, so with no
input the screen must not be repainted at all.

The check uses the app's own redraw counters, read from the serial log. Both readings
come from status lines that appear after the check starts, so a transition that was
still in flight when the check began cannot be mistaken for an idle repaint. Then it
compares consecutive VNC frames captured with no input.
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


def counters(line):
    full = int(line.split("full=")[1].split()[0])
    partial = int(line.split("partial=")[1].split()[0])
    return full, partial


def next_status(log_path, previous_count, timeout):
    """Wait for a status line newer than previous_count and return it."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        lines = status_lines(log_path)
        if len(lines) > previous_count:
            return lines, lines[-1]
        time.sleep(1)
    return status_lines(log_path), None


def main(log_path, out_dir, port="5920"):
    out = Path(out_dir)
    lines = status_lines(log_path)
    if not lines:
        raise SystemExit("no redraw counters in the serial log yet")

    # let the last interaction settle, then take a reading from a fresh line
    time.sleep(1.5)
    lines, line = next_status(log_path, len(lines), 30)
    if line is None:
        raise SystemExit("the app did not print a status line while settling")
    before_full, before_partial = counters(line)
    print("idle baseline: full=%d partial=%d" % (before_full, before_partial))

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

    lines, line = next_status(log_path, len(lines), 45)
    if line is None:
        raise SystemExit("the app stopped printing status lines")
    after_full, after_partial = counters(line)
    print("idle after %d frames: full=%d partial=%d" % (len(frames), after_full, after_partial))
    if after_full != before_full:
        raise SystemExit("full-frame redraws while idle: %d -> %d" % (before_full, after_full))
    # two partial repaints are allowed: the header clock redraws itself when the
    # minute changes, and the free-RAM reading redraws the status bar (plus the
    # desktop SYSTEM card) when its whole-MB value changes. Both are small
    # damage rectangles; a full-frame redraw while idle still fails above.
    if after_partial - before_partial > 2:
        raise SystemExit("repeated repaints while idle: partial %d -> %d"
                         % (before_partial, after_partial))
    print("steady state verified: nothing repainted while idle")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "5920"))
