#!/usr/bin/env python3
"""Build the OpenHarmony small-system mmc image without root.

The kernel ignores any on-disk partition table: `AddEmmcParts()` in
`fs/rootfs/los_rootfs.c` re-registers the disk from the bootargs, so what matters is
the geometry that code computes:

  root      = rootaddr                        rootsize   -> /dev/mmcblk0p0
  storage   = useraddr                        usersize   -> /dev/mmcblk0p1
  userdata  = useraddr + usersize             rest       -> /dev/mmcblk0p2

With `bootargs=root=emmc fstype=vfat rootaddr=10M rootsize=20M useraddr=30M usersize=50M`
that is root at 10 MiB (20 MiB), storage at 30 MiB (50 MiB), userdata at 80 MiB (20 MiB).
All three must be formatted: the driver cannot format userdata itself, it reports
"Bind method failed: -95" and then "mount rootfs error!". An MBR with the same geometry
is written as well so host tools see the same picture.

Usage: mkimg.py OUT.img ROOTFS_DIR [USERFS_DIR] [USERDATA_DIR] [BOOTARGS]
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

from pyfatfs.PyFatFS import PyFatFS

SECTOR = 512
MIB = 1024 * 1024

ROOT_OFF, ROOT_SIZE = 10 * MIB, 20 * MIB
USER_OFF, USER_SIZE = 30 * MIB, 50 * MIB
USERDATA_OFF, USERDATA_SIZE = 80 * MIB, 20 * MIB
TOTAL = 100 * MIB

DEFAULT_BOOTARGS = (
    "bootargs=root=emmc fstype=vfat rootaddr=10M rootsize=20M useraddr=30M usersize=50M"
)


def make_fat(path, size_bytes, srcdir, label):
    with open(path, "wb") as f:
        f.truncate(size_bytes)
    for bits in ("16", None):
        cmd = ["mkfs.vfat"] + (["-F", bits] if bits else []) + ["-n", label, path]
        if subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            break
    else:
        raise SystemExit("mkfs.vfat failed on %s" % path)
    if not srcdir or not os.path.isdir(srcdir):
        return
    fs = PyFatFS(path)

    def walk(local, remote):
        for name in sorted(os.listdir(local)):
            lp = os.path.join(local, name)
            rp = remote.rstrip("/") + "/" + name
            if os.path.isdir(lp):
                try:
                    fs.makedirs(rp)
                except Exception:
                    pass
                walk(lp, rp)
            elif os.path.isfile(lp) and not os.path.islink(lp):
                try:
                    with open(lp, "rb") as src, fs.open(rp, "wb") as dst:
                        shutil.copyfileobj(src, dst)
                except Exception as e:
                    print("skip", rp, e)

    walk(srcdir, "/")
    fs.close()


def write_mbr(img, parts):
    mbr = bytearray(SECTOR)
    for i, (start, count, ptype) in enumerate(parts[:4]):
        off = 446 + i * 16
        mbr[off] = 0x00
        mbr[off + 1:off + 4] = bytes([0xFE, 0xFF, 0xFF])
        mbr[off + 4] = ptype
        mbr[off + 5:off + 8] = bytes([0xFE, 0xFF, 0xFF])
        mbr[off + 8:off + 12] = struct.pack("<I", start)
        mbr[off + 12:off + 16] = struct.pack("<I", count)
    mbr[510] = 0x55
    mbr[511] = 0xAA
    with open(img, "r+b") as f:
        f.write(mbr)


def main():
    out = sys.argv[1]
    rootfs_dir = sys.argv[2]
    userfs_dir = sys.argv[3] if len(sys.argv) > 3 else None
    userdata_dir = sys.argv[4] if len(sys.argv) > 4 else None
    bootargs = sys.argv[5] if len(sys.argv) > 5 else DEFAULT_BOOTARGS

    tmp = tempfile.mkdtemp()
    make_fat(os.path.join(tmp, "root.img"), ROOT_SIZE, rootfs_dir, "ROOT")
    make_fat(os.path.join(tmp, "user.img"), USER_SIZE, userfs_dir, "USER")
    make_fat(os.path.join(tmp, "userdata.img"), USERDATA_SIZE, userdata_dir, "USERDATA")

    with open(out, "wb") as f:
        f.truncate(TOTAL)
    with open(out, "r+b") as f:
        f.seek(ROOT_OFF)
        f.write(open(os.path.join(tmp, "root.img"), "rb").read())
        f.seek(USER_OFF)
        f.write(open(os.path.join(tmp, "user.img"), "rb").read())
        f.seek(USERDATA_OFF)
        f.write(open(os.path.join(tmp, "userdata.img"), "rb").read())
        f.seek(512 * 1024)
        f.write(bootargs.encode() + b"\0")
    write_mbr(out, [
        (ROOT_OFF // SECTOR, ROOT_SIZE // SECTOR, 0x0C),
        (USER_OFF // SECTOR, USER_SIZE // SECTOR, 0x0C),
        (USERDATA_OFF // SECTOR, USERDATA_SIZE // SECTOR, 0x0C),
    ])
    print("wrote %s: %d MiB, root %d MiB @10M, storage %d MiB @30M, userdata %d MiB @80M" % (
        out, TOTAL // MIB, ROOT_SIZE // MIB, USER_SIZE // MIB, USERDATA_SIZE // MIB))
    shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
