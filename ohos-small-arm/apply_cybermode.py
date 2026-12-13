#!/usr/bin/env python3
"""Turn the qemu_small_system_demo product into kernel + framebuffer only.

Run from the OpenHarmony source root. Replaces the product config, the product's
sample app and its init config so the image contains:

  * LiteOS-A kernel with the QEMU virtio drivers (device/qemu/drivers: virtgpu,
    virtinput, virtblock, virtrng, virtnet), which register /dev/fb0 with mmap support,
  * HDF core, which those drivers are written against,
  * init and a shell,
  * one user app, /bin/cybermode, that draws straight into /dev/fb0.

No samgr, no window manager, no lite-graphic, no distributed softbus.
"""
import json
import ipaddress
import os
import shutil
import socket

PRODUCT = "vendor/ohemu/qemu_small_system_demo"
HERE = os.path.dirname(os.path.abspath(__file__))
SRC_APP = os.path.join(HERE, "cybermode_fb.c")
SRC_HTTPS_APP = os.path.join(HERE, "cybermode_https.c")
SRC_HTTPS_H = os.path.join(HERE, "cybermode_https.h")
SRC_BROWSER_APP = os.path.join(HERE, "cybermode_browser.c")
SRC_BROWSER_H = os.path.join(HERE, "cybermode_browser.h")
SRC_TEST_CA_H = os.path.join(HERE, "cybermode_test_ca.h")
SRC_PUBLIC_CA_PEM = os.path.join(HERE, "test-fixtures/isrg-root-x1.pem")
PUBLIC_TEST_HOST = "valid.x1.test-certs.letsencrypt.org"
SRC_VIRTINPUT = os.path.join(HERE, "virtinput.c")
SRC_CYBERINPUT = os.path.join(HERE, "cyberinput.c")
VIRTIO_DIR = "device/qemu/drivers/virtio"
MBEDTLS_CONFIG = "third_party/mbedtls/port/config/config_liteos_a.h"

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
                {"component": "drivers_peripheral_wlan", "features": []},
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
  sources = [ "src/cybermode_fb.c", "src/cybermode_https.c", "src/cybermode_browser.c" ]
  cflags = [ "-O2", "-Wall", "-Wno-unused-parameter" ]
  deps = [ "//third_party/mbedtls:mbedtls_shared" ]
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


def patch_virtio_input():
    """Point the QEMU virtio-input driver at our own /dev/cyberinput ring.

    The HDF input event node cannot be drained with a plain read(), so the
    kernel side carries the input path instead: virtinput.c claims the
    virtio-tablet and virtio-keyboard devices and pushes raw events into the
    ring that cyberinput.c registers as /dev/cyberinput.
    """
    for name, src in (("virtinput.c", SRC_VIRTINPUT), ("cyberinput.c", SRC_CYBERINPUT)):
        shutil.copyfile(src, os.path.join(VIRTIO_DIR, name))
    gn_path = os.path.join(VIRTIO_DIR, "BUILD.gn")
    with open(gn_path) as f:
        gn = f.read()
    if '"cyberinput.c"' not in gn:
        if '    "virtinput.c",' not in gn:
            raise SystemExit("virtio BUILD.gn: no virtinput.c source line to extend")
        gn = gn.replace('    "virtinput.c",', '    "cyberinput.c",\n    "virtinput.c",', 1)
        with open(gn_path, "w") as f:
            f.write(gn)

    # The LiteOS-A kernel compiles this directory from its Makefile, not from
    # BUILD.gn, so the new object has to be named in both.
    mk_path = os.path.join(VIRTIO_DIR, "Makefile")
    with open(mk_path) as f:
        mk = f.read()
    if "cyberinput.c" not in mk:
        if "LOCAL_SRCS :=" not in mk:
            raise SystemExit("virtio Makefile: no LOCAL_SRCS line to extend")
        mk = mk.replace("LOCAL_SRCS :=", "LOCAL_SRCS := cyberinput.c", 1)
        with open(mk_path, "w") as f:
            f.write(mk)

    with open(mk_path) as f:
        mk = f.read()
    with open(gn_path) as f:
        gn = f.read()
    for name in ("cyberinput.c", "virtinput.c"):
        if name not in mk:
            raise SystemExit("virtio Makefile does not build " + name)
        if name not in gn:
            raise SystemExit("virtio BUILD.gn does not build " + name)
        if not os.path.isfile(os.path.join(VIRTIO_DIR, name)):
            raise SystemExit("missing " + name + " in " + VIRTIO_DIR)
    print("kernel: virtio-input feeds /dev/cyberinput (Makefile and BUILD.gn)")


