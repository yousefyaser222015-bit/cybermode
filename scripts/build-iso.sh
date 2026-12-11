#!/bin/bash
# Build the Cybermode hybrid BIOS+UEFI ISO from the OpenHarmony x86_64_virt images.
# Usage: build-iso.sh <images_dir> <output.iso> [kernel_bzImage_override]
# Needs: grub-pc-bin grub-efi-amd64-bin grub-common xorriso mtools busybox-static gdisk
#        dosfstools f2fs-tools e2fsprogs cpio
set -euo pipefail
export PATH=$PATH:/usr/sbin:/sbin
HERE=$(cd "$(dirname "$0")/.." && pwd)
IMGS=$(readlink -f "${1:?images dir}"); OUT=$(readlink -f -m "${2:?output iso}"); KOVR=${3:-}
WORK=${WORK:-$(mktemp -d /tmp/cybermode-iso.XXXXXX)}
STAGE=$WORK/iso; RFS=$WORK/initramfs
SUDO=""; [ "$(id -u)" = 0 ] || SUDO=sudo
$SUDO rm -rf "$STAGE" "$RFS"; mkdir -p "$STAGE"/{ohos,images,boot/grub} "$RFS"
echo "[*] staging images from $IMGS"
cp --sparse=always "$IMGS/system.img" "$STAGE/images/system.img"
# vendor: shrink to minimum (mounted read-only) to save ISO space
cp --sparse=always "$IMGS/vendor.img" "$WORK/vendor.img"
# replace vendor /etc/fstab.virt (hard-coded /dev/block/vd[b-f]) with the loop-device layout
debugfs -w -R "rm /etc/fstab.virt" "$WORK/vendor.img" >/dev/null 2>&1
debugfs -w -R "write $HERE/src/vendor-overlay/fstab.virt /etc/fstab.virt" "$WORK/vendor.img" >/dev/null 2>&1
debugfs -w -R "sif /etc/fstab.virt mode 0100644" "$WORK/vendor.img" >/dev/null 2>&1
debugfs -R "cat /etc/fstab.virt" "$WORK/vendor.img" 2>/dev/null | grep -q loop4 || { echo "vendor fstab patch failed"; exit 1; }
# safety: neutralise ohos-qemu external-storage auto-format (it mke2fs'ed whole AHCI/NVMe disks)
if debugfs -R "stat /bin/qemu-init-setup.sh" "$WORK/vendor.img" 2>/dev/null | grep -q "Type: regular"; then
  debugfs -R "dump /bin/qemu-init-setup.sh $WORK/qis.orig" "$WORK/vendor.img" >/dev/null 2>&1
  bash "$HERE/scripts/patch-qemu-init-setup.sh" "$WORK/qis.orig" "$WORK/qis.new"
  debugfs -w -R "rm /bin/qemu-init-setup.sh" "$WORK/vendor.img" >/dev/null 2>&1
  debugfs -w -R "write $WORK/qis.new /bin/qemu-init-setup.sh" "$WORK/vendor.img" >/dev/null 2>&1
  debugfs -w -R "sif /bin/qemu-init-setup.sh mode 0100755" "$WORK/vendor.img" >/dev/null 2>&1
  debugfs -R "cat /bin/qemu-init-setup.sh" "$WORK/vendor.img" 2>/dev/null | grep -q "ohos-iso: never auto-format" || { echo "qemu-init-setup patch failed"; exit 1; }
  echo "[*] vendor: qemu-init-setup.sh auto-format disabled"
fi
e2fsck -fy "$WORK/vendor.img" >/dev/null 2>&1 || true
resize2fs -M "$WORK/vendor.img" >/dev/null 2>&1 && resize2fs "$WORK/vendor.img" $(( $(dumpe2fs -h "$WORK/vendor.img" 2>/dev/null | awk '/^Block count/{print $3}') + 8192 )) >/dev/null 2>&1 || true
mv "$WORK/vendor.img" "$STAGE/images/vendor.img"

# ---- Cybermode: identity + theme written into the images themselves ----
echo "[*] applying the Cybermode layer"
bash "$HERE/scripts/cybermode-apply.sh" "$STAGE/images/system.img" "$STAGE/images/vendor.img" "$HERE/assets"

# ---- Cybermode-lite: drop the payload a desktop demo does not need, then compact ----
if [ "${CYBERMODE_SLIM:-1}" = "1" ]; then
  bash "$HERE/scripts/cybermode-slim.sh" "$STAGE/images/system.img" "$HERE/slim" "$WORK/cybermode-slim-report.txt" || echo "[*] slim step failed, keeping the stock payload"
  if [ "$(id -u)" = "0" ] && [ "${CYBERMODE_REPACK:-1}" = "1" ]; then
    bash "$HERE/scripts/cybermode-repack.sh" "$STAGE/images/system.img" "${CYBERMODE_SYSTEM_MB:-1560}" || echo "[*] repack failed, keeping the original image size"
  else
    echo "[*] repack skipped (needs root)"
  fi
  cp "$WORK/cybermode-slim-report.txt" "$(dirname "$OUT")/cybermode-slim-report.txt" 2>/dev/null || true
  ls -l "$STAGE/images/system.img"
