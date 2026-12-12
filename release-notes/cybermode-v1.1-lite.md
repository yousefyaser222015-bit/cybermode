Cybermode 1.1 Lite for x86_64: the same OpenHarmony 7.0 standard-system
x86_64_virt base, with 510.7 MB of unused app payload removed (48 bundles),
a compacted system image, the Cybermode identity, dark wallpapers and the
Cybermode boot menu.

Sizes, before -> after:
* ISO: 2,435,530,752 -> 1,932,183,552 bytes (2.32 GiB -> 1.80 GiB)
* system.img: 2,048 MB image with 1,999 MB used -> 1,568 MB image with 1,489 MB used

Measured on a GitHub runner with QEMU/TCG, 2 vCPU, UEFI + virtio-gpu:
time to desktop 77 s (stock) -> 33 s at 2048 MB RAM, 66 s at 1536 MB RAM.
1024 MB RAM does not reach the desktop.

What was removed: 48 app bundles the demo does not need (contacts, mms, camera,
photos, calendar, file manager, telephony/call UI, Bluetooth UI, vAssistant,
tips, update app, permission manager, media library data, and other
device-only apps), with the full list in `bench/<run>/cybermode-slim-report.txt`.
Kept apps: Note, Calculator, Sound Recorder, Settings and the system UI, so the
dock is not empty.

Experimental, VMs only. Needs UEFI firmware and a virtio-gpu display adapter;
with a plain VGA adapter OpenHarmony's compositor has no DRM device and the
desktop does not come up. The installer erases the disk you pick.

Download `cybermode-1.1-lite-x86_64.iso.xz` (523,005,100 bytes), then:
`unxz cybermode-1.1-lite-x86_64.iso.xz`

Verified: ISO sha256 45c3bade4cbfd2857fcd7c149650d7a267a39f353ebb385aadf19112acbaf7c8.
