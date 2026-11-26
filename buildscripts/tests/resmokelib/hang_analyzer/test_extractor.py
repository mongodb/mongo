import logging
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from buildscripts.resmokelib.hang_analyzer import extractor
from buildscripts.resmokelib.hang_analyzer.extractor import filter_core_dumps, get_dwarf_version


class TestExtractor(unittest.TestCase):
    def test_find_dwarf_version(self):
        """
        Test that DWARF version 5 is identified based on "format = DWARF32, version = 0x0005", and
        that the compile unit for the system library with DWARF version 2 is ignored.
        """

        # This is an excerpt from `llvm-dwarfdump -r 0 dist-test/bin/mongod.debug`
        dwarf_dump = """
dist-test/bin/mongod.debug:     file format elf64-x86-64

.debug_info contents:
0x00000000: Compile Unit: length = 0x00000041, format = DWARF32, version = 0x0002, abbr_offset = 0x0000, addr_size = 0x08 (next unit at 0x00000045)

0x0000000b: DW_TAG_compile_unit
              DW_AT_stmt_list   (0x00000000)
              DW_AT_low_pc      (0x00000000042e7200)
              DW_AT_high_pc     (0x00000000042e722b)
              DW_AT_name        ("../sysdeps/x86_64/start.S")
              DW_AT_comp_dir    ("/home/abuild/rpmbuild/BUILD/glibc-2.31/csu")
              DW_AT_producer    ("GNU AS 2.43.1")
              DW_AT_language    (DW_LANG_Mips_Assembler)
0x00000045: Compile Unit: length = 0x0000003b, format = DWARF32, version = 0x0004, abbr_offset = 0x0021, addr_size = 0x08 (next unit at 0x00000084)

0x00000050: DW_TAG_compile_unit
              DW_AT_producer    ("GNU C11 7.5.0 -mtune=generic -march=x86-64 -g -g -O2 -std=gnu11 -fgnu89-inline -fmessage-length=0 -funwind-tables -fasynchronous-unwind-tables -fstack-clash-protection -fmerge-all-constants -frounding-math -fstack-protector-strong -fpatchable-function-entry=16,14 -fmath-errno -fno-stack-protector -ftls-model=initial-exec -fPIE")
              DW_AT_language    (DW_LANG_C99)
              DW_AT_name        ("init.c")
              DW_AT_comp_dir    ("/home/abuild/rpmbuild/BUILD/glibc-2.31/csu")
              DW_AT_stmt_list   (0x00000059)
0x00000084: Compile Unit: length = 0x0000001e, format = DWARF32, version = 0x0002, abbr_offset = 0x0054, addr_size = 0x08 (next unit at 0x000000a6)

0x0000008f: DW_TAG_compile_unit
              DW_AT_stmt_list   (0x00000080)
              DW_AT_ranges      (0x00000000
                 [0x000000000680fe04, 0x000000000680fe16)
                 [0x000000000680fe1c, 0x000000000680fe20))
              DW_AT_name        ("../sysdeps/x86_64/crti.S")
              DW_AT_comp_dir    ("/home/abuild/rpmbuild/BUILD/glibc-2.31/csu")
              DW_AT_producer    ("GNU AS 2.43.1")
              DW_AT_language    (DW_LANG_Mips_Assembler)
0x000000a6: Compile Unit: length = 0x0000445e, format = DWARF32, version = 0x0005, unit_type = DW_UT_compile, abbr_offset = 0x0066, addr_size = 0x08 (next unit at 0x00004508)

0x000000b2: DW_TAG_compile_unit
              DW_AT_producer    ("MongoDB clang version 19.1.7 (https://x-access-token:ghs_abc123@github.com/10gen/toolchain-builder.git 868b3c714c67f4f245623d2f772d0fac95d936a2)")
              DW_AT_language    (DW_LANG_C_plus_plus_14)
              DW_AT_name        ("src/mongo/db/mongod.cpp")
              DW_AT_str_offsets_base    (0x00000008)
              DW_AT_stmt_list   (0x000000e2)
              DW_AT_comp_dir    (".")
              DW_AT_low_pc      (0x0000000000000000)
              DW_AT_ranges      (indexed (0x0) rangelist = 0x00000010
                 [0x0000000003b0ddb0, 0x0000000003b0ddc0)
                 [0x0000000003b0ddc0, 0x0000000003b0ddc9)
                 [0x0000000003b0b6ad, 0x0000000003b0b6d4)
                 [0x0000000003b0b6e0, 0x0000000003b0b71f))
              DW_AT_addr_base   (0x00000008)
              DW_AT_rnglists_base       (0x0000000c)
              DW_AT_loclists_base       (0x0000000c)
"""

        self.assertEqual(get_dwarf_version(dwarf_dump), 5)


