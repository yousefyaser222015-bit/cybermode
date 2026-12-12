#!/usr/bin/env python3
"""Build the OpenHarmony small-system mmc image without root.

Mirrors vendor/ohemu/qemu_small_system_demo/qemu_run.sh: a 100 MiB raw disk with an
MBR and FAT (type 0x0c) partitions at 10 MiB / 30 MiB / 80 MiB, plus the bootargs
string written null-terminated at byte offset 512 KiB, outside the partitions,
where the kernel's mmc driver looks for it.

Usage: mkimg.py OUT.img ROOTFS_DIR [USERFS_DIR] [BOOTARGS]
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


def make_fat(path, size_mb, srcdir):
    with open(path, "wb") as f:
        f.truncate(size_mb * MIB)
    subprocess.run(["mkfs.vfat", "-F", "16", "-n", "OHOS", path],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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
    """parts: list of (start_lba, sector_count, type)."""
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
    bootargs = sys.argv[4] if len(sys.argv) > 4 else (
        "bootargs=root=emmc fstype=vfat rootaddr=10M rootsize=20M useraddr=30M usersize=50M")
    total_mb = 100
    with open(out, "wb") as f:
        f.truncate(total_mb * MIB)

    tmp = tempfile.mkdtemp()
    parts = [(10 * MIB // SECTOR, 20 * MIB // SECTOR, 0x0C)]
    make_fat(os.path.join(tmp, "rootfs.img"), 20, rootfs_dir)
    if userfs_dir:
        make_fat(os.path.join(tmp, "userfs.img"), 50, userfs_dir)
        parts.append((30 * MIB // SECTOR, 50 * MIB // SECTOR, 0x0C))
    parts.append((80 * MIB // SECTOR, (total_mb - 80) * MIB // SECTOR, 0x0C))

    with open(out, "r+b") as f:
        f.seek(10 * MIB)
        f.write(open(os.path.join(tmp, "rootfs.img"), "rb").read())
        if userfs_dir:
            f.seek(30 * MIB)
            f.write(open(os.path.join(tmp, "userfs.img"), "rb").read())
        f.seek(512 * 1024)
        f.write(bootargs.encode() + b"\0")
    write_mbr(out, parts)
    print("wrote", out, os.path.getsize(out) // MIB, "MiB,", len(parts), "partitions")
    shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
