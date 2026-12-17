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

# The guest writes to a copy of the disk image, so the image that ships stays untouched
# and a second boot can be started on that same copy to prove what persisted.
DISK=/tmp/cybermode-test.img
cp -f "$IMG" "$DISK"
rm -f "$LOG"
QPID=

startqemu() {
  rm -f /tmp/ser /tmp/qmp.sock
  mkfifo /tmp/ser
  qemu-system-arm -M virt,gic-version=2,secure=on -cpu cortex-a7 -smp cpus=1 -m 1G \
    -bios "$KERNEL" -global virtio-mmio.force-legacy=false \
    -device virtio-gpu-device,xres=960,yres=480 -device virtio-tablet-device \
    -device virtio-keyboard-device \
    -display none -vnc 127.0.0.1:20 \
    -drive if=none,file="$DISK",format=raw,id=mmc -device virtio-blk-device,drive=mmc \
    -device virtio-rng-device \
    -netdev user,id=net0 -device virtio-net-device,netdev=net0,mac=12:22:33:44:55:66 \
    -qmp unix:/tmp/qmp.sock,server,nowait \
    -serial mon:stdio < /tmp/ser >> "$LOG" 2>&1 &
  QPID=$!
  exec 3> /tmp/ser
}

stopqemu() {
  exec 3>&- 2>/dev/null || true
  if [[ -n "${QPID:-}" ]] && kill -0 "$QPID" 2>/dev/null; then
    kill -TERM "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
  fi
  QPID=
  sleep 2
}

cleanup() { stopqemu; }
trap cleanup EXIT

# deterministic network proof: serve a package index and a web page on the
# host; the guest reaches it through qemu user networking at 10.0.2.2.
mkdir -p /tmp/cybermode-web
cat > /tmp/cybermode-web/cypkg-index.txt <<'EOF'
remote-notes 2.0 notes from the remote index
web-tools 1.0 tools fetched over http
EOF
cat > /tmp/cybermode-web/index.html <<'EOF'
<html><head><title>cybermode web test</title></head>
<body><h1>hello from the host</h1><p>this page crossed virtio-net and lwip.</p></body></html>
EOF
python3 -m http.server 8765 --directory /tmp/cybermode-web >/tmp/cybermode-web.log 2>&1 &
WEBPID=$!
trap 'kill $WEBPID 2>/dev/null || true; cleanup' EXIT

startqemu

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
# The app re-logs the rectangles when a window opens or a drag ends, so the last
# line for a name always describes where that rectangle is now.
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
  read -r fx fy < <(python3 -c "print(round(($cx+0.5)/960,5), round(($cy+0.5)/480,5))")
  echo "tap ui $what ${idx:-} at ${cx},${cy} -> $fx $fy"
  act tap "$fx" "$fy"
}

