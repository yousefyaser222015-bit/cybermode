#!/bin/bash
# Cybermode boot bench: boot an ISO under a given hardware profile, wait for the
# desktop, and report the time it took. One call per profile; results are printed
# as JSON and written to <outdir>/<config>/result.json.
#   usage: cybermode-bench.sh <iso> <outdir> <config> [minutes] [interval]
# config = name:fw:ram_mb:smp:vga   fw=uefi|bios  vga=virtio|vmware|std
set -uo pipefail
ISO=$(readlink -f "${1:?iso}")
OUT=${2:-/mnt/bench}
CONFIG=${3:?name:fw:ram:smp:vga}
MINUTES=${4:-20}
INTERVAL=${5:-10}
HERE=$(cd "$(dirname "$0")/.." && pwd)

NAME=${CONFIG%%:*}; REST=${CONFIG#*:}
FW=${REST%%:*}; REST=${REST#*:}
RAM=${REST%%:*}; REST=${REST#*:}
SMP=${REST%%:*}; VGA=${REST#*:}
DIR=$OUT/$NAME
mkdir -p "$DIR"

if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
  echo "[bench] qemu missing, installing"; sudo apt-get -y -qq install qemu-system-x86 ovmf >/dev/null 2>&1 || true
fi

ACCEL=tcg; CPU="-cpu max"
if [ -w /dev/kvm ]; then ACCEL=kvm; CPU="-cpu host"; fi

VGA_ARGS=""
case "$VGA" in
  virtio) VGA_ARGS="-device virtio-gpu-pci -vga none" ;;
  vmware) VGA_ARGS="-vga vmware" ;;
  std)    VGA_ARGS="-vga std" ;;
  *)      VGA_ARGS="-device virtio-gpu-pci -vga none" ;;
esac

FW_ARGS=""
if [ "$FW" = "uefi" ]; then
  OVMF_CODE=""
  for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do [ -f "$c" ] && OVMF_CODE=$c && break; done
  VARS=""
  for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do [ -f "$v" ] && VARS=$v && break; done
  cp "$VARS" "$DIR/OVMF_VARS.fd" 2>/dev/null || : > "$DIR/OVMF_VARS.fd"
  FW_ARGS="-drive if=pflash,format=raw,readonly=on,file=$OVMF_CODE -drive if=pflash,format=raw,file=$DIR/OVMF_VARS.fd"
  MACHINE="q35"
  CD="-drive file=$ISO,media=cdrom,readonly=on"
else
  MACHINE="pc"
  CD="-drive file=$ISO,media=cdrom,readonly=on,if=ide"
fi

SOCK=$DIR/qmp.sock; rm -f "$SOCK"
echo "[bench] $NAME: fw=$FW machine=$MACHINE ram=$RAM smp=$SMP vga=$VGA accel=$ACCEL"
qemu-system-x86_64 -name "Cybermode-$NAME" -machine "$MACHINE",accel=$ACCEL -m "$RAM" -smp "$SMP" $CPU \
  $FW_ARGS $CD $VGA_ARGS \
  -device virtio-tablet -device virtio-keyboard \
  -display none -boot order=d \
  -qmp unix:"$SOCK",server,nowait \
  -serial "file:$DIR/serial.log" \
  -pidfile "$DIR/qemu.pid" > "$DIR/qemu.log" 2>&1 &
QPID=$!
for i in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
if [ ! -S "$SOCK" ]; then echo "[bench] $NAME: no QMP socket"; tail -5 "$DIR/qemu.log"; kill $QPID 2>/dev/null; exit 0; fi

RESULT=$(python3 "$HERE/scripts/cybermode-qmp-sample.py" "$SOCK" "$DIR" "$NAME" "$MINUTES" "$INTERVAL" | tee "$DIR/sample.log" | tail -1)
echo "[bench] $NAME result: $RESULT"
echo "$RESULT" > "$DIR/result.json"
sleep 2
kill $QPID 2>/dev/null || true
wait $QPID 2>/dev/null || true

echo "[bench] $NAME serial log: $(wc -c < "$DIR/serial.log" 2>/dev/null || echo 0) bytes"
grep -m5 -E 'loop devices ready|OpenHarmony x86_64 live boot|handoff' "$DIR/serial.log" 2>/dev/null || true
