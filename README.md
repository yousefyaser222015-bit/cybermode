# Cybermode 2.0 (x86_64)

An OpenHarmony 7.0 based system for x86_64, rebuilt as **Cybermode**: dark identity, its own
colour scheme, a Cybermode GRUB boot menu, Cybermode wallpapers baked into the system image, and
Cybermode product identity in the system itself. Built by GitHub Actions into a hybrid BIOS + UEFI
ISO you can boot in QEMU.

1.1 Lite is the trimmed build: 522 MB of unused app payload removed, the system image compacted,
and measured boot times.

| | 1.0 | 1.1 Lite |
| --- | --- | --- |
| ISO | 2,435,530,752 B (2.32 GiB) | 1,932,185,600 B (1.80 GiB) |
| system.img | 2048 MB (1999 MB used) | 1568 MB (1508 MB used) |
| payload removed | - | 522 MB |
| app bundles | 65 | 14 |
| time to desktop, 2 vCPU / 2048 MB, TCG | 78 s | 44 s |
| time to desktop, 2 vCPU / 1536 MB, TCG | not tested | 66 s |
| time to desktop, 2 vCPU / 1024 MB, TCG | - | does not reach it (watchdog hang) |

Boot times are wall clock from power-on to the desktop, measured by screenshotting the VM every
10 s and stopping when the Cybermode wallpaper is on screen, in QEMU with TCG (no KVM) on a
GitHub runner. Real hardware or KVM is faster.

## What was removed, and why it is safe

`slim/remove-files.txt` and `slim/remove-dirs.txt` are the exact list; the build also writes
`cybermode-slim-report.txt` next to the ISO. Removed: 51 app bundles that a desktop demo does not
need (web engine 144 MB, voice assistant 138 MB, photos, calendar, camera, file manager, contacts,
messages, phone UI, updater, print/scan, wallpaper extras, sample apps), plus the traditional
Chinese and colour emoji fonts and the sample audio/notice files.

Every init service is kept. An earlier attempt that disabled 33 service configs made init retry
the missing services 96 times, which cost more boot time than the services themselves; the
benchmarks above are with all services enabled.

The system image cannot be compacted in place (`resize2fs -M` cannot move blocks), so the build
copies the file tree into a smaller filesystem with `rsync -aHAX` as root, preserving ownership
and SELinux labels, then shrinks that.

## Run it

QEMU, UEFI firmware, virtio-gpu (this is the exact configuration the build uses to prove the boot):

```bash
qemu-system-x86_64 -name Cybermode -machine q35 -m 2048 -smp 2 -cpu max \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=OVMF_VARS_4M.fd \
  -drive file=cybermode-2.0-x86_64.iso,media=cdrom,readonly=on \
  -device virtio-gpu-pci -device virtio-tablet -device virtio-keyboard \
  -vga none -boot order=d
```

On Debian/Ubuntu install `qemu-system-x86` and `ovmf`, and copy
`/usr/share/OVMF/OVMF_VARS_4M.fd` to the file you pass above. 1536 MB of guest RAM is enough;
1024 MB hangs.

Two things matter, and both are measured, not assumed:

- **virtio-gpu.** With a plain VGA adapter the kernel in this image has no DRM driver, so
  `/dev/dri/renderD128` never appears, the render service cannot start and the desktop never
  comes up (verified with both `-vga std` and `-vga vmware`; the vmware one additionally logs
  `vmwgfx ... unsupported hypervisor`).
- **UEFI.** Booting this medium under SeaBIOS with the CD attached as a virtio device never
  reached the kernel at all.

Limbo x86 PC (Android): its x86 emulator offers only std / cirrus / vmware VGA
(`virtio-gpu-pci` is in its VGA list for arm/arm64 only, checked in limboemu/limbo
ArchDefinitions.java), so the desktop will not come up there with the stock graphics options.
Try `-device virtio-gpu-pci` in Limbo's Advanced args field, or use Termux with
`qemu-system-x86_64`, which is the same path that works on a PC.

## Run it on an Android phone (Termux + QEMU)

No UEFI firmware is needed here: the ISO boots under the plain SeaBIOS firmware that ships
with QEMU, and only the display adapter has to be virtio.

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

Then open a VNC viewer app on the phone and connect to `127.0.0.1:1`. The VNC session carries
both the screen and your finger as the mouse.

If QEMU reports `virtio-gpu-pci` as an unknown device, that build has no virtio display and
OpenHarmony cannot bring the desktop up on a plain VGA adapter. Check with
`qemu-system-x86_64 -device help | grep virtio-gpu`.

## Cybermode changes that are real

| Layer | What changed | Where |
| --- | --- | --- |
| Boot menu | Cybermode branding, dark background image, cyan/magenta palette, live entry is the default, quiet boot | `src/grub/iso-grub.cfg.in`, `assets/grub-bg.png` |
| Product identity | `const.product.model=CYBERMODE-X64`, `name="Cybermode 1.1 Lite"`, brand, manufacturer, version string | `system.img:/system/etc/param/ohos.para` |
| Desktop + lock wallpaper | Cybermode dark artwork (1512x1008) | `system.img:/system/etc/wallpaperdefault.jpeg` |
| Release marker | `Cybermode 1.1 Lite (x86_64)` with build stamp | `system.img:/system/etc/cybermode-release`, `vendor.img:/etc/cybermode-release` |
| Medium | ISO label `CYBERMODE`, Cybermode `README.txt` | build |

The app chrome colours are still OpenHarmony's defaults: those live in compiled app resources and
would need those packages rebuilt. `persist.ace.darkmode=true` is set as an attempt; there is no
evidence it changes the rendering.

## Build

GitHub Actions, workflow `cybermode-build` (workflow_dispatch or a `cybermode-v*` tag). The runner
downloads the `ohos-qemu` prebuilt x86_64 images, applies the Cybermode layer, applies the slim
list, compacts the system image, assembles the ISO with GRUB 2, boots it in QEMU to measure time
to desktop, and uploads the ISO. The images are the community prebuilt ones from
[`harmony-contrib/ohos-qemu`](https://github.com/harmony-contrib/ohos-qemu) `v20261204`
(OpenHarmony 7.0.0.39 standard system, x86_64_virt, 2in1). A full OpenHarmony compile from source
does not fit a hosted runner and is not part of this repository.

This repository is a fork of [`dlnraja/harmonyos-x64`](https://github.com/dlnraja/harmonyos-x64)
(MIT), whose ISO assembly, installer initramfs and QEMU test recipe made this possible.

## Status and limits

- Experimental, VM only. The installer erases the disk you select.
- Not commercial HarmonyOS: no Google services, no Play Store, no AppGallery.
- Hardware support beyond QEMU/TCG is untested.
- The remaining weight is OpenHarmony's native library set (about 1.1 GB of `.so` files). Cutting
  that needs a minimal product rebuild from source, not a hosted runner.


## Also in this repo: Cybermode Lite Desktop on QEMU ARM

The `ohos-small-arm` branch builds OpenHarmony 5.0.3 LiteOS-A for QEMU ARM with a direct-framebuffer desktop and lightweight Notes, Calculator, Files, Clock, System, and HTTPS text-browser screens. It has no compositor or window manager; Web accepts an HTTPS address, validates it with the embedded ISRG Root X1, converts basic HTML to readable text, and supports keyboard scrolling. It is intentionally not a JavaScript/CSS graphical browser.

- [ARM build and usage guide](ohos-small-arm/README.md)
- [ARM source and QEMU workflow](https://github.com/yousefyaser222015-bit/cybermode/tree/ohos-small-arm/ohos-small-arm)
