#!/bin/bash
# Boot OpenHarmony ARM in QEMU, drive the Cybermode desktop with the pointer only,
# and keep proof frames. Every tap is computed from the rectangle the app itself
# logs on the serial console, so the script does not carry its own copy of the layout.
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
  if grep -q 'cybermode: ui start' "$LOG" 2>/dev/null; then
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
serial() { tr -d '\r' < "$LOG"; }

# tapui <what> [index]: click the centre of a rectangle the app logged as
# "cybermode: ui <what> [index] <cx> <cy>", converted to the 0..1 QMP fractions.
tapui() {
  local what=$1 idx=${2:-} cx cy
  if [[ -n "$idx" ]]; then
    read -r cx cy < <(serial | awk -v w="$what" -v i="$idx" \
      '$2=="ui" && $3==w && $4==i {print $5, $6}' | tail -1)
  else
    read -r cx cy < <(serial | awk -v w="$what" \
      '$2=="ui" && $3==w {print $4, $5}' | tail -1)
  fi
  if [[ -z "${cx:-}" || -z "${cy:-}" ]]; then
    echo "the app never logged a rectangle for ui $what ${idx:-}" >&2
    serial | grep 'cybermode: ui' | tail -20 || true
    exit 1
  fi
  read -r fx fy < <(python3 -c "print(round($cx/960,5), round($cy/480,5))")
  echo "tap ui $what ${idx:-} at ${cx},${cy} -> $fx $fy"
  act tap "$fx" "$fy"
}

# openapp <menu index>: start menu, then the item, and prove the window opened.
openapp() {
  local idx=$1 name=$2
  tapui start
  sleep 1
  tapui item "$idx"
  sleep 2
  grep -Fq "cybermode: open $name" <(serial) || {
    echo "the start menu did not open $name"; tail -40 "$LOG"; exit 1; }
}

# closeapp <name>: the visible X button in the title bar, pointer only.
closeapp() {
  local name=$1
  tapui close
  sleep 1
  grep -Fq "cybermode: close $name" <(serial) || {
    echo "clicking the window X did not close $name"; tail -40 "$LOG"; exit 1; }
}

shot 01-desktop.png

# The start menu is the pointer-only launcher: click START, pick NOTES.
tapui start
sleep 1
shot 02-startmenu.png
grep -Fq 'cybermode: start menu open' <(serial) || {
  echo "clicking START did not open the launcher"; tail -40 "$LOG"; exit 1; }
tapui item 0
sleep 2
grep -Fq 'cybermode: open NOTES' <(serial) || {
  echo "the launcher did not open NOTES"; tail -40 "$LOG"; exit 1; }
grep -Fq 'cybermode: start menu picks NOTES' <(serial) || {
  echo "the launcher pick was not reported"; tail -40 "$LOG"; exit 1; }

# Type a note and let it grow past the panel, so the editor has to follow the tail.
act type HELLO
act key ret
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do
  act type "LINE$(printf %02d "$i")OK"
  act key ret
done
sleep 3
shot 03-notes-long.png
NOTE_LINES=$(serial | awk '/cybermode: notes saved/ {v=$6} END {print v+0}')
if [[ "${NOTE_LINES:-0}" -lt 14 ]]; then
  echo "the long note did not reach 14 lines (saw ${NOTE_LINES:-0})"
  serial | grep 'notes saved' | tail -5 || true
  exit 1
fi
echo "long note has $NOTE_LINES wrapped lines"

# Keep going until the note is past 1 KB. The editor buffer used to stop at 1024 bytes.
for i in $(seq 1 120); do
  act type "LINE$(printf %03d "$i")OK"
  act key ret
done
sleep 5
shot 04-notes-big.png
BIG_BYTES=$(serial | awk '/cybermode: notes saved/ {v=$4} END {print v+0}')
BIG_LINES=$(serial | awk '/cybermode: notes saved/ {v=$6} END {print v+0}')
if [[ "${BIG_BYTES:-0}" -le 1100 ]]; then
  echo "the note stopped at ${BIG_BYTES:-0} bytes, it has to pass 1 KB"
  serial | grep 'notes saved' | tail -5 || true
  exit 1
fi
echo "long note is $BIG_BYTES bytes over $BIG_LINES wrapped lines"
NOTE_BYTES=$BIG_BYTES

