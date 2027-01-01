#!/usr/bin/env python3
"""Compare factory modules on a stock ARM64 Android 16 AVD. Requires adb and an NDK."""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
from xml.etree import ElementTree as ET
from zipfile import ZipFile

CPP = Path(__file__).resolve().parents[2]


def compile_runner(ndk, out):
    cc = next(ndk.glob("toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang"))
    subprocess.run([str(cc) + "++", "-std=c++17", "-O2", "-ffunction-sections", "-fdata-sections",
                    "-Wl,--gc-sections", "-Wl,-z,max-page-size=16384", "-static-libstdc++",
                    "-I", CPP.parents[3] / "tawcroot/include",
                    CPP / "tests/native/test_init_guard.cpp", CPP / "utils/vine_utils.cpp",
                    "-llog", "-o", out / "guard"], check=True)
    subprocess.run([cc, "-O2", "-I", CPP.parents[3] / "tawcroot/include", "-c", CPP / "rootless/ext4_extract.c",
                    "-o", out / "ext4.o"], check=True)
    subprocess.run([str(cc) + "++", "-std=c++17", "-O2", "-I", CPP, Path(__file__).with_suffix(".cpp"),
                    CPP / "rootless/rootless_apex.cpp", CPP / "rootless/rootless_apex_zip.cpp",
                    CPP / "rootless/rootless_prep.cpp", CPP / "utils/vine_utils.cpp", out / "ext4.o",
                    "-static-libstdc++", "-Wl,-z,max-page-size=16384", "-Wl,--wrap=lseek",
                    "-llog", "-lz", "-o", out / "runner"],
                   check=True)


