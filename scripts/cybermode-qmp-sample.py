#!/usr/bin/env python3
"""Sample a running QEMU guest over QMP and detect when the desktop appears.

Writes shots as PNG into the output directory, prints progress, and exits with a
JSON result on the last line:
  {"config": ..., "time_to_ui": <seconds|null>, "frames": n, "peak_score": x}
Detection: fraction of pixels that are clearly coloured (saturated), which is
~0.9 for the Cybermode wallpaper, ~0.05 for the GRUB menu and ~0.02 for a text
console.
"""
import json, os, socket, struct, sys, time, zlib

def ppm_to_png(src, dst):
    data = open(src, "rb").read()
    parts, i = [], 0
    while len(parts) < 4:
        while data[i:i+1].isspace():
            i += 1
        if data[i:i+1] == b"#":
            while data[i:i+1] != b"\n":
                i += 1
            continue
        j = i
        while not data[j:j+1].isspace():
            j += 1
        parts.append(data[i:j]); i = j
    i += 1
    w, h = int(parts[1]), int(parts[2])
    px = data[i:i + w*h*3]
    raw = b"".join(b"\x00" + px[y*w*3:(y+1)*w*3] for y in range(h))
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(raw, 6))
           + chunk(b"IEND", b""))
    open(dst, "wb").write(png)

def score_ppm(path):
    data = open(path, "rb").read()
    parts, i = [], 0
    while len(parts) < 4:
        while data[i:i+1].isspace():
            i += 1
        if data[i:i+1] == b"#":
            while data[i:i+1] != b"\n":
                i += 1
            continue
        j = i
        while not data[j:j+1].isspace():
            j += 1
        parts.append(data[i:j]); i = j
    i += 1
    w, h = int(parts[1]), int(parts[2])
    px = data[i:i + w*h*3]
    n = w * h
    colorful = 0
    step = 4
    total = 0
    for k in range(0, n, step):
        r, g, b = px[k*3], px[k*3+1], px[k*3+2]
        mx, mn = max(r, g, b), min(r, g, b)
        if mx > 40 and (mx - mn) > 30:
            colorful += 1
        total += 1
    return colorful / max(total, 1)


def ppm_size(path):
    data = open(path, "rb").read()
    parts, i = [], 0
    while len(parts) < 4:
        while data[i:i+1].isspace():
            i += 1
        if data[i:i+1] == b"#":
            while data[i:i+1] != b"\n":
                i += 1
            continue
        j = i
        while not data[j:j+1].isspace():
            j += 1
        parts.append(data[i:j]); i = j
    return int(parts[1]), int(parts[2]), i + 1

def diff_ratio(a, b):
    """Fraction of sampled pixels that differ between two PPM frames."""
    wa, ha, oa = ppm_size(a); wb, hb, ob = ppm_size(b)
    if (wa, ha) != (wb, hb):
        return 1.0
    da = open(a, "rb").read()[oa:oa + wa*ha*3]
    db = open(b, "rb").read()[ob:ob + wb*hb*3]
    n = wa * ha
    diff = 0; total = 0
    for k in range(0, n, 8):
        if abs(da[k*3] - db[k*3]) + abs(da[k*3+1] - db[k*3+1]) + abs(da[k*3+2] - db[k*3+2]) > 24:
            diff += 1
        total += 1
    return diff / max(total, 1)

def pointer(cmd, x, y, w=1280, h=800):
    """Move the emulated tablet pointer to (x, y) in guest pixels."""
    cmd({"execute": "input-send-event", "arguments": {"events": [
        {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / w)}},
        {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / h)}},
    ]}})

def click(cmd):
    cmd({"execute": "input-send-event", "arguments": {"events": [
        {"type": "btn", "data": {"down": True, "button": "left"}},
        {"type": "btn", "data": {"down": False, "button": "left"}},
    ]}})

