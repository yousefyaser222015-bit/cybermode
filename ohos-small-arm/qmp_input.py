#!/usr/bin/env python3
"""Drive QEMU input through QMP so a headless run can prove pointer, click and key.

QEMU must be started with `-qmp unix:/tmp/qmp.sock,server,nowait`.

  qmp_input.py move X_FRAC Y_FRAC     absolute pointer, 0.0-1.0
  qmp_input.py tap X_FRAC Y_FRAC      move and left-click
  qmp_input.py click                  left button press and release
  qmp_input.py key QCODE              one key press and release, e.g. 2 or esc
  qmp_input.py type TEXT              type ASCII letters, digits, space, or punctuation
  qmp_input.py drag X0 Y0 X1 Y1       press at X0,Y0, move in steps, release at X1,Y1
  qmp_input.py reset                  system_reset, a real reboot of the guest
"""
import json
import socket
import sys
import time

SOCK = "/tmp/qmp.sock"


def connect():
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(10)
    s.connect(SOCK)
    read_reply(s)
    s.sendall(json.dumps({"execute": "qmp_capabilities"}).encode() + b"\n")
    read_reply(s)
    return s


def read_reply(s):
    buf = b""
    while b"\n" not in buf:
        chunk = s.recv(4096)
        if not chunk:
            break
        buf += chunk
    return buf


def send(s, obj):
    s.sendall(json.dumps(obj).encode() + b"\n")
    reply = read_reply(s)
    try:
        result = json.loads(reply)
    except (TypeError, ValueError):
        raise RuntimeError("invalid QMP reply: %r" % reply)
    if "error" in result:
        raise RuntimeError("QMP command failed: %s" % result["error"])
    return reply


def move(s, fx, fy):
    ev = [
        {"type": "abs", "data": {"axis": "x", "value": int(max(0.0, min(1.0, fx)) * 0x7FFF)}},
        {"type": "abs", "data": {"axis": "y", "value": int(max(0.0, min(1.0, fy)) * 0x7FFF)}},
    ]
    send(s, {"execute": "input-send-event", "arguments": {"events": ev}})


def button(s, down):
    send(s, {"execute": "input-send-event",
             "arguments": {"events": [{"type": "btn", "data": {"down": down, "button": "left"}}]}})


def key_state(s, qcode, down):
    send(s, {"execute": "input-send-event",
             "arguments": {"events": [
                 {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": qcode}}}]}})


def key(s, qcode):
    key_state(s, qcode, True)
    time.sleep(0.1)
    key_state(s, qcode, False)
    time.sleep(0.1)


def tap(s, fx, fy):
    move(s, fx, fy)
    time.sleep(0.1)
    button(s, True)
    time.sleep(0.1)
    button(s, False)


# Characters that need their own QMP qcode instead of the letter/digit name.
KEYMAP = {
    " ": "spc",
    "-": "minus",
    ".": "dot",
    "/": "slash",
    ";": "semicolon",
    "=": "equal",
    ",": "comma",
    "'": "apostrophe",
    "[": "bracket_left",
    "]": "bracket_right",
    "\\": "backslash",
    "`": "grave_accent",
    "\n": "enter",
}

# Characters typed by holding shift over another key, as the guest keymap reads them.
SHIFTED = {
    "_": "minus",
    "+": "equal",
    ":": "semicolon",
    '"': "apostrophe",
    "{": "bracket_left",
    "}": "bracket_right",
    "|": "backslash",
    "~": "grave_accent",
    "<": "comma",
    ">": "dot",
    "?": "slash",
}


def char_qcode(ch):
    """Return (qcode, needs_shift) for one character, or raise ValueError."""
    if ch.isalpha() or ch.isdigit():
        return ch.lower(), False
    if ch in KEYMAP:
        return KEYMAP[ch], False
    if ch in SHIFTED:
        return SHIFTED[ch], True
    raise ValueError("unsupported character: %r" % ch)


def type_text(s, text):
    for ch in text:
        qcode, shifted = char_qcode(ch)
        if shifted:
            key_state(s, "shift", True)
            try:
                key(s, qcode)
            finally:
                key_state(s, "shift", False)
        else:
            key(s, qcode)

def drag(s, x0, y0, x1, y1, steps=12):
    """Hold the left button and move the pointer, so the app sees one continuous drag."""
    move(s, x0, y0)
    time.sleep(0.4)
    button(s, True)
    time.sleep(0.5)
    for i in range(1, steps + 1):
        t = float(i) / steps
        move(s, x0 + (x1 - x0) * t, y0 + (y1 - y0) * t)
        time.sleep(0.12)
    time.sleep(0.5)
    button(s, False)
    time.sleep(0.3)


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    s = connect()
    if cmd == "move":
        move(s, float(sys.argv[2]), float(sys.argv[3]))
    elif cmd == "tap":
        tap(s, float(sys.argv[2]), float(sys.argv[3]))
    elif cmd == "click":
        button(s, True)
        time.sleep(0.2)
        button(s, False)
    elif cmd == "drag":
        drag(s, float(sys.argv[2]), float(sys.argv[3]), float(sys.argv[4]), float(sys.argv[5]))
    elif cmd == "reset":
        # no reply is read: the guest reboots underneath the QMP socket
        s.sendall(json.dumps({"execute": "system_reset"}).encode() + b"\n")
    elif cmd == "key":
        key(s, sys.argv[2])
    elif cmd == "type":
        type_text(s, sys.argv[2])
    else:
        print(__doc__)
        s.close()
        return 1
    s.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
