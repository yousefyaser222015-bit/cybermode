#!/bin/bash
# Boot OpenHarmony ARM in QEMU, exercise the Cybermode apps, and keep proof frames.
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
  -bios "$KERNEL" -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device,xres=960,yres=480 -device virtio-tablet-device \
  -device virtio-keyboard-device \
  -display none -vnc 127.0.0.1:20 \
  -netdev user,id=net0 -device virtio-net-device,netdev=net0,mac=12:22:33:44:55:66 \
  -drive if=none,file="$IMG",format=raw,id=mmc -device virtio-blk-device,drive=mmc \
  -device virtio-rng-device \
  -qmp unix:/tmp/qmp.sock,server,nowait \
  -serial mon:stdio < /tmp/ser > "$LOG" 2>&1 &
QPID=$!
exec 3> /tmp/ser
NETPID=
cleanup() {
  exec 3>&- 2>/dev/null || true
  if kill -0 "$QPID" 2>/dev/null; then
    kill -TERM "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
  fi
  if [[ -n "$NETPID" ]] && kill -0 "$NETPID" 2>/dev/null; then
    kill -TERM "$NETPID" 2>/dev/null || true
    wait "$NETPID" 2>/dev/null || true
  fi
}
trap cleanup EXIT

python3 "$HERE/net-smoke-server.py" > "$OUT/net-smoke-server.log" 2>&1 &
NETPID=$!
server_ready=0
for i in $(seq 1 20); do
  if ! kill -0 "$NETPID" 2>/dev/null; then
    cat "$OUT/net-smoke-server.log"
    echo "QEMU host TCP test server failed to start"
    exit 1
  fi
  if python3 - "$HERE" <<'PY' >/dev/null 2>&1
import pathlib, socket, ssl, sys
here = pathlib.Path(sys.argv[1])
with socket.create_connection(("127.0.0.1", 18080), timeout=1):
    pass
context = ssl.create_default_context(cafile=str(here / "test-fixtures/test-ca.pem"))
with context.wrap_socket(socket.create_connection(("127.0.0.1", 18443), timeout=1),
                         server_hostname="cybermode.test") as conn:
    conn.settimeout(2)
    conn.sendall(b"GET /cybermode-https HTTP/1.0\r\nHost: cybermode.test\r\nConnection: close\r\n\r\n")
    chunks = []
    while True:
        chunk = conn.recv(1024)
        if not chunk:
            break
        chunks.append(chunk)
response = b"".join(chunks)
assert response.startswith(b"HTTP/1.0 200") and b"CYBERMODE_HTTPS_OK" in response
PY
  then
    server_ready=1
    break
  fi
  sleep 0.1
done
if [[ "$server_ready" != 1 ]]; then
  echo "QEMU host TCP test server did not become ready"
  exit 1
fi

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
act tap 0.62 0.42
sleep 2
shot 02-calculator.png
act tap 0.366 0.494
act tap 0.622 0.781
act tap 0.451 0.685
act tap 0.536 0.781
sleep 1
shot 03-calculator-result.png

# Type a note, save it to /storage/data/notes.txt, then inspect the folder.
act key esc
act key 1
act type HELLO
sleep 3
shot 04-notes.png
act key esc
act tap 0.790 0.340
sleep 1
shot 05-files.png

# The storage root has SYSTEM, VERIFY, and LOG directories before notes.txt.
# Open the saved note in the file preview, then return to the file list.
act tap 0.150 0.573
sleep 1
shot 06-files-preview.png
act tap 0.846 0.356
sleep 1

# Wait for the local fixture and the independent public HTTPS test to finish.
local_done=0
public_done=0
for i in $(seq 1 180); do
  if grep -Fq 'cybermode: https fetch passed (CA+hostname+date)' "$LOG" || \
     grep -Fq 'cybermode: https fetch failed after retries' "$LOG"; then
    local_done=1
  fi
  if grep -Fq 'cybermode: public HTTPS passed (CA+hostname+date)' "$LOG" || \
     grep -Fq 'cybermode: public HTTPS failed after retries' "$LOG"; then
    public_done=1
  fi
  if [[ "$local_done" == 1 && "$public_done" == 1 ]]; then
    break
  fi
  if (( i % 30 == 0 )); then echo "waiting for HTTPS tests: ${i}s"; fi
  sleep 1
done
grep -Fq 'cybermode: https fetch passed (CA+hostname+date)' "$LOG" || {
  echo "QEMU local HTTPS fixture did not pass"
  tail -120 "$LOG"
  exit 1
}
grep -Fq 'cybermode: public HTTPS passed (CA+hostname+date)' "$LOG" || {
  echo "QEMU public HTTPS page did not pass"
  tail -160 "$LOG"
  exit 1
}
grep -Fq 'cybermode: public HTTPS text # valid.x1.test-certs.letsencrypt.org' "$LOG" || {
  echo "QEMU did not fetch the expected public page body"
  tail -160 "$LOG"
  exit 1
}

# Type a complete public HTTPS address in the browser and fetch it from the guest.
act key esc
act tap 0.500 0.620
sleep 1
act tap 0.460 0.360
act type 'https://valid.x1.test-certs.letsencrypt.org/'
act key enter
for i in $(seq 1 120); do
  if grep -Fq 'cybermode: browser page loaded (verified HTTPS)' "$LOG" || \
     grep -Fq 'cybermode: browser page failed (DNS/TLS/HTTP)' "$LOG"; then
    break
  fi
  if (( i % 30 == 0 )); then echo "waiting for browser HTTPS page: ${i}s"; fi
  sleep 1
done
grep -Fq 'cybermode: browser page loaded (verified HTTPS)' "$LOG" || {
  echo "Cybermode browser failed to load the public HTTPS page"
  tail -160 "$LOG"
  exit 1
}
grep -Fq 'cybermode: browser GET https://valid.x1.test-certs.letsencrypt.org/' "$LOG" || {
  echo "Cybermode browser did not request the typed URL"
  tail -160 "$LOG"
  exit 1
}
sleep 1
shot 07-web.png
act key esc
act key 4
sleep 1
shot 08-clock.png
act key esc
act key 6
sleep 1
shot 09-system.png

for i in $(seq 1 60); do
  if grep -Fq 'cybermode: netprobe passed (QEMU host TCP)' "$LOG" || \
     grep -Fq 'cybermode: netprobe failed (QEMU host TCP)' "$LOG"; then
    break
  fi
  sleep 1
done

for marker in \
  'cybermode: open CALC' \
  'cybermode: calculator result 9' \
  'cybermode: key opens NOTES' \
  'cybermode: notes saved 5 bytes' \
  'cybermode: open FILES' \
  'cybermode: files notes bytes 5' \
  'cybermode: files preview notes.txt bytes 5' \
  'cybermode: open WEB' \
  'cybermode: netprobe passed (QEMU host TCP)' \
  'cybermode: https fetch passed (CA+hostname+date)' \
  'cybermode: https text CYBERMODE_HTTPS_OK' \
  'cybermode: public HTTPS passed (CA+hostname+date)' \
  'cybermode: public HTTPS text # valid.x1.test-certs.letsencrypt.org' \
  'cybermode: key opens CLOCK' \
  'cybermode: key opens SYSTEM'; do
  grep -Fq "$marker" "$LOG" || { echo "missing QEMU test marker: $marker"; tail -100 "$LOG"; exit 1; }
done
python3 "$HERE/verify-shots.py" "$OUT"
echo "QEMU interaction tests passed; serial log: $LOG"
ls -lh "$OUT"
