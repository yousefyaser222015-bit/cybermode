# OpenHarmony small system on QEMU ARM, with a Cybermode UI

Proves the question from the project's own source and then builds it:

- `vendor/ohemu/qemu_small_system_demo` is `"type": "small"`, board `arm_virt`,
  kernel `liteos_a`, and its subsystem list includes the HDF display driver plus
  graphic/wms/window components. Its own `qemu_run.sh` boots it with
  `-device virtio-gpu-device,xres=960,yres=480` and `-vnc :20`, and its README says
  to connect a VNC client to port 5920.
- `qemu_ca7_mini_system_demo` is `"type": "mini"` on the same board with a
  kernel-only subsystem list, and the Cortex-M4 demo (`mps2-an386`) has no display
  driver in `device/qemu`. Mini on ARM is serial only.

`cybermode_ui.cpp` replaces `vendor/ohemu/qemu_small_system_demo/apps/src/sample_ui.cpp`
so the product builds it as `simple_ui_demo`. It is a dark lite-graphic screen
(background `#070B10`, cyan accents, CYBERMODE wordmark, four tiles, a moving
scanner dot) drawn only from `UIView` cells, so it needs no font file and no image
asset in the image.

`mkimg.py` builds the vfat disk image at the byte offsets the kernel's bootargs
expect (`rootaddr=10M rootsize=20M useraddr=30M usersize=50M`) without root,
replacing the stock script's sudo/losetup/parted path.

`vnccap.py` grabs one frame from QEMU's VNC server, which is how the screenshots
are taken on a headless runner.
