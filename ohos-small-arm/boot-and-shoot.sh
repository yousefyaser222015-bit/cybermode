#!/bin/bash
# Boot the built OpenHarmony small system on QEMU ARM and capture the virtio-gpu
# scanout over VNC. Serial console is fed through a FIFO so the app can be started
# from the shell if it is not already up.
set -uo pipefail
ROOT=${1:?openharmony root}
OUT=${2:-/tmp/shots}
PRODUCT=${3:-qemu_small_system_demo}
mkdir -p "$OUT"
KERNEL="$ROOT/out/arm_virt/$PRODUCT/OHOS_Image.bin"
IMG="$ROOT/out/smallmmc.img"
ls -l "$KERNEL" "$IMG" || exit 1

rm -f /tmp/ser; mkfifo /tmp/ser
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 -smp cpus=1 -m 1G \
  -bios "$KERNEL" -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 -device virtio-tablet-device \
  -display none -vnc :20 -nic none \
  -drive if=none,file="$IMG",format=raw,id=mmc -device virtio-blk-device,drive=mmc \
  -device virtio-rng-device -serial mon:stdio < /tmp/ser > "$OUT/serial.log" 2>&1 &
QPID=$!
exec 3> /tmp/ser
sleep 90
python3 "$ROOT/../vnccap.py" 127.0.0.1 5920 "$OUT/01-after-boot.png" || true
echo "" >&3; sleep 2
echo "/bin/simple_ui_demo &" >&3
sleep 40
python3 "$ROOT/../vnccap.py" 127.0.0.1 5920 "$OUT/02-ui.png" || true
sleep 10
python3 "$ROOT/../vnccap.py" 127.0.0.1 5920 "$OUT/03-ui-later.png" || true
echo "" >&3; sleep 5
echo "ps" >&3; sleep 15
python3 "$ROOT/../vnccap.py" 127.0.0.1 5920 "$OUT/04-ui-late.png" || true
kill $QPID 2>/dev/null
exec 3>&-
echo "--- serial tail ---"; tail -40 "$OUT/serial.log" || true
ls -l "$OUT"
