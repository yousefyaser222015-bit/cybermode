#!/usr/bin/env python3
"""Turn the qemu_small_system_demo product into kernel + framebuffer only.

Run from the OpenHarmony source root. Replaces the product config, the product's
sample app and its init config so the image contains:

  * LiteOS-A kernel with the QEMU virtio drivers (device/qemu/drivers: virtgpu,
    virtinput, virtblock, virtrng), which register /dev/fb0 with mmap support,
  * HDF core, which those drivers are written against,
  * init and a shell,
  * one user app, /bin/cybermode, that draws straight into /dev/fb0.

No samgr, no window manager, no lite-graphic, no distributed softbus.
"""
import json
import os
import shutil

PRODUCT = "vendor/ohemu/qemu_small_system_demo"
SRC_APP = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cybermode_fb.c")

PRODUCT_CONFIG = {
    "product_name": "qemu_small_system_demo",
    "ohos_version": "OpenHarmony 5.0.3",
    "version": "3.0",
    "type": "small",
    "device_company": "qemu",
    "board": "arm_virt",
    "kernel_type": "liteos_a",
    "kernel_version": "3.0.0",
    "subsystems": [
        {
            "subsystem": "startup",
            "components": [
                {"component": "bootstrap_lite", "features": []},
                {"component": "init", "features": ["init_feature_begetctl_liteos=true"]},
            ],
        },
        {"subsystem": "kernel", "components": [{"component": "liteos_a", "features": []}]},
        {
            "subsystem": "hdf",
            "components": [
                {"component": "hdf_core", "features": []},
                {"component": "drivers_peripheral_display", "features": []},
                {"component": "drivers_peripheral_input", "features": []},
            ],
        },
        {"subsystem": "hiviewdfx", "components": [{"component": "hilog_lite", "features": []}]},
    ],
    "third_party_dir": "//third_party",
    "product_adapter_dir": "//vendor/ohemu/qemu_small_system_demo/hals",
}

APPS_BUILD_GN = """# Cybermode framebuffer app, built by the product as /bin/cybermode.
import("//build/lite/config/component/lite_component.gni")

lite_component("apps") {
  features = [ ":cybermode" ]
}

executable("cybermode") {
  sources = [ "src/cybermode_fb.c" ]
  cflags = [ "-O2", "-Wall", "-Wno-unused-parameter" ]
  ldflags = [ "-lpthread" ]
}
"""

INIT_CFG = {
    "jobs": [
        {
            "name": "pre-init",
            "cmds": [
                "mkdir /storage/data",
                "chmod 0755 /storage/data",
                "mkdir /storage/data/log",
                "chmod 0755 /storage/data/log",
            ],
        },
        {"name": "init", "cmds": ["start cybermode", "start mksh"]},
    ],
    "services": [
        {
            "name": "cybermode",
            "path": ["/bin/cybermode"],
            "uid": 0,
            "gid": 0,
            "once": 0,
            "importance": 0,
            "caps": [4294967295],
        },
        {
            "name": "mksh",
            "path": ["/bin/shell", "exec", "/bin/mksh"],
            "uid": 2,
            "gid": 2,
            "once": 0,
            "importance": 0,
            "caps": [4294967295],
        },
    ],
}


def main():
    with open(os.path.join(PRODUCT, "config.json"), "w") as f:
        json.dump(PRODUCT_CONFIG, f, indent=2)
    print("product config: kernel + hdf_core + startup + hilog only")

    shutil.copyfile(SRC_APP, os.path.join(PRODUCT, "apps/src/cybermode_fb.c"))
    with open(os.path.join(PRODUCT, "apps/BUILD.gn"), "w") as f:
        f.write(APPS_BUILD_GN)
    print("app: apps/src/cybermode_fb.c as /bin/cybermode")

    with open(os.path.join(PRODUCT, "init_configs/init_liteos_a_arm_virt.cfg"), "w") as f:
        json.dump(INIT_CFG, f, indent=2)
    print("init config: starts cybermode, then the shell")


if __name__ == "__main__":
    main()