@unittest.skipUnless(sys.platform.startswith("linux"), "Core analyzer indexing runs on Linux")
class TestPostInstallGdbOptimization(unittest.TestCase):
    def setUp(self) -> None:
        self.download_dir = self.enterContext(tempfile.TemporaryDirectory())
        self.lib_dir = Path(self.download_dir, "install", "lib")
        self.lib_dir.mkdir(parents=True)
        self.logger = logging.getLogger(__name__)

    def _optimize(self, *, dwarf_version: int = 4, objcopy_fails: bool = False) -> None:
        original_strings = b"original\xff\0"
        index_strings = b"index\xfe\0"

        def run(
            args: list[str], *, check: bool = False, **_kwargs: object
        ) -> subprocess.CompletedProcess[str]:
            tool = Path(args[0]).name
            if tool == "llvm-dwarfdump":
                return subprocess.CompletedProcess(
                    args, 0, stdout=f"Compile Unit: version = 0x{dwarf_version:04x},"
                )
            if tool == "gdb" and dwarf_version == 5:
                command, binary = args[-2:]
                prefix = "save gdb-index -dwarf-5 "
                self.assertTrue(command.startswith(prefix))
                stage_dir = Path(command.removeprefix(prefix))
                self.assertEqual(stage_dir.parent, self.lib_dir)
                index_path = stage_dir / Path(binary).name
                Path(f"{index_path}.debug_names").write_bytes(b"names")
                Path(f"{index_path}.debug_str").write_bytes(index_strings)
            elif tool == "objcopy" and args[1] == "--dump-section":
                self.assertEqual(args[-1], os.devnull)
                section, filename = args[2].split("=", 1)
                self.assertEqual(section, ".debug_str")
                Path(filename).write_bytes(original_strings)
            elif tool == "objcopy":
                if dwarf_version == 5:
                    names = args[args.index("--add-section") + 1]
                    strings = args[args.index("--update-section") + 1]
                    self.assertEqual(
                        Path(names.removeprefix(".debug_names=")).read_bytes(), b"names"
                    )
                    self.assertEqual(
                        Path(strings.removeprefix(".debug_str=")).read_bytes(),
                        original_strings + index_strings,
                    )
                source, output = map(Path, args[-2:])
                if source == output and not source.stat().st_mode & stat.S_IWUSR:
                    raise subprocess.CalledProcessError(1, args, stderr="Permission denied")
                output.write_bytes(b"partial output" if objcopy_fails else b"indexed library")
                if objcopy_fails:
                    result = subprocess.CompletedProcess(args, 1, stderr="Failed to write index")
                    if check:
                        result.check_returncode()
                    return result
            return subprocess.CompletedProcess(args, 0)

        with patch.object(extractor.subprocess, "run", side_effect=run):
            extractor.post_install_gdb_optimization(self.download_dir, self.logger)

    def test_indexes_read_only_library(self) -> None:
        library = self.lib_dir / "read_only.so"
        library.write_bytes(b"library")
        library.chmod(0o444)

        self._optimize()

        self.assertEqual(library.read_bytes(), b"indexed library")
        self.assertFalse(library.stat().st_mode & stat.S_IWUSR)

    def test_failed_index_preserves_library(self) -> None:
        library = self.lib_dir / "broken.so"
        library.write_bytes(b"library")

        with self.assertLogs(self.logger, level="WARNING") as logs:
            self._optimize(objcopy_fails=True)

        self.assertIn(library.name, logs.output[0])
        self.assertEqual(library.read_bytes(), b"library")
        self.assertEqual(list(self.lib_dir.iterdir()), [library])

    def test_indexes_dwarf5_library(self) -> None:
        library = self.lib_dir / "dwarf5.so"
        library.write_bytes(b"library")

        self._optimize(dwarf_version=5)

        self.assertEqual(library.read_bytes(), b"indexed library")
        self.assertEqual(list(self.lib_dir.iterdir()), [library])

    def test_failed_dwarf5_index_preserves_library(self) -> None:
        library = self.lib_dir / "dwarf5.so"
        library.write_bytes(b"library")
        library.chmod(0o640)

        with self.assertLogs(self.logger, level="WARNING") as logs:
            self._optimize(dwarf_version=5, objcopy_fails=True)

        self.assertIn("returned non-zero exit status 1", logs.output[0])
        self.assertEqual(library.read_bytes(), b"library")
        self.assertEqual(stat.S_IMODE(library.stat().st_mode), 0o640)
        self.assertEqual(list(self.lib_dir.iterdir()), [library])


