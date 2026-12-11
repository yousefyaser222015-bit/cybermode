# Cybermode 1.0 (x86_64)

An OpenHarmony 7.0 based system for x86_64, rebuilt as **Cybermode**: dark identity, its own
colour scheme, a Cybermode GRUB boot menu, Cybermode wallpapers baked into the system image,
and Cybermode product identity in the system itself. Built by GitHub Actions into a hybrid
BIOS + UEFI ISO you can boot in QEMU, or in Limbo x86 PC on Android.

This repository is a fork of [`dlnraja/harmonyos-x64`](https://github.com/dlnraja/harmonyos-x64)
(MIT), whose ISO assembly, installer initramfs and QEMU test recipe made this possible. The
OpenHarmony system images come from the community build
[`harmony-contrib/ohos-qemu`](https://github.com/harmony-contrib/ohos-qemu) release `v20261204`
(`openharmony-qemu-x86_64-x86_64_virt-2in1.tar.gz`), OpenHarmony 7.0.0.39 standard system.

## What "Cybermode" actually is here

Real changes written into the images, not a mockup:

| Layer | What changed | Where |
| --- | --- | --- |
| Boot menu | Cybermode branding, dark background image, cyan/magenta palette, live entry is the default (nothing is written to disk) | `src/grub/iso-grub.cfg.in`, `assets/grub-bg.png` |
| Installed bootloader | Cybermode entry names and palette | `src/grub/disk-grub.cfg.in` |
| Product identity | `const.product.model=CYBERMODE-X64`, `name="Cybermode 1.0"`, `brand=Cybermode`, `manufacturer=Cybermode Project`, software version string | `system.img:/system/etc/param/ohos.para` |
| Desktop + lock wallpaper | Cybermode dark artwork (1512x1008) replacing the OpenHarmony default | `system.img:/system/etc/wallpaperdefault.jpeg`, `wallpaperlockdefault.jpeg` |
| Dark mode attempt | `persist.ace.darkmode=true` added to the param set for the ArkUI framework | `system.img:/system/etc/param/ohos.para` |
| Release marker | `Cybermode 1.0 (x86_64)` with build stamp | `system.img:/system/etc/cybermode-release`, `vendor.img:/etc/cybermode-release` |
| Medium | ISO volume label `CYBERMODE`, Cybermode `README.txt` | build |

The Cybermode layer is applied by `scripts/cybermode-apply.sh`, which writes into the ext4
images with `debugfs` (no mount, no root).

## Build

GitHub Actions, workflow `kernel-and-iso` (workflow_dispatch). The runner:

1. downloads the `ohos-qemu` prebuilt x86_64 images (1.1 GB),
2. passes the release `bzImage` through unchanged (`kernel/build-kernel-pc.sh`): a rebuilt
   kernel from a different tree breaks the OpenHarmony 7.0 userspace ABI,
3. applies the Cybermode layer to `system.img` and `vendor.img`,
4. assembles the hybrid BIOS/UEFI ISO with GRUB 2 (`scripts/build-iso.sh`),
5. boots that ISO in QEMU on the runner and captures screenshots over QMP
   (`scripts/cybermode-boot-shots.sh`),
6. uploads the ISO as a workflow artifact.

## Run it

QEMU, UEFI firmware, virtio-gpu (this is the exact configuration the build uses to prove
the boot):

```bash
qemu-system-x86_64 -name Cybermode -machine q35 -m 3072 -smp 2 -cpu max \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=OVMF_VARS_4M.fd \
  -drive file=cybermode-1.0-x86_64.iso,media=cdrom,readonly=on \
  -device virtio-gpu-pci -device virtio-tablet -device virtio-keyboard \
  -vga none -boot order=d
```

On Debian/Ubuntu install `qemu-system-x86` and `ovmf`, and copy
`/usr/share/OVMF/OVMF_VARS_4M.fd` to the file you pass above.

Two things matter:

- **UEFI, not BIOS.** Booting this medium under SeaBIOS with the CD attached as a virtio
  device never reached the kernel (blank screen, empty serial log). UEFI + the CD on the
  AHCI controller + `virtio-gpu` is the path that boots.
- **virtio-gpu.** With a plain VGA adapter OpenHarmony's `foundation` process has no
  `/dev/dri/renderD128` and the desktop does not come up.

Limbo x86 PC (Android): its x86 emulator offers only std / cirrus / vmware VGA
(`virtio-gpu-pci` is in its VGA list for arm/arm64 only), so the desktop most likely will not
come up there. You can try `-device virtio-gpu-pci` in Limbo's Advanced args field, or use
Termux with `qemu-system-x86_64`, which is the same path that works on a PC.

## Status and limits

- Experimental, VM only. The installer erases the disk you select. Do not run it on a PC whose
  data you care about.
- The system is OpenHarmony 7.0 standard system for x86_64 (2in1 device profile). Not
  commercial HarmonyOS, no Google services, no Play Store.
- Hardware support beyond QEMU/TCG is untested.
- The full OpenHarmony compile from source is not part of this repository: it needs far more
  disk than a hosted runner provides. The system images are the community prebuilt ones.

## Licence

Fork content follows the upstream repository's MIT licence (`LICENSE`). OpenHarmony components
keep their own licences (`NOTICE`, and `NOTICE.txt` inside the images).
