#!/bin/bash
# Cybermode: compact an ext4 image by copying it into a smaller filesystem.
# Needs root (loop mounts + xattr-preserving copy). Run on the CI runner only.
#   usage: cybermode-repack.sh <image> <target-MB>
set -euo pipefail
IMG=$(readlink -f "${1:?image}")
TARGET=${2:-1560}
WORK=$(mktemp -d /tmp/cmrepack.XXXXXX)
OLD=$WORK/old; NEWDIR=$WORK/new; NEW=$WORK/system-new.img
mkdir -p "$OLD" "$NEWDIR"

FEATURES="ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum"
BEFORE=$(stat -c%s "$IMG")
echo "[repack] before: $((BEFORE/1048576)) MB"

sudo mount -o loop,ro "$IMG" "$OLD"
truncate -s "${TARGET}M" "$NEW"
mkfs.ext4 -q -F -b 4096 -I 256 -O "$FEATURES" -L system -m 0 "$NEW"
sudo mount -o loop "$NEW" "$NEWDIR"
sudo rsync -aHAX --numeric-ids "$OLD"/ "$NEWDIR"/
sync
sudo umount "$NEWDIR"
sudo umount "$OLD"
e2fsck -fy "$NEW" >/dev/null 2>&1 || true
resize2fs -M "$NEW" >/dev/null 2>&1 || true
resize2fs "$NEW" $(( $(dumpe2fs -h "$NEW" 2>/dev/null | awk '/^Block count/{print $3}') + 2048 )) >/dev/null 2>&1 || true
e2fsck -fy "$NEW" >/dev/null 2>&1 || true
AFTER=$(stat -c%s "$NEW")
USED=$(dumpe2fs -h "$NEW" 2>/dev/null | awk '/^Block count/{c=$3} /^Free blocks/{f=$3} END{printf "%d", (c-f)*4096}')
echo "[repack] after : $((AFTER/1048576)) MB image, $((USED/1048576)) MB used"
mv "$NEW" "$IMG"
rm -rf "$WORK"