# dragby <dx> <dy>: grab the title bar where the app logged it and drag by dx,dy.
dragby() {
  local dx=$1 dy=$2 cx cy fx fy tx ty
  read -r cx cy < <(serial | awk '$2=="ui" && $3=="title" {x=$4; y=$5} END {print x, y}')
  if [[ -z "${cx:-}" || -z "${cy:-}" ]]; then
    echo "the app never logged a title bar rectangle" >&2
    exit 1
  fi
  read -r fx fy < <(python3 -c "print(round(($cx+0.5)/960,5), round(($cy+0.5)/480,5))")
  read -r tx ty < <(python3 -c "print(round(($cx+$dx+0.5)/960,5), round(($cy+$dy+0.5)/480,5))")
  echo "drag title bar from ${cx},${cy} by ${dx},${dy}"
  act drag "$fx" "$fy" "$tx" "$ty"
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

# The start menu is the pointer-only launcher: click START, pick Notes.
tapui start
sleep 1
shot 02-startmenu.png
grep -Fq 'cybermode: start menu open' <(serial) || {
  echo "clicking START did not open the launcher"; tail -40 "$LOG"; exit 1; }
tapui item 0
sleep 2
grep -Fq 'cybermode: open Notes' <(serial) || {
  echo "the launcher did not open Notes"; tail -40 "$LOG"; exit 1; }
grep -Fq 'cybermode: start menu picks Notes' <(serial) || {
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

# Drag the Notes window by its title bar: press, move, release. It has to follow the
# pointer and stay where it is dropped.
WIN_HOME_X=$(serial | awk '/cybermode: window Notes at/ {x=$5; y=$6} END {print x}')
WIN_HOME_Y=$(serial | awk '/cybermode: window Notes at/ {x=$5; y=$6} END {print y}')
dragby 60 40
sleep 1
shot 05-window-dragged.png
read -r DSX DSY < <(serial | awk '/cybermode: drag start/ {x=$5; y=$6} END {print x, y}')
read -r DEX DEY < <(serial | awk '/cybermode: drag end/ {x=$5; y=$6} END {print x, y}')
if [[ "${DSX:-}" != "${WIN_HOME_X:-}" || "${DSY:-}" != "${WIN_HOME_Y:-}" ]]; then
  echo "the drag did not start from the home position ($DSX,$DSY)"; exit 1
fi
MOVED_X=$((DEX - WIN_HOME_X))
MOVED_Y=$((DEY - WIN_HOME_Y))
if (( MOVED_X < 58 || MOVED_X > 62 || MOVED_Y < 38 || MOVED_Y > 42 )); then
  echo "the window moved by $MOVED_X,$MOVED_Y, the pointer moved by 60,40"
  serial | grep 'cybermode: drag' || true
  exit 1
fi
echo "dragged Notes from $WIN_HOME_X,$WIN_HOME_Y to $DEX,$DEY"

# Drag far past the corner: the window has to stop at the screen edge and above the
# taskbar instead of sliding off.
dragby 400 400
sleep 1
shot 06-window-clamped.png
read -r CEX CEY < <(serial | awk '/cybermode: drag end/ {x=$5; y=$6} END {print x, y}')
if [[ "$CEX" != "160" || "$CEY" != "112" ]]; then
  echo "the clamped drag ended at $CEX,$CEY, the screen edge is 160,112"
  serial | grep 'cybermode: drag' || true
  exit 1
fi
echo "dragging past the corner clamped the window at $CEX,$CEY"

# The complaint that started this batch: leave the app with the pointer alone.
closeapp Notes
shot 07-desktop-closed.png

# Idle check while the desktop is doing nothing: no full repaints, identical frames.
python3 "$HERE/verify-steady.py" "$LOG" "$OUT"

# Calculator: 7 + 0 = 7, clicked on the on-screen keys.
openapp 1 Calculator
shot 08-calculator.png
tapui calc 10
tapui calc 15
tapui calc 4
tapui calc 14
sleep 1
shot 09-calculator-result.png
grep -Fq 'cybermode: calculator result 7' <(serial) || {
  echo "the calculator keys did not produce 7"; tail -40 "$LOG"; exit 1; }
closeapp Calculator

# Files: open the note the editor just saved, then walk the list.
openapp 2 Files
shot 10-files.png
ROW=$(serial | awk '/cybermode: files row/ && tolower($NF) == "notes.txt" {print $4}' | tail -1)
if [[ -z "$ROW" ]]; then
  echo "notes.txt is not in the Files list"
  serial | grep 'cybermode: files row' || true
  exit 1
fi
echo "notes.txt is row $ROW"
tapui row "$ROW"
sleep 1
shot 11-files-preview.png
grep -Fq 'cybermode: files preview notes.txt bytes' <(serial) || {
  echo "the Files preview did not open notes.txt"; tail -40 "$LOG"; exit 1; }
tapui list
sleep 1
shot 12-files-list.png

DIRROW=$(serial | awk '/cybermode: files row/ && $5 == "dir" && tolower($NF) == "log" {print $4}' | tail -1)
if [[ -z "$DIRROW" ]]; then
  echo "no log directory in the Files list"
  serial | grep 'cybermode: files row' || true
  exit 1
fi
echo "log directory is row $DIRROW"
tapui row "$DIRROW"
sleep 1
shot 13-files-dir.png
tapui row 0
sleep 1
closeapp Files

openapp 3 Clock
sleep 1
shot 14-clock.png
closeapp Clock

openapp 4 System
sleep 1
shot 15-system.png
closeapp System

# Keyboard shortcuts still work alongside the pointer, and ESC closes a window.
act key 5
sleep 1
grep -Fq 'cybermode: key opens System' <(serial) || {
  echo "key 5 did not open System"; tail -40 "$LOG"; exit 1; }
act key esc
sleep 1
grep -Fq 'cybermode: close System' <(serial) || {
  echo "ESC did not close the System window"; tail -40 "$LOG"; exit 1; }

# Settings: three real toggles, each clicked on its own button and each saved to the
# storage partition. The readback line shows what the file really holds afterwards.
openapp 5 Settings
sleep 1
shot 16-settings.png
tapui setting 1
sleep 1
grep -Fq 'cybermode: setting accent amber' <(serial) || {
  echo "the AMBER accent button did not take"; tail -40 "$LOG"; exit 1; }
tapui setting 4
sleep 1
grep -Fq 'cybermode: setting clock 12' <(serial) || {
  echo "the 12 HOUR button did not take"; tail -40 "$LOG"; exit 1; }
tapui setting 6
sleep 1
grep -Fq 'cybermode: setting cards hidden' <(serial) || {
  echo "the HIDE CARDS button did not take"; tail -40 "$LOG"; exit 1; }
shot 17-settings-changed.png
closeapp Settings
sleep 1
shot 18-desktop-amber.png

# V12 window manager, pointer only: minimise Notes to the dock, restore it
# from the dock, maximise, restore the size, then leave with EXIT APP.
tapui dock 0
sleep 2
grep -Fq 'cybermode: open Notes' <(serial) || { echo "dock did not open Notes"; tail -40 "$LOG"; exit 1; }
shot 20-notes-dock.png
tapui minimize
sleep 1
grep -Fq 'cybermode: minimize Notes' <(serial) || { echo "minimise button did not minimise Notes"; tail -40 "$LOG"; exit 1; }
shot 21-minimized.png
tapui dock 0
sleep 2
grep -Fq 'cybermode: restore Notes' <(serial) || { echo "dock did not restore Notes"; tail -40 "$LOG"; exit 1; }
tapui maximize
sleep 1
grep -Fq 'cybermode: maximize Notes' <(serial) || { echo "maximise button did not maximise Notes"; tail -40 "$LOG"; exit 1; }
shot 22-maximized.png
tapui maximize
sleep 1
grep -Fq 'cybermode: unmaximize Notes' <(serial) || { echo "maximise button did not restore Notes size"; tail -40 "$LOG"; exit 1; }
tapui exit
sleep 1
grep -Fq 'cybermode: close Notes' <(serial) || { echo "EXIT APP did not close Notes"; tail -40 "$LOG"; exit 1; }
shot 23-after-exit.png

# V13 multitasking, pointer only: Notes and Calculator open together, the
# lower window is raised by clicking its exposed title bar, dragged over the
# other, minimised to reveal it, restored from the dock, and START search
# opens Clock by typing. Everything is closed again before the reboot check.
tapui dock 0
sleep 2
grep -Fq 'cybermode: open Notes' <(serial) || { echo "dock did not reopen Notes"; tail -40 "$LOG"; exit 1; }
tapui dock 1
sleep 2
grep -Fq 'cybermode: open Calculator' <(serial) || { echo "dock did not open Calculator over Notes"; tail -40 "$LOG"; exit 1; }
shot 24-multi-window.png
read -r fx fy < <(python3 -c "print(round(120.5/960,5), round(70.5/480,5))")
echo "tap exposed Notes title at 120,70 -> $fx $fy"
act tap "$fx" "$fy"
sleep 1
grep -Fq 'cybermode: focus Notes' <(serial) || { echo "clicking the lower window did not focus Notes"; tail -40 "$LOG"; exit 1; }
dragby 40 20
sleep 1
shot 25-notes-raised.png
grep -Fq 'cybermode: drag end Notes 120 76' <(serial) || { echo "Notes did not drag over Calculator"; serial | grep 'cybermode: drag' | tail -5; exit 1; }
tapui minimize
sleep 1
grep -Fq 'cybermode: minimize Notes' <(serial) || { echo "minimise did not reveal Calculator"; tail -40 "$LOG"; exit 1; }
tapui dock 0
sleep 2
grep -Fq 'cybermode: restore Notes' <(serial) || { echo "dock did not restore Notes over Calculator"; tail -40 "$LOG"; exit 1; }
tapui start
sleep 1
act type clo
sleep 1
shot 26-start-search.png
act key ret
sleep 2
grep -Fq 'cybermode: open Clock' <(serial) || { echo "START search did not open Clock"; tail -40 "$LOG"; exit 1; }
shot 27-search-clock.png
closeapp Clock
tapui dock 1
sleep 1
closeapp Calculator
tapui dock 0
sleep 1
tapui exit
sleep 1
grep -Fq 'cybermode: close Notes' <(serial) || { echo "EXIT APP did not close Notes after multitasking"; tail -40 "$LOG"; exit 1; }
shot 28-desktop-clean.png
# V16 mouse: sweep the pointer across the desktop in steps; the steady
# check plus screenshots prove no trail is left behind.
for fx in 0.15 0.30 0.45 0.60 0.75 0.85; do act move "$fx" 0.40; sleep 1; done
shot 28b-mouse-sweep.png

# V16 terminal: Unix commands, su prompt, cypkg local packages.
openapp 6 Terminal
act type help; act key ret; sleep 1
act type "echo cybermode-v16"; act key ret; sleep 1
act type ls; act key ret; sleep 1
grep -Fq 'cybermode: terminal echo cybermode-v16' <(serial) || { echo "terminal echo failed"; tail -40 "$LOG"; exit 1; }
act type su; act key ret; sleep 1
grep -Fq 'cybermode: terminal su result=simulated' <(serial) || { echo "terminal su failed"; tail -40 "$LOG"; exit 1; }
act type "cypkg install hello-notes"; act key ret; sleep 1
grep -Fq 'cybermode: cypkg install hello-notes result=local-only' <(serial) || { echo "cypkg install failed"; tail -40 "$LOG"; exit 1; }
act type ifconfig; act key ret; sleep 2
grep -Fq 'cybermode: net ifconfig' <(serial) || { echo "ifconfig failed"; tail -40 "$LOG"; exit 1; }
act type "ls /system/apps"; act key ret; sleep 1
act type "file /system/apps/notes.cmap"; act key ret; sleep 1
grep -Fq 'cybermode: terminal file /system/apps/notes.cmap kind=cmap' <(serial) || { echo "cmap file command failed"; tail -40 "$LOG"; exit 1; }
act type apps; act key ret; sleep 1
grep -Fq 'cybermode: terminal apps cmap=3' <(serial) || { echo "system apps not listed"; tail -40 "$LOG"; exit 1; }
# default cypkg repo is https on github: this proves tls + cert verify
act type "cypkg update"; act key ret; sleep 12
grep -Fq 'cybermode: tls handshake raw.githubusercontent.com result=verified' <(serial) || { echo "cypkg https tls handshake failed"; tail -60 "$LOG"; exit 1; }
grep -Fq 'cybermode: cypkg update result=ok' <(serial) || { echo "cypkg update over https failed"; tail -60 "$LOG"; exit 1; }
act type "curl https://example.com/"; act key ret; sleep 12
grep -Fq 'cybermode: tls handshake example.com result=verified' <(serial) || { echo "curl https tls failed"; tail -60 "$LOG"; exit 1; }
grep -Fq 'result=https-200' <(serial) || { echo "curl https fetch failed"; tail -60 "$LOG"; exit 1; }
shot 29b-terminal-https.png
act type "cypkg repo http://10.0.2.2:8765/cypkg-index.txt"; act key ret; sleep 1
act type "cypkg update"; act key ret; sleep 6
grep -Fq 'cybermode: cypkg update result=ok' <(serial) || { echo "cypkg update over http failed"; tail -60 "$LOG"; exit 1; }
act type "cypkg install remote-notes"; act key ret; sleep 1
grep -Fq 'cybermode: cypkg install remote-notes result=remote-index' <(serial) || { echo "cypkg remote install failed"; tail -40 "$LOG"; exit 1; }
act type "cypkg doctor"; act key ret; sleep 1
act type "curl http://10.0.2.2:8765/"; act key ret; sleep 6
grep -Fq 'result=http-200' <(serial) || { echo "curl over virtio-net failed"; tail -60 "$LOG"; exit 1; }
shot 29-terminal.png
act type exit; act key ret; sleep 1
closeapp Terminal

# V16 browser: local pages by link, offline boundary in the log.
openapp 7 Browser
shot 30-browser.png
tapui browserlink 1
sleep 1
grep -Fq 'cybermode: browser open local=cybermode://about result=ok' <(serial) || { echo "browser link failed"; tail -40 "$LOG"; exit 1; }
act key ret; sleep 1
for i in $(seq 1 24); do act key backspace; done
act type "http://10.0.2.2:8765/"; act key ret; sleep 6
grep -Fq 'cybermode: browser web done http 200' <(serial) || { echo "browser http fetch failed"; tail -60 "$LOG"; exit 1; }
shot 30b-browser-web.png
act key ret; sleep 1
for i in $(seq 1 24); do act key backspace; done
act type "https://example.com/"; act key ret; sleep 12
grep -Fq 'cybermode: browser web done https 200' <(serial) || { echo "browser https fetch failed"; tail -60 "$LOG"; exit 1; }
shot 30c-browser-https.png
closeapp Browser

openapp 8 Calendar
sleep 1
shot 31-calendar.png
closeapp Calendar

openapp 9 Tasks
act type "ship v16"; act key ret; sleep 1
grep -Fq 'cybermode: tasks saved' <(serial) || { echo "task save failed"; tail -40 "$LOG"; exit 1; }
tapui task 0
sleep 1
shot 32-tasks.png
closeapp Tasks

# V16 connectivity: preferences saved, hardware honestly not detected.
openapp 5 Settings
tapui tab 1
sleep 1
grep -Fq 'cybermode: probe wifi=' <(serial) || { echo "connectivity probe missing"; tail -40 "$LOG"; exit 1; }
tapui setting 8
sleep 1
tapui setting 10
sleep 1
grep -Fq 'cybermode: setting wifi-pref on' <(serial) || { echo "wifi pref failed"; tail -40 "$LOG"; exit 1; }
grep -Fq 'cybermode: setting bluetooth-pref on' <(serial) || { echo "bluetooth pref failed"; tail -40 "$LOG"; exit 1; }
shot 33-connectivity.png
closeapp Settings

# V16 packages: .cmap system apps read-only, .hap inspected + registered.
openapp 2 Files
SYSROW=$(serial | awk '/cybermode: files row/ && $5 == "sysapps" {print $4}' | tail -1)
if [[ -z "$SYSROW" ]]; then
  echo "system-apps entry is not in the Files list"
  serial | grep 'cybermode: files row' || true
  exit 1
fi
tapui row "$SYSROW"
sleep 1
grep -Fq 'cybermode: files enter /system/apps' <(serial) || { echo "did not enter /system/apps"; tail -40 "$LOG"; exit 1; }
CMAPROW=$(serial | awk '/cybermode: files row/ && $5 == "cmap" {print $4}' | tail -1)
if [[ -z "$CMAPROW" ]]; then
  echo "no .cmap app in /system/apps"
  serial | grep 'cybermode: files row' || true
  exit 1
fi
tapui row "$CMAPROW"
sleep 1
grep -Fq 'cybermode: cmap info' <(serial) || { echo "cmap info failed"; tail -40 "$LOG"; exit 1; }
shot 34b-cmap-info.png
tapui list
sleep 1
tapui row 0
sleep 1
grep -Fq 'cybermode: files up to /storage/data' <(serial) || { echo "up from system apps failed"; tail -40 "$LOG"; exit 1; }
HAPROW=$(serial | awk '/cybermode: files row/ && $5 == "hap" {print $4}' | tail -1)
if [[ -z "$HAPROW" ]]; then
  echo "demo.hap is not recognised in the Files list"
  serial | grep 'cybermode: files row' || true
  exit 1
fi
tapui row "$HAPROW"
sleep 1
grep -Fq 'cybermode: hap info demo.hap' <(serial) || { echo "hap info failed"; tail -40 "$LOG"; exit 1; }
shot 34-hap-info.png
tapui hapinstall
sleep 1
grep -Fq 'cybermode: hap install demo.hap result=registered' <(serial) || { echo "hap install failed"; tail -40 "$LOG"; exit 1; }
tapui list
sleep 1
closeapp Files

readback=$(serial | grep 'settings readback' | tail -1)
if [[ "$readback" != *"accent=amber clock24=0 cards=0 wifi=1 bluetooth=1"* ]]; then
  echo "the settings file does not hold the three toggles: $readback"
  serial | grep 'settings' | tail -10 || true
  exit 1
fi
echo "settings file holds: ${readback#*readback }"

# Reboot the machine for real and check the app reads the same three values back.
# The first guest is stopped and a new QEMU process boots the same disk, so this is a
# cold boot of the board rather than a reload inside the running app.
# "settings loaded" is printed once per process start, so it counts boots.
boots_before=$(serial | awk '/cybermode: settings loaded/ {n++} END {print n+0}')
echo "rebooting the machine (boot $boots_before), the settings must survive"
stopqemu
startqemu
booted=0
for i in $(seq 1 240); do
  boots_now=$(serial | awk '/cybermode: settings loaded/ {n++} END {print n+0}')
  if (( boots_now > boots_before )); then booted=1; break; fi
  if (( i % 20 == 0 )); then echo "waiting for the guest to boot again: ${i}s"; fi
  sleep 1
done
if [[ "$booted" != 1 ]]; then
  echo "the guest did not come back after the reboot"
  tail -60 "$LOG" || true
  exit 1
fi
for i in $(seq 1 60); do
  if serial | grep -q 'cybermode: ui start'; then break; fi
  sleep 1
done
sleep 3
shot 19-reboot-desktop.png
boots_after=$(serial | awk '/cybermode: settings loaded/ {n++} END {print n+0}')
if (( boots_after < 2 )); then
  echo "the app only started $boots_after time(s), the reboot did not happen"
  exit 1
fi
# Isolate the first "settings loaded" line printed after the reboot: earlier
# lines belong to previous boots (the first boot legitimately loads defaults).
# The log line names the fields wifi_pref/bluetooth_pref, unlike the settings
# file itself, which stores wifi=/bluetooth=.
after_boot=$(serial | grep 'settings loaded' | sed -n "$((boots_before + 1))p")
if [[ "$after_boot" != *"accent=amber clock24=0 cards=0 wifi_pref=1 bluetooth_pref=1"* ]]; then
  echo "the settings did not survive the reboot: $after_boot"
  serial | grep 'settings loaded' || true
  exit 1
fi
echo "after the reboot the app loaded: ${after_boot#*loaded }"

for marker in \
  'cybermode: ui start' \
  'cybermode: start menu open' \
  'cybermode: start menu picks Notes' \
  'cybermode: drag start Notes' \
  'cybermode: drag end Notes' \
  'cybermode: close Notes' \
  'cybermode: open Calculator' \
  'cybermode: close Calculator' \
  'cybermode: calculator result 7' \
  'cybermode: open Files' \
  'cybermode: files notes bytes' \
  'cybermode: files preview notes.txt bytes' \
  'cybermode: files enter /storage/data/log' \
  'cybermode: files up to /storage/data' \
  'cybermode: close Files' \
  'cybermode: open Clock' \
  'cybermode: close Clock' \
  'cybermode: open System' \
  'cybermode: close System' \
  'cybermode: key opens System' \
  'cybermode: open Settings' \
  'cybermode: setting accent amber' \
  'cybermode: setting clock 12' \
  'cybermode: setting cards hidden' \
  'cybermode: settings saved' \
  'cybermode: settings readback' \
  'cybermode: minimize Notes' \
  'cybermode: restore Notes' \
  'cybermode: maximize Notes' \
  'cybermode: unmaximize Notes' \
  'cybermode: focus Notes' \
  'cybermode: start search clo' \
  'cybermode: boot splash done' \
  'cybermode: probe wifi=' \
  'cybermode: open Terminal' \
  'cybermode: terminal echo cybermode-v16' \
  'cybermode: terminal su result=simulated' \
  'cybermode: cypkg install hello-notes result=local-only' \
  'cybermode: open Browser' \
  'cybermode: browser open local=cybermode://about result=ok' \
  'cybermode: open Calendar' \
  'cybermode: open Tasks' \
  'cybermode: tasks saved' \
  'cybermode: setting wifi-pref on' \
  'cybermode: setting bluetooth-pref on' \
  'cybermode: hap info demo.hap' \
  'cybermode: hap install demo.hap result=registered' \
  'cybermode: net ifconfig' \
  'cybermode: cypkg update result=ok' \
  'cybermode: cypkg install remote-notes result=remote-index' \
  'cybermode: browser web done http 200' \
  'cybermode: browser web done https 200' \
  'cybermode: tls handshake example.com result=verified' \
  'cybermode: tls handshake raw.githubusercontent.com result=verified' \
  'cybermode: system apps dir=/system/apps cmap=3 result=ready' \
  'cybermode: files enter /system/apps' \
  'cybermode: cmap info' \
  'cybermode: terminal apps cmap=3' \
  'cybermode: close Settings'; do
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
echo "QEMU pointer-only desktop tests passed; serial log: $LOG"
ls -lh "$OUT"
