#!/usr/bin/env python3
"""Use the APK's production runtime to boot static test guests in temporary ARM64 AVD roots."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent


def guest_test(adb, cc, work, out, program, page):
    def shell(command):
        return subprocess.check_output([*adb, "shell", command], text=True, timeout=40).strip()

    path = work + "/" + program
    binary = out / program
    subprocess.run([cc, "-O2", "-static", "-Wall", "-Wextra", "-Werror",
                    "-Wl,-z,max-page-size=16384", HERE / (program + ".c"), "-o", binary], check=True)
    shell(f"set -e; mkdir {path}; cd {path}; mkdir -p rootfs/bin rootfs/proc rootfs/sys rootfs/dev "
          "rootfs/mnt tawcroot run/bpf/objects run/bpf/pins/netd_shared run/bpf/pins/net_shared; "
          "ln -s ../objects run/bpf/pins/redirect")
    subprocess.run([*adb, "push", binary, path + "/rootfs/bin/"], check=True, stdout=subprocess.DEVNULL)
    runner = f"cd {path} && {work}/tawcroot -r {path}/rootfs --init -b /proc:/proc "
    if program == "maps":
        runner += f"--fake-net -b {path}/run/bpf/pins:/sys/fs/bpf "
    runner += "-- "
    args = f" {page}" if program == "pages" else ""
    print(shell(runner + f"/bin/{program}" + args))
    if program == "pages":
        # A real 4 KiB-linked static guest must be refused before execution on 16 KiB.
        legacy = out / "legacy"
        subprocess.run([cc, "-static", "-O2", "-Wl,-z,max-page-size=4096", HERE / "pages.c",
                        "-o", legacy], check=True)
        subprocess.run([*adb, "push", legacy, path + "/rootfs/bin/"], check=True, stdout=subprocess.DEVNULL)
        result = subprocess.run([*adb, "shell", runner + f"/bin/legacy {page}"], timeout=40,
                                text=True, capture_output=True)
        if result.returncode != (62 if page == 16384 else 0):
            raise RuntimeError(f"legacy ELF exit {result.returncode}: {result.stdout} {result.stderr}")
        print(f"PASS 4 KiB guest: exit {result.returncode}")


def framebuffer(adb, cc, work, out):
    cpp = HERE.parents[2] / "app/src/main/cpp"
    binary = out / "vinefb"
    subprocess.run([str(cc) + "++", "-std=c++17", "-O2", "-static", "-Wl,-z,max-page-size=16384",
                    "-I", HERE.parents[2] / "rom/hwc", cpp / "tests/native/test_vinefb_writer.cpp",
                    cpp / "display/pixel_convert.cpp", cpp / "display/vinefb_reader.cpp",
                    "-o", binary], check=True)
    subprocess.run([*adb, "push", binary, work + "/"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([*adb, "shell", f"cd {work} && ./vinefb"], check=True, timeout=40)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial")
    parser.add_argument("apk", type=Path)
    parser.add_argument("--ndk", type=Path, required=True)
    args = parser.parse_args()
    cc = next(args.ndk.glob("toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang"))
    adb = ["adb", "-s", args.serial]

    def shell(command):
        return subprocess.check_output([*adb, "shell", command], text=True).strip()

    if shell("getprop ro.kernel.qemu") != "1" or shell("getprop ro.product.cpu.abi") != "arm64-v8a":
        parser.error("requires an ARM64 emulator")
    page = int(shell("getconf PAGE_SIZE"))
    if page not in (4096, 16384):
        parser.error("requires 4 KiB or 16 KiB pages")
    print("Page size", page)
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        runtime = out / "tawcroot"
        with ZipFile(args.apk) as apk:
            runtime.write_bytes(apk.read("lib/arm64-v8a/libtawcroot.so"))
        runtime.chmod(0o755)
        work = shell("mktemp -d /data/local/tmp/tawc-tests.XXXXXX")
        if not re.fullmatch(r"/data/local/tmp/tawc-tests\.[a-zA-Z0-9]{6}", work):
            raise RuntimeError("unexpected temporary directory")
        try:
            subprocess.run([*adb, "push", runtime, work + "/"], check=True, stdout=subprocess.DEVNULL)
            for program in ["pages", "maps", "views"]:
                guest_test(adb, cc, work, out, program, page)
            framebuffer(adb, cc, work, out)
        finally:
            shell(f"find {work} -depth -delete >/dev/null")


if __name__ == "__main__":
    main()
