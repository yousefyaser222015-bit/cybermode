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
} > "$REPORT"
echo "[slim] after: image $((AFTER/1048576)) MB, used $((AFTER_USED/1048576)) MB"
cat "$REPORT" | head -6