class TestFilterCoreDumpsHelper(unittest.TestCase):
    """Unit tests for the filter_core_dumps helper function."""

    def _artifact(self, filename):
        return Mock(url=f"https://s3.example.com/artifacts/{filename}")

    def test_no_filtering_when_no_boring_pids(self):
        """Test that all cores are returned when no boring PIDs provided."""
        artifacts = [
            self._artifact("dump_mongod.123.core.gz"),
            self._artifact("dump_mongos.456.core.gz"),
        ]
        logger = Mock()

        result = filter_core_dumps(artifacts, None, 50, logger)

        self.assertEqual(result, artifacts)

    def test_filters_out_boring_pids(self):
        """Test that cores with boring PIDs are filtered out."""
        a1 = self._artifact("dump_mongod.123.core.gz")  # boring
        a2 = self._artifact("dump_mongos.456.core.gz")  # interesting
        a3 = self._artifact("dump_mongod.789.core.gz")  # boring
        boring_pids = {"123", "789"}
        logger = Mock()

        result = filter_core_dumps([a1, a2, a3], boring_pids, 50, logger)

        self.assertEqual(len(result), 1)
        self.assertIn(a2, result)

    def test_applies_cap(self):
        """Test that maximum cap is applied."""
        artifacts = [self._artifact(f"dump_mongod.{i}.core.gz") for i in range(100)]
        logger = Mock()

        result = filter_core_dumps(artifacts, None, 20, logger)

        self.assertEqual(len(result), 20)

    def test_filter_then_cap(self):
        """Test that filtering happens before capping."""
        interesting = [self._artifact(f"dump_mongod.{i}.core.gz") for i in range(10)]
        boring = [self._artifact(f"dump_mongos.{i + 100}.core.gz") for i in range(10)]
        boring_pids = {str(i + 100) for i in range(10)}
        logger = Mock()

        result = filter_core_dumps(interesting + boring, boring_pids, 5, logger)

        self.assertEqual(len(result), 5)
        for artifact in result:
            self.assertIn(artifact, interesting)

    def test_unparseable_filenames_treated_as_interesting(self):
        """Test that cores with unparseable names are kept."""
        a1 = self._artifact("dump_mongod.123.core.gz")  # boring, parseable
        a2 = self._artifact("weird_name.core.gz")  # unparseable -> interesting
        a3 = self._artifact("another.file.core.gz")  # unparseable -> interesting
        boring_pids = {"123"}
        logger = Mock()

        result = filter_core_dumps([a1, a2, a3], boring_pids, 50, logger)

        self.assertEqual(len(result), 2)
        self.assertIn(a2, result)
        self.assertIn(a3, result)

    def test_empty_result_after_filtering(self):
        """Test handling when all cores are filtered out."""
        a1 = self._artifact("dump_mongod.123.core.gz")
        a2 = self._artifact("dump_mongos.456.core.gz")
        boring_pids = {"123", "456"}
        logger = Mock()

        result = filter_core_dumps([a1, a2], boring_pids, 50, logger)

        self.assertEqual(len(result), 0)


