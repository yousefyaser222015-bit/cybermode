#!/bin/bash
# Boot the built OpenHarmony small system on QEMU ARM, drive the pointer, clicks and
# keys through QMP, and capture the virtio-gpu scanout after each step so every claim
# has a frame behind it.
set -uo pipefail
ROOT=${1:?openharmony root}
OUT=${2:-/tmp/shots}
PRODUCT=${3:-qemu_small_system_demo}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
KERNEL="$ROOT/out/arm_virt/$PRODUCT/OHOS_Image.bin"
IMG="$ROOT/out/smallmmc.img"
ls -l "$KERNEL" "$IMG" || exit 1

rm -f /tmp/ser /tmp/qmp.sock
mkfifo /tmp/ser
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 -smp cpus=1 -m 1G \
  -bios "$KERNEL" -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 -device virtio-tablet-device \
  -device virtio-keyboard-device \
  -display none -vnc :20 -nic none \
  -drive if=none,file="$IMG",format=raw,id=mmc -device virtio-blk-device,drive=mmc \
  -device virtio-rng-device \
  -qmp unix:/tmp/qmp.sock,server,nowait \
  -serial mon:stdio < /tmp/ser > "$OUT/serial.log" 2>&1 &
QPID=$!
exec 3> /tmp/ser

shot() { python3 "$HERE/vnccap.py" 127.0.0.1 5920 "$OUT/$1" || true; }

sleep 60
shot 01-desktop.png

python3 "$HERE/qmp_input.py" move 0.62 0.42 || true
sleep 3
shot 02-pointer-moved.png

python3 "$HERE/qmp_input.py" click || true
sleep 4
shot 03-tile-open.png

python3 "$HERE/qmp_input.py" move 0.10 0.16 || true
sleep 2
python3 "$HERE/qmp_input.py" click || true
sleep 4
shot 04-back-to-desktop.png

python3 "$HERE/qmp_input.py" key 3 || true
sleep 4
shot 05-key-open.png

python3 "$HERE/qmp_input.py" key esc || true
sleep 3
shot 06-key-back.png

# CLOCK screen: local Cairo time next to UTC in the same frame
python3 "$HERE/qmp_input.py" key 4 || true
sleep 4
shot 07-clock-screen.png

kill $QPID 2>/dev/null
exec 3>&-
echo "--- serial tail ---"
tail -60 "$OUT/serial.log" || true
ls -l "$OUT"
