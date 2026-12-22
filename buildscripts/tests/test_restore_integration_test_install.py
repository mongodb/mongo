"""Test the Evergreen integration test archive handoff."""

import os
import shutil
import subprocess
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path

from buildscripts.restore_integration_test_install import restore_install


class RestoreIntegrationTestInstallTest(unittest.TestCase):
    def setUp(self) -> None:
        temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(temp_dir.cleanup)
        self.root = Path(temp_dir.name)
        self.install = self.root / "bazel-bin/install"

    def make_install(self, root: Path, *, suffix: str = "") -> None:
        binaries = root / "bin"
        binaries.mkdir(parents=True)
        (binaries / f"mongod{suffix}").write_text("archived mongod")
        test_name = f"exhaust_cursor_currentop_integration_test{suffix}"
        (binaries / test_name).touch(mode=0o755)
        (root / "install-mongo_integration_test_test_list.txt").write_text(
            f"bazel-bin/install/bin/{test_name}\n"
        )

    def make_tarball(self, tree: Path | None = None) -> Path:
        if tree is None:
            tree = self.root / "dist-test"
            self.make_install(tree)
        archive = self.root / "mongo_integration_test.tgz"
        with tarfile.open(archive, "w:gz") as output:
            output.add(tree, arcname="dist-test")
        return archive

    def test_installs_tarball_in_a_fresh_workspace(self) -> None:
        restore_install(self.make_tarball(), self.install)

        self.assertTrue((self.install / "bin/mongod").is_file())
        test = self.install / "bin/exhaust_cursor_currentop_integration_test"
        self.assertTrue(test.is_file())
        if os.name != "nt":
            self.assertTrue(test.stat().st_mode & 0o111)
        self.assertTrue((self.install / "install-mongo_integration_test_test_list.txt").is_file())

    def test_installs_windows_zip(self) -> None:
        tree = self.root / "dist-test"
        self.make_install(tree, suffix=".exe")
        archive = self.root / "mongo_integration_test.zip"
        with zipfile.ZipFile(archive, "w") as output:
            for file in tree.rglob("*"):
                if file.is_file():
                    output.write(file, file.relative_to(self.root))

        restore_install(archive, self.install)

        self.assertTrue((self.install / "bin/mongod.exe").is_file())
        self.assertTrue(
            (self.install / "bin/exhaust_cursor_currentop_integration_test.exe").is_file()
        )

    @unittest.skipUnless(shutil.which("zstd"), "requires the zstd command")
    def test_installs_zstd_and_rejects_truncated_frame(self) -> None:
        tree = self.root / "dist-test"
        self.make_install(tree)
        tar = self.root / "install.tar"
        with tarfile.open(tar, "w") as output:
            output.add(tree, arcname="dist-test")
        archive = tar.with_suffix(".zst")
        subprocess.run(["zstd", "-q", tar, "-o", archive], check=True)
        restore_install(archive, self.install)
        self.assertEqual((self.install / "bin/mongod").read_text(), "archived mongod")

        (self.install / "keep").touch()
        archive.write_bytes(archive.read_bytes()[:-1])
        with self.assertRaises((subprocess.CalledProcessError, tarfile.TarError)):
            restore_install(archive, self.install)
        self.assertTrue((self.install / "keep").exists())

    def test_replaces_an_existing_complete_install(self) -> None:
        self.make_install(self.install)
        mongod = self.install / "bin/mongod"
        mongod.write_text("local mongod")

        restore_install(self.make_tarball(), self.install)

        self.assertEqual("archived mongod", mongod.read_text())

    @unittest.skipIf(os.name == "nt", "Creating directory symlinks requires Windows privileges")
    def test_replaces_the_install_symlink_without_modifying_its_target(self) -> None:
        original_install = self.root / "shared-install"
        self.make_install(original_install)
        original_mongod = original_install / "bin/mongod"
        original_mongod.write_text("local mongod")
        bazel_output = self.root / "bazel-output"
        bazel_output.mkdir()
        (bazel_output / "install").symlink_to(original_install, target_is_directory=True)
        self.install.parent.symlink_to(bazel_output, target_is_directory=True)

        restore_install(self.make_tarball(), self.install)

        self.assertEqual("local mongod", original_mongod.read_text())
        self.assertTrue(self.install.parent.is_symlink())
        self.assertFalse(self.install.is_symlink())
        self.assertEqual("archived mongod", (self.install / "bin/mongod").read_text())

    def test_incomplete_archive_leaves_existing_install_in_place(self) -> None:
        self.install.mkdir(parents=True)
        existing_file = self.install / "existing-file"
        existing_file.touch()
        tree = self.root / "dist-test"
        tree.mkdir()

        with self.assertRaisesRegex(ValueError, "integration test install is incomplete"):
            restore_install(self.make_tarball(tree), self.install)

        self.assertTrue(existing_file.is_file())

    def test_rejects_archive_missing_a_listed_binary(self) -> None:
        self.make_install(self.install)
        mongod = self.install / "bin/mongod"
        mongod.write_text("local mongod")
        tree = self.root / "dist-test"
        self.make_install(tree)
        test_list = tree / "install-mongo_integration_test_test_list.txt"
        missing = "bazel-bin/install/bin/missing_integration_test"
        with test_list.open("a") as entries:
            entries.write(f"{missing}\n")

        with self.assertRaisesRegex(ValueError, f"missing {missing}"):
            restore_install(self.make_tarball(tree), self.install)

        self.assertEqual("local mongod", mongod.read_text())

    def test_rejects_test_paths_outside_the_install(self) -> None:
        tree = self.root / "dist-test"
        self.make_install(tree)
        test_list = tree / "install-mongo_integration_test_test_list.txt"
        test_list.write_text("bazel-bin/install/../test_binary\n")

        with self.assertRaisesRegex(ValueError, "invalid path"):
            restore_install(self.make_tarball(tree), self.install)


if __name__ == "__main__":
    unittest.main()
