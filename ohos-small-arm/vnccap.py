#!/usr/bin/env python3
"""Capture a frame from a QEMU VNC server (RFB 3.8, Raw encoding)."""
import socket, struct, sys
from PIL import Image

def recvn(s, n):
    buf = b""
    while len(buf) < n:
        c = s.recv(n - len(buf))
        if not c:
            raise EOFError("vnc closed")
        buf += c
    return buf

def capture(host, port, out):
    s = socket.create_connection((host, port), timeout=20)
    ver = recvn(s, 12)
    s.sendall(b"RFB 003.008\n")
    ntypes = recvn(s, 1)[0]
    types = recvn(s, ntypes)
    if 1 not in types:
        raise RuntimeError("server does not offer security type None: %r" % (types,))
    s.sendall(bytes([1]))
    res = struct.unpack(">I", recvn(s, 4))[0]
    if res != 0:
        raise RuntimeError("security result %d" % res)
    s.sendall(bytes([1]))
    w, h = struct.unpack(">HH", recvn(s, 4))
    pf = recvn(s, 16)
    bpp, depth, bigend, truecol = pf[0], pf[1], pf[2], pf[3]
    rmax, gmax, bmax = struct.unpack(">HHH", pf[4:10])
    rsh, gsh, bsh = pf[10], pf[11], pf[12]
    nlen = struct.unpack(">I", recvn(s, 4))[0]
    recvn(s, nlen)
    s.sendall(struct.pack(">BBH", 2, 0, 1) + struct.pack(">i", 0))
    s.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, w, h))
    img = None
    coverage = None
    got = 0
    while got < 1:
        mtype = recvn(s, 1)[0]
        if mtype == 0:
            recvn(s, 1)
            nrects = struct.unpack(">H", recvn(s, 2))[0]
            if img is None:
                img = Image.new("RGB", (w, h))
                coverage = Image.new("1", (w, h), 0)
            for _ in range(nrects):
                x, y, rw, rh, enc = struct.unpack(">HHHHi", recvn(s, 12))
                if enc != 0:
                    raise RuntimeError("unexpected encoding %d" % enc)
                data = recvn(s, rw * rh * (bpp // 8))
                px = Image.frombytes("RGBA" if bpp == 32 else "RGB", (rw, rh), data,
                                     "raw", ("BGRA" if bpp == 32 else "BGR"), 0, 1) if False else None
                # manual unpack: honour pixel format
                step = bpp // 8
                rgb = bytearray(rw * rh * 3)
                for i in range(rw * rh):
                    v = int.from_bytes(data[i * step:(i + 1) * step], "big" if bigend else "little")
                    r = (v >> rsh) & rmax
                    g = (v >> gsh) & gmax
                    b = (v >> bsh) & bmax
                    rgb[i * 3] = r * 255 // rmax
                    rgb[i * 3 + 1] = g * 255 // gmax
                    rgb[i * 3 + 2] = b * 255 // bmax
                img.paste(Image.frombytes("RGB", (rw, rh), bytes(rgb)), (x, y))
                coverage.paste(1, (x, y, x + rw, y + rh))
            got += 1
        elif mtype == 1:  # SetColourMapEntries
            recvn(s, 1)
            n = struct.unpack(">H", recvn(s, 2))[0]
            recvn(s, 6 * n)
        elif mtype == 2:  # Bell
            pass
        elif mtype == 3:  # ServerCutText
            recvn(s, 3)
            n = struct.unpack(">I", recvn(s, 4))[0]
            recvn(s, n)
        else:
            raise RuntimeError("unknown server message %d" % mtype)
    s.close()
    if coverage is None or coverage.histogram()[0] != 0:
        raise RuntimeError("incomplete framebuffer update; refusing partial screenshot")
    img.save(out)
    print("saved %s %dx%d" % (out, w, h))

if __name__ == "__main__":
    capture(sys.argv[1], int(sys.argv[2]), sys.argv[3])
