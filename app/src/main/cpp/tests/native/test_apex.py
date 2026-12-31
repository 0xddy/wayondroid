#!/usr/bin/env python3
"""Run the production APEX extractor against small ext4 fixtures, without mounts or root."""
import io
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from xml.etree import ElementTree
from zipfile import ZipFile, ZIP_DEFLATED

CPP = Path(__file__).resolve().parents[2]
SRC = CPP / "rootless"


def build(tmp):
    cc, cxx = os.getenv("CC", "cc"), os.getenv("CXX", "c++")
    flags = ["-Wall", "-Wextra", "-O1", "-g", "-D_DARWIN_C_SOURCE"]
    if os.getenv("SANITIZE"):
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    for name in ["ext4_extract", "apexd_shim"]:
        subprocess.run([cc, "-std=gnu11", *flags, "-I", CPP.parents[3] / "tawcroot/include",
                        "-c", SRC / f"{name}.c", "-o", tmp / f"{name}.o"], check=True)
    exe = tmp / "test_apex"
    subprocess.run([cxx, "-std=c++17", *flags, "-I", SRC, Path(__file__).with_suffix(".cpp"),
                    SRC / "rootless_apex.cpp", SRC / "rootless_apex_zip.cpp", tmp / "ext4_extract.o",
                    tmp / "apexd_shim.o", "-lz", "-o", exe], check=True)
    return exe


def manifest(name):
    raw = name.encode()
    return b"\x0a" + bytes([len(raw)]) + raw + b'\x10\xac\x02\x2a\x03A&B\x3a\x01x'


def archive(pb, payload, capex=False):
    buf = io.BytesIO()
    with ZipFile(buf, "w") as z:
        z.writestr("apex_manifest.pb", pb)
        z.writestr("../ignored", b"untrusted")
        if capex:
            z.writestr("original_apex", payload, ZIP_DEFLATED)
        else:
            z.writestr("apex_payload.img", payload)
    return buf.getvalue()


def fixture(tmp, name):
    tool = shutil.which("mke2fs")
    if not tool:
        tool = Path(os.environ.get("ANDROID_HOME", "")) / "platform-tools/mke2fs"
    env = os.environ.copy()
    config = Path(tool).with_suffix(".conf")
    if config.is_file():
        env["MKE2FS_CONFIG"] = str(config)
    src, img = tmp / name, tmp / (name + ".img")
    src.mkdir()
    pb = manifest(name)
    (src / "apex_manifest.pb").write_bytes(pb)
    (src / "bin").mkdir()
    (src / "bin/tool").write_text("guest")
    (src / "bin/tool").chmod(0o755)
    (src / "bin/alias").symlink_to("tool")
    subprocess.run([tool, "-q", "-t", "ext4", "-F", "-I", "256", "-O", "^has_journal",
                    "-b", "4096", "-d", src, img, "1024"], env=env, check=True)
    return archive(pb, img.read_bytes())


class ApexTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build_dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.build_dir.cleanup)
        out = Path(cls.build_dir.name)
        cls.exe = build(out)
        cls.apex = fixture(out, "com.test.runtime")
        cls.capex = archive(manifest("com.test.art"), fixture(out, "com.test.art"), True)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.root, self.store = self.work / "rootfs", self.work / "tawcroot"
        self.store.mkdir()
        self.source, self.view = self.root / "system/apex", self.root / "apex"
        self.source.mkdir(parents=True)
        self.view.mkdir()
        self.keep = self.work / "data/user-file"
        self.keep.parent.mkdir()
        self.keep.write_text("preserve")

    def prepare(self, failure=None):
        result = subprocess.run([self.exe, self.root, self.store], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1 if failure else 0, result.stderr)
        self.assertEqual(self.keep.read_text(), "preserve")
        if failure:
            self.assertIn(failure, result.stderr)
        return result.stdout.strip()

    def test_init_services_and_status(self):
        subprocess.run([self.exe, self.work / "list.xml"], check=True, capture_output=True)

    def test_flattened(self):
        (self.source / "com.android.runtime").mkdir()
        self.assertEqual(self.prepare(), "flat")
        self.assertFalse(list(self.view.iterdir()))
        self.assertFalse((self.work / "apex.pending").exists())

    def test_partitions_and_cache(self):
        (self.source / "renamed.apex").write_bytes(self.apex)
        vendor = self.root / "vendor/apex"
        vendor.mkdir(parents=True)
        (vendor / "component.capex").write_bytes(self.capex)
        for part in ["system_ext", "system/product"]:
            folder = self.root / part / "apex/com.test.flat"
            folder.mkdir(parents=True)
            (folder / "apex_manifest.pb").write_bytes(manifest("com.test." + part.split("/")[-1]))
        (self.root / "product").symlink_to("/system/product")
        self.assertEqual(self.prepare(), "packaged")
        xml = self.view / "apex-info-list.xml"
        modules = {m.get("moduleName"): m for m in ElementTree.parse(xml).getroot()}
        self.assertEqual({m.get("partition") for m in modules.values()},
                         {"SYSTEM", "SYSTEM_EXT", "PRODUCT", "VENDOR"})
        self.assertEqual(modules["com.test.art"].get("versionName"), "A&B")
        self.assertTrue((self.root / modules["com.test.art"].get("modulePath")[1:]).is_file())
        canonical = self.view / "com.test.runtime"
        link = self.view / "com.test.runtime@300"
        self.assertTrue(canonical.is_dir() and not canonical.is_symlink())
        self.assertEqual(os.readlink(link), canonical.name)
        self.assertEqual((link / "bin/alias").read_text(), "guest")
        self.assertTrue(os.access(link / "bin/tool", os.X_OK))
        self.assertFalse((self.view / "ignored").exists())
        self.assertFalse((self.work / "ignored").exists())
        inode = xml.stat().st_ino
        self.assertEqual(self.prepare(), "packaged")
        self.assertEqual(xml.stat().st_ino, inode)
        original = xml.read_bytes()
        xml.write_bytes(b"truncated")
        self.prepare("list changed")
        xml.write_bytes(original)
        link.unlink()
        link.symlink_to("/system")
        self.prepare("broken APEX link")

    def test_compressed_module_using_apex_extension(self):
        (self.source / "component.apex").write_bytes(self.capex)
        for _ in range(2):
            self.assertEqual(self.prepare(), "packaged")
            module = ElementTree.parse(self.view / "apex-info-list.xml").getroot()[0]
            self.assertEqual(module.get("preinstalledModulePath"), "/system/apex/component.apex")
            self.assertEqual(module.get("modulePath"), "/apex/.com.test.art@300.decompressed.apex")
            self.assertTrue((self.root / module.get("modulePath")[1:]).is_file())

    def test_upgrade_legacy_view(self):
        (self.source / "renamed.apex").write_bytes(self.apex)
        self.prepare()
        canonical = self.view / "com.test.runtime"
        versioned = self.view / "com.test.runtime@300"
        inode = canonical.stat().st_ino
        versioned.unlink()
        canonical.rename(versioned)
        canonical.symlink_to(versioned.name)
        self.assertEqual(self.prepare(), "packaged")
        self.assertEqual(canonical.lstat().st_ino, inode)
        self.assertEqual(os.readlink(versioned), canonical.name)
        versioned.unlink()  # interrupted after the directory rename
        self.assertEqual(self.prepare(), "packaged")
        self.assertEqual(os.readlink(versioned), canonical.name)

    def test_atomic_retry(self):
        (self.source / "a.apex").write_bytes(self.apex)
        bad = self.source / "z.capex"
        bad.write_bytes(self.capex[:-32])
        self.prepare("ZIP")
        self.assertFalse(list(self.view.iterdir()))
        self.assertFalse((self.store / "owners").exists())
        self.assertFalse(list((self.work / "apex.pending").iterdir()))
        bad.write_bytes(self.capex)
        self.assertEqual(self.prepare(), "packaged")
        self.assertFalse((self.work / "apex.pending").exists())

    def test_payload_mismatch(self):
        with ZipFile(io.BytesIO(self.apex)) as package:
            payload = package.read("apex_payload.img")
        (self.source / "invalid.apex").write_bytes(archive(manifest("com.other"), payload))
        self.prepare("payload manifest mismatch")
        self.assertFalse(list(self.view.iterdir()))

    def test_invalid_superblock(self):
        with ZipFile(io.BytesIO(self.apex)) as package:
            payload = bytearray(package.read("apex_payload.img"))
        payload[1024 + 24] = 255
        (self.source / "invalid.apex").write_bytes(archive(manifest("com.test.runtime"), payload))
        self.prepare("implausible ext4")

    def test_duplicate_module(self):
        for name in ["a.apex", "b.apex"]:
            (self.source / name).write_bytes(self.apex)
        self.prepare("duplicate APEX")
        self.assertFalse(list(self.view.iterdir()))

    def test_corruption_and_identity(self):
        bad = self.source / "bad.apex"
        corrupt = bytearray(self.apex)
        corrupt[corrupt.index(b"guest")] ^= 1
        for data, reason in [
            (corrupt, "CRC"), (archive(manifest("../escape"), b"x"), "identity"),
            (archive(b"\x0a\xff", b"x"), "truncated protobuf"),
            (archive(manifest("com.fake"), b"not ext4"), "read past"),
            (self.apex.replace(b"com.test.runtime", b"com.test.invalid", 1), "CRC")
        ]:
            bad.write_bytes(data)
            self.prepare(reason)
        bad.unlink()
        (self.source / "other.capex").write_bytes(archive(manifest("com.fake"), self.apex, True))
        self.prepare("CAPEX manifest mismatch")
        self.assertFalse(list(self.view.iterdir()))

    def test_refuse_foreign_tree(self):
        (self.view / "existing").touch()
        (self.source / "module.apex").write_bytes(self.apex)
        self.prepare("refusing to replace")
        self.assertTrue((self.view / "existing").exists())

    def test_reject_package_symlink(self):
        (self.source / "module.apex").symlink_to(self.keep)
        self.prepare("regular file")


if __name__ == "__main__":
    unittest.main()
