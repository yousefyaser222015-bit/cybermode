#!/bin/bash
# Cybermode-lite: remove the payload a desktop demo does not need, then shrink the
# ext4 filesystem so the ISO gets smaller too.
#   usage: cybermode-slim.sh <system.img> <slim-dir> [report-file]
# The removal lists in <slim-dir> were generated from the stock image tree and are
# committed, so what is removed is auditable.
set -euo pipefail
SYS=${1:?system.img}
SLIM=${2:?slim dir with remove-files.txt / remove-dirs.txt}
REPORT=${3:-/tmp/cybermode-slim-report.txt}
BEFORE=$(stat -c%s "$SYS")
BEFORE_USED=$(dumpe2fs -h "$SYS" 2>/dev/null | awk '/^Block count/{c=$3} /^Free blocks/{f=$3} END{printf "%d", (c-f)*4096}')

echo "[slim] before: image $((BEFORE/1048576)) MB, used $((BEFORE_USED/1048576)) MB"
CMDS=$(mktemp)
{
  echo "cd /"
  # files first, then directories deepest-first
  sed -n 's|^/||p' "$SLIM/remove-files.txt" | sed 's|^|rm |'
  sed -n 's|^/||p' "$SLIM/remove-dirs.txt"  | sed 's|^|rmdir |'
} > "$CMDS"
echo "[slim] applying $(wc -l < "$CMDS") debugfs operations"
debugfs -w -f "$CMDS" "$SYS" 2>&1 | grep -viE 'debugfs [0-9]|^$' | tail -5 || true
rm -f "$CMDS"

# ---- feature libraries for apps and hardware the demo no longer has ----
LIBS_LIST=${SLIM}/remove-libs.txt
LIB_REMOVED=0
if [ -f "$LIBS_LIST" ]; then
  PAT=$(grep -vE '^[[:space:]]*(#|$)' "$LIBS_LIST" | paste -sd'|' - || true)
  if [ -n "${PAT:-}" ]; then
    LCMD=$(mktemp)
    for d in lib64 lib; do
      if debugfs -R "stat /system/$d" "$SYS" 2>/dev/null | grep -q 'Type: directory'; then
        debugfs -R "ls -l /system/$d" "$SYS" 2>/dev/null | awk '{print $NF}' | grep -iE "$PAT" \
          | while read -r n; do echo "rm /system/$d/$n"; done >> "$LCMD" || true
      fi
    done
    LIB_REMOVED=$(wc -l < "$LCMD" || echo 0)
    if [ "${LIB_REMOVED:-0}" -gt 0 ]; then
      echo "[slim] removing $LIB_REMOVED feature libraries:"
      sed 's|^rm /system/||' "$LCMD" | sort | tr '\n' ' ' | fold -w 180 | sed 's/^/    /'
      echo
      debugfs -w -f "$LCMD" "$SYS" >/dev/null 2>&1 || true
    else
      echo "[slim] no feature libraries matched"
    fi
    rm -f "$LCMD"
  fi
fi

if [ -f "$SLIM/workspace.json" ]; then
  echo "[slim] writing the curated launcher layout"
  WCMD=$(mktemp)
  {
    echo "cd /"
    echo "rm system/etc/hw_launcher_default_workspace.json"
    echo "write $SLIM/workspace.json system/etc/hw_launcher_default_workspace.json"
    echo "sif system/etc/hw_launcher_default_workspace.json mode 0100644"
    echo "sif system/etc/hw_launcher_default_workspace.json uid 0"
    echo "sif system/etc/hw_launcher_default_workspace.json gid 0"
  } > "$WCMD"
  debugfs -w -f "$WCMD" "$SYS" >/dev/null 2>&1 || true
  rm -f "$WCMD"
  debugfs -R "cat system/etc/hw_launcher_default_workspace.json" "$SYS" 2>/dev/null | head -2
fi

echo "[slim] fsck + shrink"e2fsck -fy "$SYS" >/dev/null 2>&1 || true
resize2fs -M "$SYS" >/dev/null 2>&1 || { echo "[slim] resize2fs -M failed"; e2fsck -fy "$SYS" >/dev/null 2>&1 || true; resize2fs -M "$SYS" >/dev/null 2>&1 || true; }
# leave a little room so the system can still write to sys_prod-like paths
MINBLOCKS=$(dumpe2fs -h "$SYS" 2>/dev/null | awk '/^Block count/{print $3}')
if [ "$MINBLOCKS" -lt 524288 ]; then
  resize2fs "$SYS" $(( MINBLOCKS + 4096 )) >/dev/null 2>&1 || true
fi
e2fsck -fy "$SYS" >/dev/null 2>&1 || true

AFTER=$(stat -c%s "$SYS")
AFTER_USED=$(dumpe2fs -h "$SYS" 2>/dev/null | awk '/^Block count/{c=$3} /^Free blocks/{f=$3} END{printf "%d", (c-f)*4096}')
{
  echo "Cybermode-lite removal report ($(date -u +%Y-%m-%dT%H:%M:%SZ))"
  echo "system.img before: $((BEFORE/1048576)) MB image, $((BEFORE_USED/1048576)) MB used"
  echo "system.img after : $((AFTER/1048576)) MB image, $((AFTER_USED/1048576)) MB used"
  echo "removed apps: $(grep -c '^/system/app/' "$SLIM/remove-dirs.txt") app bundles"
  echo "removed files: $(wc -l < "$SLIM/remove-files.txt")"
  echo
  echo "app bundles removed:"
  sed -n 's|^/system/app/||p' "$SLIM/remove-dirs.txt" | sort | sed 's/^/  - /'
  echo
  echo "other files removed:"
  grep -v '^/app/' "$SLIM/remove-files.txt" | sed 's/^/  - /'
  echo
  echo "feature libraries removed: ${LIB_REMOVED:-0} (patterns in slim/remove-libs.txt)"
} > "$REPORT"

# ---- what is still big, so the next cut has data ----
INV=$(mktemp -d)
if [ "$(id -u)" = "0" ] && mount -o loop,ro "$SYS" "$INV" 2>/dev/null; then
  {
    echo
    echo "largest directories left in /system (MB):"
    du -x -m --max-depth=2 "$INV/system" 2>/dev/null | sort -rn | head -25 | awk '{printf "  %5d  %s\n", $1, $2}'
    echo
    echo "largest files left in /system (MB):"
    find "$INV/system" -type f -size +6M -printf '%s %p\n' 2>/dev/null | sort -rn | head -20 \
      | awk '{printf "  %5d  %s\n", $1/1048576, $2}'
  } | tee -a "$REPORT"
  umount "$INV" 2>/dev/null || true
else
  echo "[slim] could not mount the image read-only for the payload inventory"
fi
rmdir "$INV" 2>/dev/null || true
echo "[slim] after: image $((AFTER/1048576)) MB, used $((AFTER_USED/1048576)) MB"
cat "$REPORT" | head -6