def modules(xml):
    # Factory CAPEX files live inside the guest view, not in the AVD's /data.
    fields = ("moduleName", "preinstalledModulePath", "versionCode", "versionName",
              "isFactory", "isActive", "provideSharedApexLibs", "partition")
    return sorted(tuple(m.get(key, "") for key in fields) for m in ET.fromstring(xml))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial")
    parser.add_argument("apk", type=Path)
    parser.add_argument("--ndk", type=Path, default=os.getenv("ANDROID_NDK_HOME"))
    args = parser.parse_args()
    if not args.ndk:
        parser.error("pass --ndk or set ANDROID_NDK_HOME")
    adb = ["adb", "-s", args.serial]

    def shell(command):
        return subprocess.check_output([*adb, "shell", command], text=True).strip()

    if shell("getprop ro.kernel.qemu") != "1" or shell("getprop ro.product.cpu.abi") != "arm64-v8a":
        parser.error("requires an ARM64 emulator")
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        compile_runner(args.ndk, out)
        with ZipFile(args.apk) as apk:
            for name in ["libvine_lmkd.so", "libvine_apexd_shim.so", "libvine_apex_service.so",
                         "libvine_kernel_info.so"]:
                (out / name).write_bytes(apk.read("lib/arm64-v8a/" + name))
        work = shell("mktemp -d /data/local/tmp/vine-apex.XXXXXX")
        if not re.fullmatch(r"/data/local/tmp/vine-apex\.[A-Za-z0-9]{6}", work):
            raise RuntimeError("unexpected temporary path")
        try:
            instance = work + "/instances/avd"
            info = work + "/kernel-info"
            shell(f"set -e; mkdir -p {instance} {info}; cd {info}; "
                  "uname -r >kernel; uname -v >>kernel; cat /sys/fs/selinux/policyvers >policyvers; "
                  "cat /proc/config.gz >config.gz")
            subprocess.run([*adb, "push", out / "runner", out / "guard", *out.glob("*.so"), instance + "/"], check=True)
            shell(f"cd {instance} && ./guard")
            root = instance + "/rootless/rootfs"
            zygote = root + "/system/etc/init/hw/init.zygote64.rc"
            shell(f"set -e; mkdir -p {instance}/rootless/tawcroot {root}; cd {root}; "
                  "mkdir -p apex dev system/bin system/lib64 system/etc/init/hw vendor; "
                  "touch system/etc/init/init.waydroid.rc; "
                  f"echo 'service zygote /system/bin/app_process64' >{zygote}; "
                  "cp -r /system/apex system/; cp -r /vendor/apex vendor/; "
                  "cp /system/etc/init/apexd.rc system/etc/init/")
            for phase in ["extract", "reuse"]:
                if phase == "reuse":
                    shell(f"set -e; cd {root}; mkdir -p apex/com.android.i18n/lib64; "
                          "echo guest > system/lib64/libfixture.so; cd apex/com.android.i18n/lib64; "
                          "ln -s /system/lib64/libfixture.so libfixture.so; "
                          "ln -s /system/lib64/libfixture.so libalias.so")
                shell(f"{instance}/runner {instance}")
                if phase == "reuse":
                    shell(f"set -e; cd {root}/apex/com.android.i18n/lib64; "
                          "test ! -L libfixture.so; grep -qx guest libfixture.so; test -L libalias.so")
                if shell(f"grep -c 'libvine_kernel_info.so' {zygote}") != "1":
                    raise RuntimeError(f"{phase}: missing or duplicated kernel reader")
                shell(f"grep -qx service.sf.prime_shader_cache=false {root}/vendor/waydroid.prop")
                if shell(f"grep -c '/system/bin/vine_apexd' {root}/system/etc/init/apexd.rc") != "3":
                    raise RuntimeError(f"{phase}: wrong apexd services")
                shell(f"cmp {instance}/libvine_apexd_shim.so {root}/system/bin/vine_apexd")
            primary = "service zygote /system/bin/app_process64"
            secondary = "service zygote_secondary /system/bin/app_process32\n    setenv LD_PRELOAD vendor.so"
            bridge = "/system/lib64/libzygote_bridge.so"
            reader = "/system/lib64/libvine_kernel_info.so"

            def rc(values):
                lines = [primary] + ["    setenv LD_PRELOAD " + value for value in values]
                return "\n".join(lines + ["    class main", secondary])

            def check_rc(before, after):
                shell(f"echo {shlex.quote(rc(before))} >{zygote}")
                for _ in range(2):
                    shell(f"{instance}/runner {instance}")
                    if shell(f"cat {zygote}") != rc(after):
                        raise RuntimeError(f"unexpected kernel reader configuration for {before}")

            combined = bridge + ":" + reader
            check_rc([], [reader])
            check_rc([bridge], [combined])
            check_rc([bridge, reader], [combined])
            check_rc(["vendor.so"], ["vendor.so"])
            shell(f"echo old-build >>{info}/kernel")
            check_rc([combined], [bridge])
            check_rc([reader], [])
            etc = root + "/vendor/etc"
            hw = root + "/vendor/lib64/hw"
            codecs = etc + "/media_codecs_c2.xml"
            pool = "debug.stagefright.c2-poolmask=851968"
            props = root + "/vendor/waydroid.prop"
            shell(f"grep -qx {pool} {props}")
            shell(f"set -e; mkdir -p {etc}/init {hw}; "
                  f"touch {etc}/init/android.hardware.media.c2-ffmpeg-service.rc; "
                  f"echo ffmpeg >{etc}/media_codecs_ffmpeg_c2.xml; "
                  f"echo rgb >{hw}/gralloc.default.so; echo extended >{hw}/gralloc.sw_ext.so; "
                  f"echo padded >{instance}/libvine_gralloc.so")
            for _ in range(2):
                shell(f"{instance}/runner {instance} dma")
                shell(f"test -f {root}/dev/dma_heap/system && test -L {codecs} && grep -qx ffmpeg {codecs}")
                shell(f"grep -qx rgb {hw}/gralloc.default_real.so && grep -qx extended {hw}/gralloc.default.so")
                if "c2-poolmask" in shell(f"cat {props}"):
                    raise RuntimeError("Codec2 defaults overridden despite working DMA heap")
            shell(f"rm {codecs} {hw}/gralloc.sw_ext.so && echo vendor >{codecs}")
            shell(f"{instance}/runner {instance}")
            shell(f"test ! -e {root}/dev/dma_heap/system && grep -qx {pool} {props} && grep -qx vendor {codecs} && grep -qx padded {hw}/gralloc.default.so")
            expected = modules(shell("cat /apex/apex-info-list.xml"))
            actual = modules(shell(f"cat {root}/apex/apex-info-list.xml"))
            if not actual or actual != expected:
                raise RuntimeError("factory APEX metadata differs from active AVD modules")
            for path in ["com.android.runtime/bin/linker64", "com.android.art/bin/dex2oat64",
                         "com.android.runtime/lib64/bionic/libc.so"]:
                shell(f"cmp /apex/{path} {root}/apex/{path}")
            print(f"PASS: {shell('getconf PAGE_SIZE')} byte pages, {len(actual)} modules, 3 runtime files, 3 services, media fallback")
        finally:
            shell(f"find {work} -depth -delete")


if __name__ == "__main__":
    main()
