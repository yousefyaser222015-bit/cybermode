#!/bin/bash
# Boot OpenHarmony ARM in QEMU, exercise the core Cybermode apps, and keep proof frames.
set -euo pipefail
ROOT=${1:?openharmony root}
OUT=${2:-/tmp/shots}
PRODUCT=${3:-qemu_small_system_demo}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
KERNEL="$ROOT/out/arm_virt/$PRODUCT/OHOS_Image.bin"
IMG="$ROOT/out/smallmmc.img"
LOG="$OUT/serial.log"
ls -l "$KERNEL" "$IMG"

rm -f /tmp/ser /tmp/qmp.sock "$LOG"
mkfifo /tmp/ser
qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 -smp cpus=1 -m 1G \
  -snapshot -bios "$KERNEL" -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 -device virtio-tablet-device \
  -device virtio-keyboard-device \
  -display none -vnc 127.0.0.1:20 \
  -drive if=none,file="$IMG",format=raw,id=mmc -device virtio-blk-device,drive=mmc \
  -device virtio-rng-device \
  -qmp unix:/tmp/qmp.sock,server,nowait \
  -serial mon:stdio < /tmp/ser > "$LOG" 2>&1 &
QPID=$!
exec 3> /tmp/ser
cleanup() {
  exec 3>&- 2>/dev/null || true
  if kill -0 "$QPID" 2>/dev/null; then
    kill -TERM "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
  fi
}
trap cleanup EXIT

ready=0
for i in $(seq 1 180); do
  if grep -q 'cybermode: frame' "$LOG" 2>/dev/null; then
    ready=1
    break
  fi
  if ! kill -0 "$QPID" 2>/dev/null; then
    break
  fi
  if (( i % 30 == 0 )); then echo "waiting for Cybermode framebuffer boot: ${i}s"; fi
  sleep 1
done
if [[ "$ready" != 1 ]]; then
  echo "Cybermode did not reach its first rendered frame"
  tail -100 "$LOG" || true
  exit 1
fi
grep -q 'cybermode: /dev/fb0 mapped' "$LOG"
shot() {
  local name=$1
  local attempt
  for attempt in 1 2 3 4 5; do
    if python3 "$HERE/vnccap.py" 127.0.0.1 5920 "$OUT/$name" && \
       python3 - "$OUT/$name" <<'PY' >/dev/null 2>&1
from PIL import Image
import sys
image = Image.open(sys.argv[1]).convert("RGB")
raise SystemExit(0 if len(image.getcolors(960 * 480) or []) >= 6 else 1)
PY
    then
      return
    fi
    sleep 0.2
  done
  echo "screenshot still appears partial after retries: $name" >&2
  return 1
}
act() { python3 "$HERE/qmp_input.py" "$@"; }

shot 01-desktop.png

# Open Calculator, enter 7 + 2, and verify the result in the captured screen.
act tap 0.30677 0.39688
sleep 2
shot 02-calculator.png
act tap 0.15052 0.36771
act tap 0.85052 0.74271
act tap 0.38385 0.61771
act tap 0.61719 0.74271
sleep 1
shot 03-calculator-result.png

# Type a note, save it to /storage/data/notes.txt, then inspect the folder.
act key esc
act key 1
act type HELLO
sleep 3
shot 04-notes.png

# Keep typing until the note is longer than the panel. The Notes screen has to follow
# the tail of the text instead of dropping the lines that no longer fit, so the frame
# and the line count in the log both have to move.
act key ret
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do
  act type "LINE$(printf %02d "$i")OK"
  act key ret
done
sleep 3
shot 10-notes-long.png
NOTE_LINES=$(tr -d '\r' < "$LOG" | awk '/cybermode: notes saved/ {v=$6} END {print v+0}')
NOTE_BYTES=$(tr -d '\r' < "$LOG" | awk '/cybermode: notes saved/ {v=$4} END {print v+0}')
if [[ "${NOTE_LINES:-0}" -lt 14 ]]; then
  echo "the long note did not reach 14 lines (saw ${NOTE_LINES:-0})"
  tr -d '\r' < "$LOG" | grep 'notes saved' | tail -5 || true
  exit 1
fi
echo "long note has $NOTE_LINES wrapped lines"

