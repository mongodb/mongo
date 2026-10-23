"""Exercise LLVM repackaging with small archives instead of full LLVM releases."""

import hashlib
import os
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

TOOLS = [
    "clang-19",
    "clang",
    "clang++",
    "clang-cpp",
    "lld",
    "ld.lld",
    "ld64.lld",
    "llvm-ar",
    "llvm-ranlib",
    "llvm-cov",
    "llvm-dwp",
    "llvm-nm",
    "llvm-objcopy",
    "llvm-strip",
    "llvm-objdump",
    "llvm-profdata",
    "llvm-symbolizer",
]


class PackageLLVMTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.script = Path(__file__).with_name("package_llvm.sh")

    def make_tree(self, parent: Path, arch: str = "ARM64") -> Path:
        source = parent / f"LLVM-19.1.7-macOS-{arch}"
        (source / "bin").mkdir(parents=True)
        for tool in TOOLS:
            entry = source / "bin" / tool
            if tool == "clang":
                entry.symlink_to("clang-19")
            elif tool == "llvm-strip":
                entry.symlink_to("llvm-objcopy")
            else:
                entry.write_text("fixture " + tool)
        for directory in ["include/c++/v1", "lib/clang/19/include", "lib/unneeded"]:
            (source / directory).mkdir(parents=True)
            (source / directory / "fixture").write_text("fixture")
        return source

    def archive(self, source: Path) -> Path:
        archive = source.parent / (source.name + ".tar.xz")
        with tarfile.open(archive, "w:xz", dereference=False) as writer:
            writer.add(source, arcname=source.name)
        return archive

    def run_script(self, archive: Path, destination: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["bash", str(self.script), str(archive), str(destination)],
            text=True,
            capture_output=True,
            check=False,
        )

    def test_packages_both_architectures_and_preserves_tool_symlinks(self) -> None:
        for arch, output_arch in [("ARM64", "arm64"), ("X64", "x86_64")]:
            with self.subTest(arch=arch):
                archive = self.archive(self.make_tree(self.root / arch, arch))
                original = archive.read_bytes()
                destination = self.root / (arch + "-out")
                result = self.run_script(archive, destination)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(archive.read_bytes(), original)
                name = f"llvm-19.1.7-macos-{output_arch}"
                output = destination / (name + ".tar.xz")
                self.assertIn(hashlib.sha256(output.read_bytes()).hexdigest(), result.stdout)
                with tarfile.open(output, "r:xz") as packed:
                    members = {member.name: member for member in packed.getmembers()}
                    for tool in TOOLS:
                        self.assertIn(name + "/bin/" + tool, members)
                    for link, target in [("clang", "clang-19"), ("llvm-strip", "llvm-objcopy")]:
                        self.assertTrue(members[name + "/bin/" + link].issym())
                        self.assertEqual(members[name + "/bin/" + link].linkname, target)
                    self.assertIn(name + "/include/c++/v1/fixture", members)
                    self.assertIn(name + "/lib/clang/19/include/fixture", members)
                    self.assertFalse(any("/unneeded" in member for member in members))

    def test_rejects_input_output_alias_without_modifying_source(self) -> None:
        for alias in ["hardlink", "symlink"]:
            with self.subTest(alias=alias):
                archive = self.archive(self.make_tree(self.root / alias))
                destination = archive.parent / "out"
                destination.mkdir()
                output = destination / "llvm-19.1.7-macos-arm64.tar.xz"
                if alias == "hardlink":
                    os.link(archive, output)
                else:
                    output.symlink_to(archive)
                original = archive.read_bytes()
                result = self.run_script(archive, destination)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("same file", result.stderr)
                self.assertEqual(archive.read_bytes(), original)

    def test_rejects_symlinked_source_directories(self) -> None:
        for directory in [".", "bin", "include", "lib", "include/c++", "lib/clang"]:
            with self.subTest(directory=directory):
                case = self.root / directory.replace("/", "-").replace(".", "root")
                source = self.make_tree(case)
                target = source if directory == "." else source / directory
                moved = case / "host-files"
                target.rename(moved)
                target.symlink_to(moved, target_is_directory=True)
                archive = self.archive(source)
                destination = case / "out"
                result = self.run_script(archive, destination)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("non-symlink directory", result.stderr)
                self.assertFalse(any(destination.glob("*.tar.xz")))

    def test_rejects_invalid_archive_name(self) -> None:
        archive = self.archive(self.make_tree(self.root))
        invalid = self.root / "unexpected-ARM64.tar.xz"
        archive.rename(invalid)
        result = self.run_script(invalid, self.root / "out")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unrecognized archive name", result.stderr)


if __name__ == "__main__":
    unittest.main()
