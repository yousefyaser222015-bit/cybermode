#!/bin/bash
# Cybermode identity + theme layer, applied to the OpenHarmony x86_64 ext4 images.
# Everything here is written straight into the images with debugfs (no root, no mount).
set -euo pipefail
SYS=${1:?system.img}
VENDOR=${2:-}
ASSETS=${3:-$(cd "$(dirname "$0")/.." && pwd)/assets}
W=$(mktemp -d /tmp/cybermode.XXXXXX)
dbg() { debugfs -w -R "$1" "$SYS" >/dev/null 2>&1; }
qry() { debugfs -R "$1" "$SYS" 2>/dev/null; }

put() { # put <src> <dest> <octal-mode>
  local src=$1 dst=$2 mode=$3
  dbg "rm $dst" || true
  dbg "write $src $dst"
  dbg "sif $dst mode $mode"
  dbg "sif $dst uid 0"
  dbg "sif $dst gid 0"
  qry "stat $dst" | grep -q "Type: regular" || { echo "[cybermode] FAIL: $dst not written"; return 1; }
  echo "[cybermode] wrote $dst ($(stat -c%s "$src") bytes)"
}

echo "[cybermode] 1/4 product identity"
qry "cat /system/etc/param/ohos.para" > "$W/ohos.para" || { echo "[cybermode] FAIL: ohos.para unreadable"; exit 1; }
python3 - "$W/ohos.para" "$W/ohos.para.new" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
vals = {
    "const.product.model": "CYBERMODE-X64",
    "const.product.name": '"Cybermode 1.1 Lite"',
    "const.product.manufacturer": "Cybermode Project",
    "const.product.brand": "Cybermode",
    "const.product.software.version": "Cybermode 1.1 Lite (OpenHarmony 7.0.0.39)",
    "const.product.hardwareversion": "CYBERMODE-X64-1",
}
out, seen = [], set()
for line in open(src):
    k = line.split("=", 1)[0].strip()
    if k in vals:
        out.append("%s=%s\n" % (k, vals[k]))
        seen.add(k)
    else:
        out.append(line)
for k, v in vals.items():
    if k not in seen:
        out.append("%s=%s\n" % (k, v))
out.append("persist.ace.darkmode=true\n")
new = "".join(out)
open(dst, "w").write(new)
print("[cybermode] ohos.para rewritten: %d -> %d bytes" % (len(open(src).read()), len(new)))
PY
put "$W/ohos.para.new" /system/etc/param/ohos.para 0100500

echo "[cybermode] 2/4 wallpapers"
put "$ASSETS/cybermode-wallpaper.jpeg" /system/etc/wallpaperdefault.jpeg 0100644
put "$ASSETS/cybermode-lock.jpeg" /system/etc/wallpaperlockdefault.jpeg 0100644

echo "[cybermode] 3/4 release marker"
{
  echo "Cybermode 1.1 Lite (x86_64)"
  echo "Built from OpenHarmony 7.0.0.39 standard-system x86_64_virt images"
  echo "Theme: Cybermode dark (cyan #22d3ee / magenta #f472b6 on #06080f)"
  echo "Build: $(date -u +%Y-%m-%dT%H:%M:%SZ) in GitHub Actions"
} > "$W/cybermode-release"
put "$W/cybermode-release" /system/etc/cybermode-release 0100644

if [ -n "$VENDOR" ] && [ -f "$VENDOR" ]; then
  echo "[cybermode] 4/4 vendor marker"
  dbgv() { debugfs -w -R "$1" "$VENDOR" >/dev/null 2>&1; }
  dbgv "rm /etc/cybermode-release" || true
  if dbgv "write $W/cybermode-release /etc/cybermode-release"; then
    dbgv "sif /etc/cybermode-release mode 0100644"
    echo "[cybermode] wrote vendor:/etc/cybermode-release"
  else
    echo "[cybermode] note: vendor /etc not writable, skipped"
  fi
fi
rm -rf "$W"
echo "[cybermode] identity + theme applied"
