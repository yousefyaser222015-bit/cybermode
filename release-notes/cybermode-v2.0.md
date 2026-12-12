Cybermode 2.0 for x86_64: the OpenHarmony 7.0 standard-system x86_64_virt base,
slimmed for CPU emulation on a phone, with the Cybermode identity, dark
wallpapers and the Cybermode boot menu.

## Sizes

* ISO: 1,842.7 MiB (1,932,200,000 bytes), compressed to 518,579,764 bytes
* sha256 of the ISO: `1906c2c81e7bfd169db8f3903a6f68e2a96bc6c3c037b5284cbd1a1dec5b3b59`
* system image: 2,048 MB image with 1,999 MB used -> 1,568 MB image with 1,472 MB used

## What was removed

48 app bundles, 510.7 MB of payload, and the phone-only apps are gone
completely: dialer and call UI, call recorder and call settings, SMS/MMS,
contacts and contacts data, telephony data, SIM card management, emergency
communication, Bluetooth and portal login UI, camera, photos, calendar, file
manager, vAssistant, tips, updater, permission manager, privacy centre,
screenshot, floating navigation, and the sample apps.

43 hardware libraries went with them: Bluetooth, NFC, RIL and telephony, SIM,
camera, print/CUPS, wearable.

Kept on purpose: Note, Calculator, Sound Recorder, Settings and the system UI.
The dock shows Note, Calculator and Sound Recorder.

A wider library cut (media library, screenshot, calendar, contacts, ringtone,
updater, cast, DLP) freed another 79 MB but made OpenHarmony init panic four
seconds into boot, so it was backed out. That is also why the ISO did not get
smaller than 1.1 Lite: the app cut is what moved the image, and the image is
already at its floor for this payload.

## Boot, measured

QEMU with software CPU emulation (TCG), 2 vCPU, 1536 MB RAM, virtio-gpu:

* SeaBIOS, no UEFI firmware needed: desktop in 88 s on the build runner,
  389 s and 433 s on later, busier runners.
* UEFI: 88 s on the same runner.
* 1024 MB RAM: no desktop.
* 1 vCPU: no desktop within 12 minutes, so give it two cores.

Host load moves these numbers by a factor of five, so treat 88 s as the best
case on a fast x86_64 host and the minutes range as normal. A phone is an
aarch64 host emulating x86_64, which is slower again.

## Mouse

The pointer renders, follows the absolute tablet and highlights the icon under
it, and clicking the Note icon on the dock opens Note (16 s to appear under
TCG). Mouse input works.

## Run it in Termux on Android

```bash
pkg update
pkg install qemu-system-x86-64-headless xz
unxz cybermode-2.0-x86_64.iso.xz

qemu-system-x86_64 \
  -machine pc -accel tcg,thread=multi -cpu max -m 1536 -smp 2 \
  -drive file=cybermode-2.0-x86_64.iso,media=cdrom,readonly=on,if=ide \
  -device virtio-gpu-pci -vga none \
  -device virtio-tablet -device virtio-keyboard \
  -display vnc=127.0.0.1:1 -boot order=d
```

Then connect a VNC viewer on the phone to `127.0.0.1:1`. `virtio-vga` also
works if `virtio-gpu-pci` is missing from that QEMU build; plain std, cirrus and
vmware VGA do not, because this kernel has no DRM driver for them and the
compositor never gets a display.

Give it five to fifteen minutes on a phone before deciding it is stuck.

## Limits

Experimental, VMs only. The installer erases the disk you pick. Not affiliated
with OpenHarmony or Huawei.
