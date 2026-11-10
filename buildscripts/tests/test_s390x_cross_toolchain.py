"""Regression coverage for the SCons s390x release toolchain."""

import hashlib
import io
import os
import subprocess
import tarfile
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path

from buildscripts.s390x_cross_toolchain import (
    PLATFORMS,
    download_toolchain,
    extract_sysroot,
    normalize_sysroot,
    prepare_gold_runtime,
    scons_variables,
    select_platform_image,
    setup,
)


class CrossToolchainTest(unittest.TestCase):
    def test_download_rejects_wrong_checksum(self):
        with tempfile.TemporaryDirectory() as directory:
            with patch("urllib.request.urlopen", return_value=io.BytesIO(b"wrong archive")):
                with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                    download_toolchain(Path(directory), PLATFORMS["rhel8"])

    @unittest.skipIf(os.name == "nt", "Release hosts use GNU tar")
    def test_extracts_only_cross_installation(self):
        archive = io.BytesIO()
        with tarfile.open(fileobj=archive, mode="w:gz") as source:
            directory = tarfile.TarInfo("stow/gcc-v4")
            directory.type = tarfile.DIRTYPE
            directory.mode = 0o755
            source.addfile(directory)
            compiler = tarfile.TarInfo("stow/gcc-v4/bin/gcc")
            compiler.mode = 0o644
            compiler.size = len(b"cross compiler")
            source.addfile(compiler, io.BytesIO(b"cross compiler"))
            native = tarfile.TarInfo("bin/gcc")
            native.type = tarfile.SYMTYPE
            native.linkname = "/opt/mongodbtoolchain/v4/bin/gcc"
            source.addfile(native)
        data = archive.getvalue()
        config = dict(PLATFORMS["rhel8"], sha256=hashlib.sha256(data).hexdigest())
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with patch("urllib.request.urlopen", return_value=io.BytesIO(data)):
                download_toolchain(root, config)
            self.assertEqual((root / "stow/gcc-v4/bin/gcc").read_bytes(), b"cross compiler")
            self.assertFalse((root / "bin").exists())
            self.assertFalse((root / "toolchain.tar.gz").exists())

    def test_release_build_rejects_wrong_host_distro(self):
        with patch("platform.system",
                   return_value="Linux"), patch("platform.machine", return_value="aarch64"), patch(
                       "platform.freedesktop_os_release",
                       return_value={"ID": "rhel", "VERSION_ID": "9.6"}):
            with self.assertRaisesRegex(ValueError, "matching RHEL ARM64 host"):
                setup("rhel8", Path("/unused"))

    def test_variables_file_populates_scons_locals(self):
        root = Path(__file__).resolve().parents[2]
        variables = {}
        with patch.dict("os.environ", {"MONGO_S390X_CROSS_ROOT": "/cross"}):
            exec((root / "etc/scons/mongodbtoolchain_v4_s390x_cross.vars").read_text(), {},
                 variables)
        self.assertEqual(variables["CC"], str(
            Path("/cross/stow/gcc-v4/bin/s390x-mongodb-linux-gcc")))
        self.assertIn("-nostdinc", variables["CCFLAGS"])

    def test_platform_manifest_selects_s390x(self):
        manifest = {
            "manifests": [
                {"digest": "sha256:arm", "platform": {"os": "linux", "architecture": "arm64"}},
                {"digest": "sha256:z", "platform": {"os": "linux", "architecture": "s390x"}},
            ]
        }
        self.assertEqual(
            select_platform_image("registry/image@sha256:index", manifest),
            "registry/image@sha256:z")
        with self.assertRaises(ValueError):
            select_platform_image("registry/image@sha256:index", {"manifests": []})

    @unittest.skipIf(os.name == "nt", "Target sysroot uses POSIX symlink semantics")
    def test_sysroot_supports_podman_1_9(self):
        self._check_podman_sysroot("--override-arch")

    @unittest.skipIf(os.name == "nt", "Target sysroot uses POSIX symlink semantics")
    def test_sysroot_supports_modern_podman(self):
        self._check_podman_sysroot("--arch")

    def _check_podman_sysroot(self, arch_flag):
        target_id = "a" * 64

        def output(command, **_kwargs):
            if command[1:] == ["pull", "--help"]:
                return f"  {arch_flag} string  Override the architecture of the image\n"
            if command[1] == "pull":
                self.assertEqual(command[2:4], [arch_flag, "s390x"])
                return target_id + "\n"
            if command[1] == "create":
                self.assertEqual(command[2:], [target_id, "/bin/true"])
                return "test-container\n"
            raise AssertionError(f"Unsupported Podman command: {command}")

        original_run = subprocess.run

        def run(command, **kwargs):
            if command[0] != "/usr/bin/podman":
                return original_run(command, **kwargs)
            if command[1] == "export":
                with tarfile.open(command[3], "w") as archive:
                    for name in ("usr/include", "usr/lib", "usr/lib64", "lib", "lib64"):
                        directory = tarfile.TarInfo(name)
                        directory.type = tarfile.DIRTYPE
                        directory.mode = 0o755
                        archive.addfile(directory)
                    header = tarfile.TarInfo("usr/include/stdio.h")
                    header.mode = 0o644
                    archive.addfile(header)
            else:
                self.assertEqual(command, ["/usr/bin/podman", "rm", "-f", "test-container"])
            return subprocess.CompletedProcess(command, 0)

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            with patch("shutil.which", side_effect=lambda name: "/usr/bin/podman"
                       if name == "podman" else None), patch("subprocess.check_output",
                                                             side_effect=output), patch(
                                                                 "subprocess.run", side_effect=run):
                extract_sysroot(root, PLATFORMS["rhel8"]["image"])
            self.assertTrue((root / "sysroot/usr/include/stdio.h").is_file())
            self.assertFalse((root / "rootfs.tar").exists())

    @unittest.skipIf(os.name == "nt", "Target sysroot uses POSIX symlink semantics")
    def test_sysroot_symlinks_cannot_resolve_to_host(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            (root / "usr/lib64").mkdir(parents=True)
            runtime = root / "usr/lib64/libgcc_s.so.1"
            runtime.write_text("target runtime")
            (root / "lib64").symlink_to("/usr/lib64")
            (root / "usr/lib64/host").symlink_to("/etc/ssl")
            normalize_sysroot(root)
            self.assertEqual((root / "lib64/libgcc_s.so.1").resolve(), runtime)
            self.assertFalse((root / "usr/lib64/host").is_symlink())

    def test_gold_keeps_target_runtime(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            gcc = root / "stow/gcc-v4/lib/gcc/s390x-mongodb-linux/11.3.0"
            gcc.mkdir(parents=True)
            (gcc / "libgcc_s.so").write_text("GROUP ( =/usr/lib64/libgcc_s.so.1 -lgcc )")
            runtime = root / "sysroot/usr/lib64/libgcc_s.so.1"
            runtime.parent.mkdir(parents=True)
            runtime.write_text("target")
            prepare_gold_runtime(root)
            self.assertEqual((gcc / "libgcc_s.so").read_text(), "GROUP ( libgcc_s.so.1 -lgcc )")
            self.assertEqual((gcc / "libgcc_s.so.1").resolve(), runtime)

    def test_scons_uses_target_tools_and_headers(self):
        root = Path("/cross")
        host_path = os.pathsep.join(["/usr/bin", "/bin"])
        variables = scons_variables(root, host_path)
        for tool in ("CC", "CXX", "AR", "AS", "OBJCOPY", "READELF"):
            self.assertIn("s390x-mongodb-linux-", variables[tool])
        self.assertIn(f"--sysroot={root / 'sysroot'}", variables["CCFLAGS"])
        self.assertIn("-nostdinc", variables["CCFLAGS"])
        self.assertIn(f"-B{root / 'stow/gcc-v4/s390x-mongodb-linux/bin'}/", variables["CCFLAGS"])
        self.assertIn("-nostdinc++", variables["CXXFLAGS"])
        self.assertTrue(all(Path(path).is_relative_to(root) for path in variables["LIBPATH"]))
        self.assertIn(f"-B{root / 'stow/gcc-v4/bin'}/", variables["LINKFLAGS"])
        self.assertEqual(variables["ENV"]["PATH"].split(os.pathsep)[-2:], ["/usr/bin", "/bin"])


if __name__ == "__main__":
    unittest.main()