class TestDownloadReleaseMultiversionArtifact(unittest.TestCase):
    """Tests downloading the binaries a release feed pinned to a plain download URL."""

    BIN_VERSION = "9.1"
    S3_URL = (
        "s3://origin-mongodb-server-atlas/server-atlas/"
        "mongodb-linux-aarch64-atlas-amazon2023-9.1.0-rc1024.tgz"
    )
    S3_SYMBOLS_URL = (
        "s3://origin-mongodb-server-atlas/server-atlas/"
        "mongodb-linux-aarch64-atlas-amazon2023-debugsymbols-9.1.0-rc1024.tgz"
    )
    HTTPS_URL = "https://downloads.mongodb.org/linux/mongodb-linux-aarch64-9.1.0.tgz"

    def setUp(self):
        self.root_logger = Mock()
        self.tmp_dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp_dir, ignore_errors=True)
        self.binary_options = SimpleNamespace(download_binaries=True)
        self.symbols_options = SimpleNamespace(download_binaries=False)

    def _download(self, release_urls, download_options, s3_side_effect=None):
        """Run the download with real file I/O replaced by mocks.

        Returns the result and the mocks so callers can make assertions about which download
        mechanism was used.
        """

        def write_archive(_url, output_file, **_kwargs):
            # The real download functions write the archive; the caller removes it afterwards.
            with open(output_file, "wb"):
                pass

        def write_s3_archive(url):
            # download_from_s3 chooses its own temporary path and returns it.
            path = os.path.join(self.tmp_dir, url.split("/")[-1])
            with open(path, "wb"):
                pass
            return path

        with (
            patch.object(extractor.filesystem, "mkdtemp_in_build_dir", return_value=self.tmp_dir),
            patch.object(extractor.download, "extract_archive") as extract_archive,
            patch.object(extractor.download, "symlink_version") as symlink_version,
            patch.object(extractor.download, "download_from_s3") as s3_download,
            patch.object(extractor, "download_from_s3_with_requests") as requests_download,
        ):
            s3_download.side_effect = s3_side_effect or write_s3_archive
            requests_download.side_effect = write_archive
            result = extractor.download_release_multiversion_artifact(
                root_logger=self.root_logger,
                release_urls=release_urls,
                download_options=download_options,
                download_dir=self.tmp_dir,
                name=f"binaries-{self.BIN_VERSION}",
                bin_version=self.BIN_VERSION,
            )

        return result, s3_download, requests_download, extract_archive, symlink_version

    def test_s3_release_url_uses_the_multiversion_downloader(self):
        """An atlas-feed s3:// URL goes through download_from_s3, not requests."""
        result, s3_download, requests_download, _, symlink_version = self._download(
            {"binary": self.S3_URL}, self.binary_options
        )

        self.assertTrue(result)
        s3_download.assert_called_once_with(self.S3_URL)
        requests_download.assert_not_called()
        symlink_version.assert_called_once()

    def test_https_release_url_downloads_with_requests(self):
        """A public release-feed https URL keeps using the existing HTTP path."""
        result, s3_download, requests_download, _, _ = self._download(
            {"binary": self.HTTPS_URL}, self.binary_options
        )

        self.assertTrue(result)
        requests_download.assert_called_once()
        self.assertEqual(requests_download.call_args.args[0], self.HTTPS_URL)
        self.assertTrue(requests_download.call_args.kwargs["raise_on_error"])
        s3_download.assert_not_called()

    def test_debug_symbols_use_the_symbols_url(self):
        """Downloading symbols picks the debug_symbols URL rather than the binary URL."""
        result, s3_download, _, _, symlink_version = self._download(
            {"binary": self.S3_URL, "debug_symbols": self.S3_SYMBOLS_URL},
            self.symbols_options,
        )

        self.assertTrue(result)
        self.assertEqual(s3_download.call_args.args[0], self.S3_SYMBOLS_URL)
        # Symbols are not symlinked as a version to run.
        symlink_version.assert_not_called()

    def test_s3_access_denied_is_not_retryable(self):
        """A private object we cannot read is reported immediately instead of being retried."""
        with self.assertRaisesRegex(extractor.DownloadNotRetryable, "Access denied"):
            self._download(
                {"binary": self.S3_URL},
                self.binary_options,
                s3_side_effect=extractor.download.DownloadError("Access denied (403)"),
            )

    def test_unsupported_scheme_is_not_retryable(self):
        """A URL scheme we cannot fetch should fail without retrying."""
        with self.assertRaises(extractor.DownloadNotRetryable):
            self._download({"binary": "ftp://example.com/mongod.tgz"}, self.binary_options)

    def test_missing_url_is_not_retryable(self):
        """A feed entry without a URL should fail without retrying."""
        with self.assertRaises(extractor.DownloadNotRetryable):
            self._download({}, self.binary_options)

    def test_run_with_retries_does_not_retry_permanent_errors(self):
        """run_with_retries propagates permanent failures instead of looping until the timeout."""

        def fail(**kwargs):
            raise extractor.DownloadNotRetryable("permanent")

        with self.assertRaises(extractor.DownloadNotRetryable):
            extractor.run_with_retries(Mock(), fail, timeout_secs=60, retry_secs=0)


if __name__ == "__main__":
    unittest.main()
