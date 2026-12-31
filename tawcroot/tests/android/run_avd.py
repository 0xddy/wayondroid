#!/usr/bin/env python3
"""Use the APK's production runtime to boot static test guests in temporary ARM64 AVD roots."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent


def guest_test(adb, cc, work, out, program):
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
    print(shell(f"cd {path} && {work}/tawcroot -r {path}/rootfs --init --fake-net "
                f"-b /proc:/proc -b {path}/run/bpf/pins:/sys/fs/bpf -- /bin/{program}"))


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
    print("Page size", shell("getconf PAGE_SIZE"))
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
            for program in ["maps", "views"]:
                guest_test(adb, cc, work, out, program)
        finally:
            shell(f"find {work} -depth -delete >/dev/null")


if __name__ == "__main__":
    main()