def main():
    sock_path, out, config, minutes, interval = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4]), float(sys.argv[5])
    os.makedirs(out, exist_ok=True)
    s = socket.socket(socket.AF_UNIX); s.settimeout(30); s.connect(sock_path)
    f = s.makefile("rwb")

    def cmd(c, timeout=90):
        try:
            f.write((json.dumps(c) + "\n").encode()); f.flush()
        except Exception as e:
            print("[bench] qmp write failed: %s" % e, flush=True); return None
        t0 = time.time()
        while time.time() - t0 < timeout:
            try:
                line = f.readline()
            except Exception:
                return None
            if not line:
                return None
            try:
                o = json.loads(line)
            except Exception:
                continue
            if "event" in o:
                continue
            return o
        return None

    cmd({"execute": "qmp_capabilities"})
    t0 = time.time()
    deadline = t0 + minutes * 60
    n = 0
    peak = 0.0
    time_to_ui = None
    keep = []
    clickinfo = {}
    while time.time() < deadline:
        time.sleep(interval)
        n += 1
        ppm = os.path.join(out, "frame-%03d.ppm" % n)
        cmd({"execute": "screendump", "arguments": {"filename": ppm}})
        time.sleep(1.0)  # screendump is asynchronous
        if not os.path.exists(ppm):
            print("[bench] frame %d missing" % n, flush=True)
            continue
        try:
            sc = score_ppm(ppm)
        except Exception as e:
            print("[bench] frame %d unreadable: %s" % (n, e), flush=True)
            continue
        el = int(time.time() - t0)
        peak = max(peak, sc)
        print("[bench] %s frame %d t+%ds score %.3f" % (config, n, el, sc), flush=True)
        png = os.path.join(out, "frame-%03d.png" % n)
        if n <= 2 or sc > 0.45:
            ppm_to_png(ppm, png)
            keep.append(png)
        if sc > 0.45 and time_to_ui is None:
            time_to_ui = el
            print("[bench] %s DESKTOP at t+%ds" % (config, el), flush=True)
            # a few settled frames after the desktop appears, then stop
            for extra in range(4):
                time.sleep(interval)
                n += 1
                p2 = os.path.join(out, "frame-%03d.ppm" % n)
                cmd({"execute": "screendump", "arguments": {"filename": p2}})
                time.sleep(1.0)
                if os.path.exists(p2):
                    try:
                        sc2 = score_ppm(p2)
                    except Exception:
                        sc2 = 0
                    print("[bench] %s frame %d t+%ds score %.3f" % (config, n, int(time.time() - t0), sc2), flush=True)
                    ppm_to_png(p2, os.path.join(out, "frame-%03d.png" % n))
                    keep.append(os.path.join(out, "frame-%03d.png" % n))
            # mouse proof: two probes. A click on the status bar should open the
            # notification panel, and a click on the dock icon should open an app.
            clickinfo = {}
            if time_to_ui is not None:
                def tap(x, y):
                    cmd({"execute": "input-send-event", "arguments": {"events": [
                        {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / 1280)}},
                        {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / 800)}},
                        {"type": "btn", "data": {"down": True, "button": "left"}},
                    ]}})
                    time.sleep(0.25)
                    cmd({"execute": "input-send-event", "arguments": {"events": [
                        {"type": "btn", "data": {"down": False, "button": "left"}},
                    ]}})

                before = os.path.join(out, "frame-%03d.ppm" % n)
                probes = [("status_bar", 640, 18), ("dock_note", 582, 730)]
                clickinfo = {}
                for name, x, y in probes:
                    tap(x, y)
                    hit = None
                    for attempt in range(3):
                        time.sleep(8.0)
                        n += 1
                        shot = os.path.join(out, "frame-%03d.ppm" % n)
                        cmd({"execute": "screendump", "arguments": {"filename": shot}})
                        time.sleep(1.5)
                        if not os.path.exists(shot):
                            continue
                        r = diff_ratio(before, shot)
                        print("[bench] %s probe %s t+%ds: %.3f of the screen changed"
                              % (config, name, int(time.time() - t0), r), flush=True)
                        if r > 0.02:
                            png = os.path.join(out, "frame-%03d-%s.png" % (n, name))
                            ppm_to_png(shot, png)
                            keep.append(png)
                            hit = {"changed_fraction": round(r, 4), "seconds": 8 * (attempt + 1)}
                            break
                    clickinfo[name] = hit or {"changed_fraction": 0.0, "seconds": None}
                    # close whatever opened before the next probe
                    if hit:
                        tap(x, y)
                        time.sleep(4.0)
            break
        os.remove(ppm)
    cmd({"execute": "quit"})
    print(json.dumps({"config": config, "time_to_ui": time_to_ui, "frames": n, "peak_score": round(peak, 3),
                      "mouse": clickinfo, "kept": [os.path.basename(p) for p in keep]}))

main()
