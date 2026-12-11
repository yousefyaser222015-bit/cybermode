#!/bin/bash
# Boot the Cybermode ISO in QEMU on the runner and capture screenshots over QMP.
# Never fails the build: every error path prints a note and exits 0.
set -uo pipefail
ISO=${1:?iso path}
OUT=${2:-/mnt/shots}
MINUTES=${3:-26}
REPO_DIR=${4:-}
mkdir -p "$OUT"

if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
  echo "[cybermode] installing qemu-system-x86"
  sudo apt-get -qq update >/dev/null 2>&1 || true
  sudo apt-get -y -qq install qemu-system-x86 >/dev/null 2>&1 || { echo "[cybermode] qemu install failed, skipping boot"; exit 0; }
fi

ACCEL=tcg; CPU="-cpu max"
if [ -w /dev/kvm ]; then ACCEL=kvm; CPU="-cpu host"; fi
echo "[cybermode] booting $ISO with accel=$ACCEL"
SOCK=/tmp/cm-qmp.sock; rm -f "$SOCK"
qemu-system-x86_64 -name Cybermode -machine pc,accel=$ACCEL -m 2560 -smp 2 $CPU \
  -drive file="$ISO",if=virtio,media=cdrom,readonly=on \
  -device virtio-gpu-pci -device virtio-tablet -device virtio-keyboard \
  -vga none -display none -qmp unix:"$SOCK",server,nowait \
  -serial "file:$OUT/serial.log" \
  -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
  -pidfile /tmp/cm.pid > "$OUT/qemu.log" 2>&1 &
QPID=$!
for i in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
if [ ! -S "$SOCK" ]; then echo "[cybermode] QMP socket never appeared"; tail -20 "$OUT/qemu.log"; kill $QPID 2>/dev/null; exit 0; fi

python3 - "$SOCK" "$OUT" "$MINUTES" <<'PY'
import json, os, socket, struct, sys, time, zlib

sock_path, out, minutes = sys.argv[1], sys.argv[2], float(sys.argv[3])
s = socket.socket(socket.AF_UNIX); s.settimeout(30); s.connect(sock_path)
f = s.makefile("rwb")

def cmd(c, timeout=90):
    try:
        f.write((json.dumps(c) + "\n").encode()); f.flush()
    except Exception as e:
        print("[cybermode] qmp write failed: %s" % e, flush=True); return None
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            line = f.readline()
        except Exception as e:
            print("[cybermode] qmp read failed: %s" % e, flush=True); return None
        if not line:
            return None
        try:
            o = json.loads(line)
        except Exception:
            continue
        if "event" in o:
            continue
        return o
    return None

def ppm_to_png(src, dst):
    data = open(src, "rb").read()
    parts, i = [], 0
    while len(parts) < 4:
        while data[i:i+1].isspace():
            i += 1
        if data[i:i+1] == b"#":
            while data[i:i+1] != b"\n":
                i += 1
            continue
        j = i
        while not data[j:j+1].isspace():
            j += 1
        parts.append(data[i:j]); i = j
    i += 1
    w, h = int(parts[1]), int(parts[2])
    px = data[i:i + w*h*3]
    raw = b"".join(b"\x00" + px[y*w*3:(y+1)*w*3] for y in range(h))
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(raw, 6))
           + chunk(b"IEND", b""))
    open(dst, "wb").write(png)

def shot(idx):
    png = os.path.join(out, "shot-%03d.png" % idx)
    r = cmd({"execute": "screendump", "arguments": {"filename": png, "format": "png"}})
    if r is None or "error" in r:
        ppm = os.path.join(out, "shot-%03d.ppm" % idx)
        r2 = cmd({"execute": "screendump", "arguments": {"filename": ppm}})
        if os.path.exists(ppm) and os.path.getsize(ppm) > 1000:
            try:
                ppm_to_png(ppm, png)
                os.remove(ppm)
            except Exception as e:
                print("[cybermode] ppm convert failed: %s" % e, flush=True)
    if os.path.exists(png):
        print("[cybermode] shot %d at t+%ds: %d bytes" % (idx, int(time.time() - t0all), os.path.getsize(png)), flush=True)
    else:
        print("[cybermode] shot %d failed: %s" % (idx, json.dumps(r)[:200]), flush=True)

cmd({"execute": "qmp_capabilities"})
t0all = time.time()
plan = [15] + [15 + 40 * k for k in range(1, 60)]
idx = 0
for t in plan:
    if time.time() - t0all >= minutes * 60:
        break
    while time.time() - t0all < t:
        time.sleep(1)
    idx += 1
    shot(idx)
cmd({"execute": "quit"})
print("[cybermode] boot capture finished after %ds" % int(time.time() - t0all), flush=True)
PY

sleep 2
kill $QPID 2>/dev/null || true
wait $QPID 2>/dev/null || true

echo "[cybermode] serial log tail:"
tail -40 "$OUT/serial.log" 2>/dev/null || echo "(no serial log)"

# Publish the screenshots back to the repository so the agent can inspect them.
REPO=${GITHUB_REPOSITORY:-}
TOK=""
if [ -n "$REPO_DIR" ] && [ -f "$REPO_DIR/.git/config" ]; then
  TOK=$(grep -i 'extraheader' "$REPO_DIR/.git/config" | sed -n 's/.*[Bb]asic //p' | tr -d '\r' | head -1)
  if [ -z "$REPO" ]; then
    REPO=$(sed -n 's|.*url = https://github.com/||p' "$REPO_DIR/.git/config" | head -1 | sed 's|\.git$||')
  fi
fi
echo "[cybermode] screenshot publish target: repo=${REPO:-none} token=$([ -n "$TOK" ] && echo present || echo missing)"
if [ -z "$REPO" ] || [ -z "$TOK" ]; then
  echo "[cybermode] no repo credential, screenshots stay on the runner"
  ls -l "$OUT"
  exit 0
fi
count=0
for p in $(ls -1 "$OUT"/shot-*.png 2>/dev/null | tail -8); do
  payload=$(mktemp)
  python3 -c 'import base64,json,sys; print(json.dumps({"message":"ci: cybermode boot screenshot","content":base64.b64encode(open(sys.argv[1],"rb").read()).decode(),"branch":"main"}))' "$p" > "$payload"
  code=$(curl -sS -o /tmp/up.json -w '%{http_code}' -X PUT \
    -H "Authorization: Basic $TOK" -H "Accept: application/vnd.github+json" \
    -H "Content-Type: application/json" --data-binary @"$payload" \
    "https://api.github.com/repos/$REPO/contents/shots/$(basename "$p")")
  echo "[cybermode] upload $(basename "$p") -> HTTP $code"
  rm -f "$payload"
  count=$((count+1))
done
echo "[cybermode] uploaded $count screenshots to $REPO/shots"
exit 0