def enable_mbedtls_date_verification():
    """Use the QEMU RTC as mbedTLS's clock so X.509 validity is checked."""
    if not os.path.isfile(MBEDTLS_CONFIG):
        raise SystemExit("missing LiteOS-A mbedTLS config: " + MBEDTLS_CONFIG)
    with open(MBEDTLS_CONFIG) as f:
        config = f.read()
    disabled = "// #define MBEDTLS_HAVE_TIME_DATE"
    enabled = "#define MBEDTLS_HAVE_TIME_DATE"
    if disabled in config:
        config = config.replace(disabled, enabled, 1)
        with open(MBEDTLS_CONFIG, "w") as f:
            f.write(config)
    elif enabled not in config:
        raise SystemExit("could not enable MBEDTLS_HAVE_TIME_DATE in " + MBEDTLS_CONFIG)
    print("mbedTLS: X.509 validity dates enabled; Cybermode supplies the QEMU RTC clock")


def write_public_https_test_headers():
    """Embed only the public test root and runner-resolved IP fallbacks."""
    raw_ips = os.environ.get("CYBERMODE_PUBLIC_TEST_IPV4S", "").strip()
    candidates = [item.strip() for item in raw_ips.split(",") if item.strip()]
    if not candidates:
        try:
            candidates = [item[4][0] for item in socket.getaddrinfo(
                PUBLIC_TEST_HOST, 443, socket.AF_INET, socket.SOCK_STREAM)]
        except OSError as exc:
            raise SystemExit(f"could not resolve public HTTPS test host: {exc}")

    ips = []
    for candidate in candidates:
        try:
            value = str(ipaddress.IPv4Address(candidate))
        except ipaddress.AddressValueError as exc:
            raise SystemExit(f"invalid public HTTPS fallback IPv4 address {candidate!r}: {exc}")
        if value not in ips:
            ips.append(value)
    if not ips:
        raise SystemExit("public HTTPS test host resolved to no IPv4 addresses")
    ips = ips[:4]

    app_src = os.path.join(PRODUCT, "apps/src")
    with open(SRC_PUBLIC_CA_PEM, encoding="ascii") as source:
        pem_lines = source.read().strip().splitlines()
    ca_header = os.path.join(app_src, "cybermode_public_ca.h")
    with open(ca_header, "w", encoding="ascii") as target:
        target.write("#ifndef CYBERMODE_PUBLIC_CA_H\n#define CYBERMODE_PUBLIC_CA_H\n\n")
        target.write("/* Official ISRG Root X1; used only by the fixed public HTTPS smoke test. */\n")
        target.write("static const unsigned char CYBERMODE_PUBLIC_CA_PEM[] =\n")
        for line in pem_lines:
            target.write(f'    "{line}\\n"\n')
        target.write("    ;\n\n#endif\n")

    target_header = os.path.join(app_src, "cybermode_public_target.h")
    with open(target_header, "w", encoding="ascii") as target:
        target.write("#ifndef CYBERMODE_PUBLIC_TARGET_H\n#define CYBERMODE_PUBLIC_TARGET_H\n\n")
        target.write(f'#define CYBERMODE_PUBLIC_TEST_FALLBACK_IPS "{",".join(ips)}"\n\n')
        target.write("#endif\n")
    print(f"public HTTPS smoke target: {PUBLIC_TEST_HOST}; IPv4 fallbacks: {','.join(ips)}")


def main():
    enable_mbedtls_date_verification()
    write_public_https_test_headers()
    with open(os.path.join(PRODUCT, "config.json"), "w") as f:
        json.dump(PRODUCT_CONFIG, f, indent=2)
    print("product config: kernel + hdf_core + display/input/wlan + startup + hilog")

    shutil.copyfile(SRC_APP, os.path.join(PRODUCT, "apps/src/cybermode_fb.c"))
    shutil.copyfile(SRC_HTTPS_APP, os.path.join(PRODUCT, "apps/src/cybermode_https.c"))
    shutil.copyfile(SRC_HTTPS_H, os.path.join(PRODUCT, "apps/src/cybermode_https.h"))
    shutil.copyfile(SRC_BROWSER_APP, os.path.join(PRODUCT, "apps/src/cybermode_browser.c"))
    shutil.copyfile(SRC_BROWSER_H, os.path.join(PRODUCT, "apps/src/cybermode_browser.h"))
    shutil.copyfile(SRC_TEST_CA_H, os.path.join(PRODUCT, "apps/src/cybermode_test_ca.h"))
    with open(os.path.join(PRODUCT, "apps/BUILD.gn"), "w") as f:
        f.write(APPS_BUILD_GN)
    print("app: framebuffer desktop + HTTPS text browser and probes as /bin/cybermode")

    with open(os.path.join(PRODUCT, "init_configs/init_liteos_a_arm_virt.cfg"), "w") as f:
        json.dump(INIT_CFG, f, indent=2)
    print("init config: starts cybermode, then the shell")

    patch_virtio_input()


if __name__ == "__main__":
    main()