fi

gzip -9c "$IMGS/sys_prod.img"  > "$STAGE/images/sys_prod.img.gz"
gzip -9c "$IMGS/chip_prod.img" > "$STAGE/images/chip_prod.img.gz"
cp "$IMGS/updater.img" "$STAGE/images/updater.img"
cp "${KOVR:-$IMGS/bzImage}" "$STAGE/ohos/bzImage"
cp "$IMGS/ramdisk.img" "$STAGE/ohos/ramdisk.img"
date -u +%Y%m%dT%H%M%SZ > "$STAGE/ohos/OHOS_ISO_ID"

echo "[*] building installer initramfs"
mkdir -p "$RFS"/inst/{bin,sbin,lib/grub,iso,rw,mnt} "$RFS"/{dev,proc,sys,run,tmp,etc,lib64,lib/x86_64-linux-gnu,usr/share}
cp "${BUSYBOX:-/bin/busybox}" "$RFS/inst/bin/busybox"
for a in $("${BUSYBOX:-/bin/busybox}" --list); do [ -e "$RFS/inst/bin/$a" ] || ln -s busybox "$RFS/inst/bin/$a"; done
cp "$HERE"/src/installer/{common.sh,live-init,install-init,shell-init,disk-init} "$RFS/inst/"
mkdir -p "$RFS/usr/share/locale"
# minimal pre-init initramfs for the installed system (busybox + disk-init)
PRE=$WORK/preinit; $SUDO rm -rf "$PRE"; mkdir -p "$PRE"/inst/bin "$PRE"/{dev,proc,sys}
cp "${BUSYBOX:-/bin/busybox}" "$PRE/inst/bin/"; ln -s busybox "$PRE/inst/bin/sh"; cp "$HERE"/src/installer/{common.sh,disk-init} "$PRE/inst/"
$SUDO mknod -m 600 "$PRE/dev/console" c 5 1
(cd "$PRE" && $SUDO find . | $SUDO cpio -o -H newc --quiet | gzip -9 > "$STAGE/ohos/preinit.img")
copy_bin() { local b; b=$(command -v "$1") || { echo "skip $1"; return 0; }; cp "$b" "$RFS/inst/sbin/"; ldd "$b" | awk '/=>/{print $3} /ld-linux/{print $1}' | while read -r l; do [ -f "$l" ] || continue; case "$l" in /lib64/*) d="$RFS/lib64/$(basename "$l")";; *) d="$RFS/lib/x86_64-linux-gnu/$(basename "$l")";; esac; [ -e "$d" ] || cp "$(readlink -f "$l")" "$d"; done; }
for b in sgdisk mkfs.fat mkfs.f2fs resize.f2fs grub-install grub-probe grub-mkimage grub-editenv; do copy_bin $b; done
ln -sf mkfs.fat "$RFS/inst/sbin/mkfs.vfat"
cp -a /usr/lib/grub/i386-pc /usr/lib/grub/x86_64-efi "$RFS/inst/lib/grub/"
rm -f "$RFS"/inst/lib/grub/*/*.module "$RFS"/inst/lib/grub/x86_64-efi/monolithic 2>/dev/null || true
# grub-install looks in /usr/lib/grub by default; also point it there
mkdir -p "$RFS/usr/lib"; ln -s /inst/lib/grub "$RFS/usr/lib/grub"
mkdir -p "$RFS/usr/share/grub"; cp /usr/share/grub/unicode.pf2 "$RFS/usr/share/grub/" 2>/dev/null || true
echo "/lib/x86_64-linux-gnu" > "$RFS/etc/ld.so.conf"
$SUDO mknod -m 600 "$RFS/dev/console" c 5 1   # NO dev/null: see handoff_to_ohos()
(cd "$RFS" && $SUDO find . | $SUDO cpio -o -H newc --quiet | gzip -9 > "$STAGE/ohos/installer.img")
$SUDO rm -rf "$RFS"

echo "[*] grub configs"
. "$HERE/src/grub/ohos-args.inc"
M() { echo "ohos.required_mount.system=$1@/usr@ext4@ro,barrier=1@wait,required ohos.required_mount.vendor=$2@/vendor@ext4@ro,barrier=1@wait,required ohos.required_mount.sys_prod=$3@/sys_prod@ext4@rw,barrier=1@wait,required ohos.required_mount.chip_prod=$4@/chip_prod@ext4@rw,barrier=1@wait,required ohos.required_mount.data=$5@/data@f2fs@nosuid,nodev,noatime,usrquota,grpquota,prjquota@wait,required,reservedsize=104857600"; }
LIVE=$(M /dev/block/loop0 /dev/block/loop1 /dev/block/loop2 /dev/block/loop3 /dev/block/loop4)
BN=/dev/block/by-name
DISK=$LIVE   # installed system: disk-init maps GPT partitions (by PARTNAME) to loop0..4
# (by-name links: $BN/... only work for platform-bus disks in OHOS ueventd, not PCI disks)
sed -e "s|@OHOS_COMMON@|$OHOS_COMMON|g" -e "s|@LIVE_MOUNTS@|$LIVE|g" "$HERE/src/grub/iso-grub.cfg.in" > "$STAGE/boot/grub/grub.cfg"
sed -e "s|@OHOS_COMMON@|$OHOS_COMMON|g" -e "s|@DISK_MOUNTS@|$DISK|g" "$HERE/src/grub/disk-grub.cfg.in" > "$STAGE/ohos/disk-grub.cfg"
cp /usr/share/grub/unicode.pf2 "$STAGE/boot/grub/" 2>/dev/null || true
if [ -f "$HERE/assets/grub-bg.png" ]; then cp "$HERE/assets/grub-bg.png" "$STAGE/boot/grub/cybermode-bg.png"; else echo "[*] no grub background asset, plain colours only"; fi
cat > "$STAGE/README.txt" <<'R'
CYBERMODE 1.0 - x86_64 (OpenHarmony 7.0 based) - experimental, VMs only.

Boots on BIOS (CSM/legacy) and UEFI (Secure Boot OFF). Write to USB with:
    dd if=this.iso of=/dev/sdX bs=4M
Or boot the ISO directly in QEMU / Limbo x86 PC.

Do not install this on a real PC with data you care about: the installer
erases the disk you pick.
R
echo "[*] grub-mkrescue -> $OUT"
mkdir -p "$(dirname "$OUT")"
grub-mkrescue ${GRUB_OPTS:-} -o "$OUT" -iso-level 3 -volid CYBERMODE "$STAGE" 2>&1 | grep -vE "^xorriso : (UPDATE|NOTE)" || true
ls -la "$OUT"
sha256sum "$OUT" | tee "$OUT.sha256"
echo "[*] staging dir kept at $STAGE (WORK=$WORK)"

# ---- Boot benchmarks (time to desktop) on the runner ----
if [ "${CYBERMODE_SKIP_BENCH:-0}" != "1" ]; then
  BENCH_DIR=${CYBERMODE_BENCH_DIR:-/mnt/bench}
  mkdir -p "$BENCH_DIR"
  for c in ${CYBERMODE_BENCH:-lite-uefi-virtio:uefi:2048:2:virtio}; do
    bash "$HERE/scripts/cybermode-bench.sh" "$OUT" "$BENCH_DIR" "$c" "${CYBERMODE_BENCH_MINUTES:-20}" "${CYBERMODE_BENCH_INTERVAL:-10}" || echo "[*] bench $c returned non-zero"
  done
  if [ -n "${CYBERMODE_REF_ISO:-}" ] && [ -f "${CYBERMODE_REF_ISO}" ]; then
    bash "$HERE/scripts/cybermode-bench.sh" "$CYBERMODE_REF_ISO" "$BENCH_DIR" "${CYBERMODE_REF_CONFIG:-ref-uefi-virtio:uefi:2048:2:virtio}" "${CYBERMODE_BENCH_MINUTES:-20}" "${CYBERMODE_BENCH_INTERVAL:-10}" || echo "[*] reference bench returned non-zero"
  fi
  echo "[*] bench results:"
  for r in "$BENCH_DIR"/*/result.json; do [ -f "$r" ] && echo "    $r: $(cat "$r")"; done
  # publish the evidence: results, kept frames, serial logs, the removal report
  RUN=${GITHUB_RUN_ID:-run}
  bash "$HERE/scripts/cybermode-upload.sh" "$(dirname "$OUT")/cybermode-slim-report.txt" "bench/$RUN/cybermode-slim-report.txt" "$HERE" || true
  for d in "$BENCH_DIR"/*/; do
    cfg=$(basename "$d")
    [ -f "$d/result.json" ] && bash "$HERE/scripts/cybermode-upload.sh" "$d/result.json" "bench/$RUN/$cfg/result.json" "$HERE" || true
    [ -f "$d/serial.log" ] && gzip -9c "$d/serial.log" > "$d/serial.log.gz" && bash "$HERE/scripts/cybermode-upload.sh" "$d/serial.log.gz" "bench/$RUN/$cfg/serial.log.gz" "$HERE" || true
    for p in "$d"/*.png; do
      [ -f "$p" ] || continue
      bash "$HERE/scripts/cybermode-upload.sh" "$p" "bench/$RUN/$cfg/$(basename "$p")" "$HERE" || true
    done
  done
fi
