#!/usr/bin/env python3
"""Compare factory modules on a stock ARM64 Android 16 AVD. Requires adb and an NDK."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
from xml.etree import ElementTree as ET
from zipfile import ZipFile

CPP = Path(__file__).resolve().parents[2]


def compile_runner(ndk, out):
    cc = next(ndk.glob("toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang"))
    subprocess.run([cc, "-O2", "-I", CPP.parents[3] / "tawcroot/include", "-c", CPP / "rootless/ext4_extract.c",
                    "-o", out / "ext4.o"], check=True)
    subprocess.run([str(cc) + "++", "-std=c++17", "-O2", "-I", CPP, Path(__file__).with_suffix(".cpp"),
                    CPP / "rootless/rootless_apex.cpp", CPP / "rootless/rootless_apex_zip.cpp",
                    CPP / "rootless/rootless_prep.cpp", CPP / "utils/vine_utils.cpp", out / "ext4.o",
                    "-static-libstdc++", "-Wl,-z,max-page-size=16384", "-llog", "-lz", "-o", out / "runner"],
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
            for name in ["libvine_lmkd.so", "libvine_apexd_shim.so", "libvine_apex_service.so"]:
                (out / name).write_bytes(apk.read("lib/arm64-v8a/" + name))
        work = shell("mktemp -d /data/local/tmp/vine-apex.XXXXXX")
        if not re.fullmatch(r"/data/local/tmp/vine-apex\.[A-Za-z0-9]{6}", work):
            raise RuntimeError("unexpected temporary path")
        try:
            subprocess.run([*adb, "push", out / "runner", *out.glob("*.so"), work + "/"], check=True)
            root = work + "/rootless/rootfs"
            shell(f"set -e; mkdir -p {work}/rootless/tawcroot {root}; cd {root}; "
                  "mkdir -p apex dev system/bin system/etc/init vendor; "
                  "cp -r /system/apex system/; cp -r /vendor/apex vendor/; "
                  "cp /system/etc/init/apexd.rc system/etc/init/")
            for phase in ["extract", "reuse"]:
                shell(f"{work}/runner {work}")
                if shell(f"grep -c '/system/bin/vine_apexd' {root}/system/etc/init/apexd.rc") != "3":
                    raise RuntimeError(f"{phase}: wrong apexd services")
                shell(f"cmp {work}/libvine_apexd_shim.so {root}/system/bin/vine_apexd")
            expected = modules(shell("cat /apex/apex-info-list.xml"))
            actual = modules(shell(f"cat {root}/apex/apex-info-list.xml"))
            if not actual or actual != expected:
                raise RuntimeError("factory APEX metadata differs from active AVD modules")
            for path in ["com.android.runtime/bin/linker64", "com.android.art/bin/dex2oat64",
                         "com.android.runtime/lib64/bionic/libc.so"]:
                shell(f"cmp /apex/{path} {root}/apex/{path}")
            print(f"PASS: {shell('getconf PAGE_SIZE')} byte pages, {len(actual)} modules, 3 runtime files, 3 services")
        finally:
            shell(f"find {work} -depth -delete")


if __name__ == "__main__":
    main()