# Keep going until the note is past 1 KB. The editor buffer used to stop at 1024 bytes,
# so this is the case that proves a note is no longer capped there.
for i in $(seq 1 120); do
  act type "LINE$(printf %03d "$i")OK"
  act key ret
done
sleep 5
shot 11-notes-big.png
BIG_BYTES=$(tr -d '\r' < "$LOG" | awk '/cybermode: notes saved/ {v=$4} END {print v+0}')
BIG_LINES=$(tr -d '\r' < "$LOG" | awk '/cybermode: notes saved/ {v=$6} END {print v+0}')
if [[ "${BIG_BYTES:-0}" -le 1100 ]]; then
  echo "the note stopped at ${BIG_BYTES:-0} bytes, it has to pass 1 KB"
  tr -d '\r' < "$LOG" | grep 'notes saved' | tail -5 || true
  exit 1
fi
echo "long note is $BIG_BYTES bytes over $BIG_LINES wrapped lines"
NOTE_BYTES=$BIG_BYTES

act key esc
act tap 0.50052 0.39688
sleep 1
shot 05-files.png

# Open the saved note in the file preview, then return to the file list.
# The app reports the rows it listed, so the tap does not depend on what else the
# storage partition happens to contain.
ROW=$(tr -d '\r' < "$LOG" | awk '/cybermode: files row/ && tolower($NF) == "notes.txt" {print $4}' | tail -1)
if [[ -z "$ROW" ]]; then
  echo "notes.txt is not in the Files list"
  grep 'cybermode: files row' "$LOG" || true
  exit 1
fi
ROWY=$(python3 -c "print(round((108 + int('$ROW') * 34 + 16 + 0.5) / 480, 5))")
echo "notes.txt is row $ROW, tapping 0.49635 $ROWY"
act tap 0.49635 "$ROWY"
sleep 1
shot 06-files-preview.png
act tap 0.90260 0.17813
sleep 1

# Open the log directory from the list, then walk back up with "..".
DIRROW=$(tr -d '\r' < "$LOG" | awk '/cybermode: files row/ && $5 == "dir" && tolower($NF) == "log" {print $4}' | tail -1)
if [[ -z "$DIRROW" ]]; then
  echo "no log directory in the Files list"
  grep 'cybermode: files row' "$LOG" || true
  exit 1
fi
DIRY=$(python3 -c "print(round((108 + int('$DIRROW') * 34 + 16 + 0.5) / 480, 5))")
echo "log directory is row $DIRROW, tapping 0.49635 $DIRY"
act tap 0.49635 "$DIRY"
sleep 1
shot 07-files-dir.png
act tap 0.49635 0.25938
sleep 1
act key esc
act key 4
sleep 1
shot 08-clock.png
act key esc
act key 5
sleep 1
shot 09-system.png

for marker in \
  'cybermode: open CALC' \
  'cybermode: calculator result 9' \
  'cybermode: key opens NOTES' \
  'cybermode: open FILES' \
  'cybermode: files notes bytes' \
  'cybermode: files preview notes.txt bytes' \
  'cybermode: files enter /storage/data/log' \
  'cybermode: files up to /storage/data' \
  'cybermode: key opens CLOCK' \
  'cybermode: key opens SYSTEM'; do
  grep -Fq "$marker" "$LOG" || { echo "missing QEMU test marker: $marker"; tail -100 "$LOG"; exit 1; }
done
FILED_BYTES=$(tr -d '\r' < "$LOG" | awk '/cybermode: files notes bytes/ {v=$NF} END {print v+0}')
if [[ "${FILED_BYTES:-0}" -lt 5 || "${FILED_BYTES:-0}" -ne "${NOTE_BYTES:-0}" ]]; then
  echo "Files reports ${FILED_BYTES:-0} note bytes, the editor saved ${NOTE_BYTES:-0}"
  tr -d '\r' < "$LOG" | grep 'notes bytes\|notes saved' | tail -5 || true
  exit 1
fi
echo "Files sees the $FILED_BYTES bytes the editor saved"

python3 "$HERE/verify-shots.py" "$OUT"
python3 "$HERE/verify-steady.py" "$LOG" "$OUT"
echo "QEMU core-app interaction tests passed; serial log: $LOG"
ls -lh "$OUT"