# The complaint that started this batch: leave the app with the pointer alone.
closeapp NOTES
shot 05-desktop-closed.png

# Calculator: 3 + 4 = 7, clicked on the on-screen keys.
openapp 1 CALCULATOR
shot 06-calculator.png
tapui calc 10
tapui calc 15
tapui calc 4
tapui calc 14
sleep 1
shot 07-calculator-result.png
grep -Fq 'cybermode: calculator result 7' <(serial) || {
  echo "the calculator keys did not produce 7"; tail -40 "$LOG"; exit 1; }
closeapp CALCULATOR

# Files: open the note the editor just saved, then walk the list.
openapp 2 FILES
shot 08-files.png
ROW=$(serial | awk '/cybermode: files row/ && tolower($NF) == "notes.txt" {print $4}' | tail -1)
if [[ -z "$ROW" ]]; then
  echo "notes.txt is not in the Files list"
  serial | grep 'cybermode: files row' || true
  exit 1
fi
echo "notes.txt is row $ROW"
tapui row "$ROW"
sleep 1
shot 09-files-preview.png
grep -Fq 'cybermode: files preview notes.txt bytes' <(serial) || {
  echo "the Files preview did not open notes.txt"; tail -40 "$LOG"; exit 1; }
tapui list
sleep 1
shot 10-files-list.png

DIRROW=$(serial | awk '/cybermode: files row/ && $5 == "dir" && tolower($NF) == "log" {print $4}' | tail -1)
if [[ -z "$DIRROW" ]]; then
  echo "no log directory in the Files list"
  serial | grep 'cybermode: files row' || true
  exit 1
fi
echo "log directory is row $DIRROW"
tapui row "$DIRROW"
sleep 1
shot 11-files-dir.png
tapui row 0
sleep 1
closeapp FILES

openapp 3 CLOCK
sleep 1
shot 12-clock.png
closeapp CLOCK

openapp 4 SYSTEM
sleep 1
shot 13-system.png
closeapp SYSTEM
shot 14-desktop-end.png

# Keyboard shortcuts still work alongside the pointer, and ESC closes a window.
act key 5
sleep 1
grep -Fq 'cybermode: key opens SYSTEM' <(serial) || {
  echo "key 5 did not open SYSTEM"; tail -40 "$LOG"; exit 1; }
act key esc
sleep 1
grep -Fq 'cybermode: close SYSTEM' <(serial) || {
  echo "ESC did not close the SYSTEM window"; tail -40 "$LOG"; exit 1; }

for marker in \
  'cybermode: ui start' \
  'cybermode: start menu open' \
  'cybermode: start menu picks NOTES' \
  'cybermode: close NOTES' \
  'cybermode: open CALCULATOR' \
  'cybermode: close CALCULATOR' \
  'cybermode: calculator result 7' \
  'cybermode: open FILES' \
  'cybermode: files notes bytes' \
  'cybermode: files preview notes.txt bytes' \
  'cybermode: files enter /storage/data/log' \
  'cybermode: files up to /storage/data' \
  'cybermode: close FILES' \
  'cybermode: open CLOCK' \
  'cybermode: close CLOCK' \
  'cybermode: open SYSTEM' \
  'cybermode: close SYSTEM' \
  'cybermode: key opens SYSTEM'; do
  grep -Fq "$marker" <(serial) || { echo "missing QEMU test marker: $marker"; tail -100 "$LOG"; exit 1; }
done
FILED_BYTES=$(serial | awk '/cybermode: files notes bytes/ {v=$NF} END {print v+0}')
if [[ "${FILED_BYTES:-0}" -lt 5 || "${FILED_BYTES:-0}" -ne "${NOTE_BYTES:-0}" ]]; then
  echo "Files reports ${FILED_BYTES:-0} note bytes, the editor saved ${NOTE_BYTES:-0}"
  serial | grep 'notes bytes\|notes saved' | tail -5 || true
  exit 1
fi
echo "Files sees the $FILED_BYTES bytes the editor saved"

python3 "$HERE/verify-shots.py" "$OUT"
python3 "$HERE/verify-steady.py" "$LOG" "$OUT"
echo "QEMU pointer-only desktop tests passed; serial log: $LOG"
ls -lh "$OUT"
