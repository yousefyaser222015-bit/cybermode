#!/usr/bin/env python3
"""Build the OpenHarmony small-system mmc image (vfat at fixed byte offsets) without root.

Layout matches vendor/ohemu/qemu_small_system_demo/qemu_run.sh bootargs:
  bootargs=root=emmc fstype=vfat rootaddr=10M rootsize=20M useraddr=30M usersize=50M
so: rootfs vfat starts at 10 MiB (20 MiB long), userfs vfat starts at 30 MiB (50 MiB long),
and the bootargs string is written null-terminated at byte offset 512 KiB.
"""
import os, shutil, struct, subprocess, sys
from pyfatfs.PyFatFS import PyFatFS

def make_fat(img, size_mb, srcdir, fat_bits=16):
    with open(img, "wb") as f:
        f.truncate(size_mb * 1024 * 1024)
    subprocess.run(["mkfs.vfat", "-F", str(fat_bits), "-n", "OHOS", img],
                   check=True, stdout=subprocess.DEVNULL)
    fs = PyFatFS(img)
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

def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "smallmmc.img"
    rootfs_dir = sys.argv[2]
    userfs_dir = sys.argv[3] if len(sys.argv) > 3 else None
    bootargs = sys.argv[4] if len(sys.argv) > 4 else (
        "bootargs=root=emmc fstype=vfat rootaddr=10M rootsize=20M useraddr=30M usersize=50M")
    make_fat("rootfs.img", 20, rootfs_dir)
    if userfs_dir:
        make_fat("userfs.img", 50, userfs_dir)
    total = 80 * 1024 * 1024
    with open(out, "wb") as f:
        f.truncate(total)
    with open(out, "r+b") as f:
        f.seek(10 * 1024 * 1024)
        f.write(open("rootfs.img", "rb").read())
        if userfs_dir:
            f.seek(30 * 1024 * 1024)
            f.write(open("userfs.img", "rb").read())
        f.seek(512 * 1024)
        f.write(bootargs.encode() + b"\0")
    print("wrote", out, os.path.getsize(out) // 1024 // 1024, "MiB")

if __name__ == "__main__":
    main()
