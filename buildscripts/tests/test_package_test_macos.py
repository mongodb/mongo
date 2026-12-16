"""Tests for the native macOS package smoke tests."""

import hashlib
import io
import os
import plistlib
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from buildscripts.package_test import package_test_macos
from buildscripts.package_test.package_test_provenance import ArtifactNotFoundError


class CryptPackageTestMacOSTest(unittest.TestCase):
    def setUp(self) -> None:
        temporary_directory = tempfile.TemporaryDirectory()
        self.addCleanup(temporary_directory.cleanup)
        self.scratch = Path(temporary_directory.name)

    def write_archive(self, files: list[str]) -> Path:
        archive = self.scratch / "crypt.tgz"
        with tarfile.open(archive, "w:gz") as package:
            for name in files:
                member = tarfile.TarInfo(name)
                member.size = 1
                package.addfile(member, io.BytesIO(b"x"))
        return archive

    def test_extracts_crypt_library_and_public_header(self) -> None:
        archive = self.write_archive(
            ["./lib/mongo_crypt_v1.dylib", "include/mongo_crypt/v1/mongo_crypt/mongo_crypt.h"]
        )
        output = self.scratch / "extracted"
        library = package_test_macos.extract_crypt_package(archive, output)
        self.assertEqual(library, output / "lib/mongo_crypt_v1.dylib")
        self.assertEqual(library.read_bytes(), b"x")
        self.assertEqual(
            (output / "include/mongo_crypt/v1/mongo_crypt/mongo_crypt.h").read_bytes(), b"x"
        )

    def test_requires_one_copy_of_each_crypt_file(self) -> None:
        library = "lib/mongo_crypt_v1.dylib"
        header = "include/mongo_crypt/v1/mongo_crypt/mongo_crypt.h"
        for files, error in (
            ([library], "Missing crypt package files.*mongo_crypt.h"),
            ([header], "Missing crypt package files.*mongo_crypt_v1.dylib"),
            ([header, library, f"./{library}"], "Duplicate crypt package file"),
        ):
            with self.subTest(files=files):
                archive = self.write_archive(files)
                with self.assertRaisesRegex(ValueError, error):
                    package_test_macos.extract_crypt_package(archive, self.scratch / "extracted")

    def test_crypt_package_checks_precede_the_library_load(self) -> None:
        library = self.scratch / "lib/mongo_crypt_v1.dylib"
        archive = self.scratch / "crypt.tgz"
        calls = mock.Mock()
        calls.validate_package_provenance.side_effect = ArtifactNotFoundError
        with (
            mock.patch.object(package_test_macos, "extract_crypt_package", return_value=library),
            mock.patch.object(
                package_test_macos, "child_environment", return_value={"PATH": "/bin"}
            ),
            mock.patch.object(package_test_macos, "validate_binary", calls.validate_binary),
            mock.patch.object(
                package_test_macos, "validate_package_provenance", calls.validate_package_provenance
            ),
            mock.patch.object(subprocess, "run", calls.run),
        ):
            with self.assertRaises(ArtifactNotFoundError):
                package_test_macos.test_crypt_package(
                    archive, self.scratch, "arm64", provenance=("build", "task")
                )
            calls.run.assert_not_called()
            calls.reset_mock()
            calls.validate_package_provenance.side_effect = None
            package_test_macos.test_crypt_package(
                archive, self.scratch, "arm64", provenance=("build", "task")
            )
        self.assertEqual(
            [call[0] for call in calls.mock_calls],
            ["validate_binary", "validate_package_provenance", "run"],
        )
        calls.validate_binary.assert_called_once_with(library, "arm64", {"PATH": "/bin"})
        self.assertEqual(calls.run.call_args.args[0][-1], str(library))
        self.assertEqual(calls.run.call_args.kwargs["env"], {"PATH": "/bin"})
        self.assertTrue(calls.run.call_args.kwargs["check"])

    @mock.patch.dict(
        os.environ,
        {"is_patch": "false", "evergreen_api_user": "test-user", "evergreen_api_key": "test-key"},
    )
    def test_crypt_provenance_uses_the_library_producer_and_canonical_name(self) -> None:
        (self.scratch / "mongo_crypt_v1.dylib").write_bytes(b"crypt")
        with (
            mock.patch.object(package_test_macos, "RetryingEvergreenApi") as api,
            mock.patch.object(package_test_macos, "package_test_task_chain") as task_chain,
            mock.patch.object(
                package_test_macos, "fetch_release_binary_provenance_from_tasks", return_value="{}"
            ) as fetch,
            mock.patch.object(
                package_test_macos, "validate_release_binary_provenance_hashes"
            ) as validate,
        ):
            package_test_macos.validate_package_provenance(
                self.scratch, "build", "task", package_kind="crypt_v1"
            )
        task_chain.assert_called_once_with(api.get_api.return_value, "task", "build")
        self.assertEqual(fetch.call_args.args, (task_chain.return_value, "crypt_create_lib"))
        validate.assert_called_once_with(
            "{}",
            {"mongo_crypt_v1.so": {"sha256": hashlib.sha256(b"crypt").hexdigest()}},
            "build",
            binary_names=("mongo_crypt_v1.so",),
        )


class PackageTestMacOSTest(unittest.TestCase):
    def setUp(self) -> None:
        temporary_directory = tempfile.TemporaryDirectory()
        self.addCleanup(temporary_directory.cleanup)
        self.scratch = Path(temporary_directory.name)

    def test_extraction_rejects_a_link_that_escapes_scratch(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            archive = Path(directory) / "dist.tgz"
            root = "mongodb-macos-aarch64-9.0.7"
            with tarfile.open(archive, "w:gz") as package:
                for name in (
                    "bin/mongod",
                    "bin/mongos",
                    "LICENSE-Community.txt",
                    "macos_mongodb.plist",
                    "MPL-2",
                    "README",
                    "THIRD-PARTY-NOTICES",
                ):
                    member = tarfile.TarInfo(f"{root}/{name}")
                    member.size = 1
                    package.addfile(member, io.BytesIO(b"x"))
                link = tarfile.TarInfo(f"{root}/link")
                link.type = tarfile.SYMTYPE
                link.linkname = "../.."
                package.addfile(link)

            with self.assertRaises(tarfile.LinkOutsideDestinationError):
                package_test_macos.extract_package(archive, self.scratch, "arm64", "Community")

    def test_validate_plist_checks_both_file_descriptor_limits(self) -> None:
        plist = self.scratch / "macos_mongodb.plist"
        valid = {
            "ProgramArguments": ["#{opt_bin}/mongod", "--config", "#{etc}/mongod.conf"],
            "HardResourceLimits": {"NumberOfFiles": 64_000},
            "SoftResourceLimits": {"NumberOfFiles": 64_000},
        }
        plist.write_bytes(plistlib.dumps(valid))
        package_test_macos.validate_plist(plist)

        valid["SoftResourceLimits"]["NumberOfFiles"] = 256
        plist.write_bytes(plistlib.dumps(valid))
        with self.assertRaisesRegex(ValueError, "SoftResourceLimits"):
            package_test_macos.validate_plist(plist)

    @mock.patch.dict(os.environ, {"project": "mongodb-mongo-master-nightly", "is_patch": "true"})
    def test_nightly_patch_skips_provenance_lookup(self) -> None:
        with mock.patch.object(package_test_macos, "RetryingEvergreenApi") as api:
            package_test_macos.validate_package_provenance(self.scratch, "build", "task")
        api.get_api.assert_not_called()

    @mock.patch.dict(
        os.environ,
        {"project": "mongodb-mongo-master", "is_patch": "false", "is_release": "false"},
    )
    def test_development_package_skips_release_provenance_lookup(self) -> None:
        with mock.patch.object(package_test_macos, "RetryingEvergreenApi") as api:
            package_test_macos.validate_package_provenance(self.scratch, "build", "task")
        api.get_api.assert_not_called()

    @mock.patch.dict(
        os.environ,
        {
            "is_patch": "false",
            "is_release": "false",
            "evergreen_api_user": "test-user",
            "evergreen_api_key": "test-key",
        },
    )
    def test_non_patch_requires_provenance_from_the_package_dependency(self) -> None:
        with (
            mock.patch.object(package_test_macos, "RetryingEvergreenApi") as api,
            mock.patch.object(package_test_macos, "package_test_task_chain") as task_chain,
            mock.patch.object(
                package_test_macos,
                "fetch_release_binary_provenance_from_tasks",
                side_effect=ArtifactNotFoundError,
            ) as fetch,
            self.assertRaises(ArtifactNotFoundError),
        ):
            package_test_macos.validate_package_provenance(self.scratch, "build", "task")
        task_chain.assert_called_once_with(api.get_api.return_value, "task", "build")
        self.assertEqual(fetch.call_args.args, (task_chain.return_value, "package"))

    @mock.patch.dict(
        os.environ,
        {"is_patch": "false", "evergreen_api_user": "test-user", "evergreen_api_key": "test-key"},
    )
    def test_provenance_hashes_use_the_exact_executable_paths(self) -> None:
        (self.scratch / "mongod").write_bytes(b"mongod")
        (self.scratch / "mongos").write_bytes(b"mongos")
        with (
            mock.patch.object(package_test_macos, "RetryingEvergreenApi"),
            mock.patch.object(package_test_macos, "package_test_task_chain"),
            mock.patch.object(
                package_test_macos, "fetch_release_binary_provenance_from_tasks", return_value="{}"
            ),
            mock.patch.object(
                package_test_macos, "validate_release_binary_provenance_hashes"
            ) as validate,
        ):
            package_test_macos.validate_package_provenance(self.scratch, "build", "task")
        validate.assert_called_once_with(
            "{}",
            {
                "mongod": {"sha256": hashlib.sha256(b"mongod").hexdigest()},
                "mongos": {"sha256": hashlib.sha256(b"mongos").hexdigest()},
            },
            "build",
            binary_names=("mongod", "mongos"),
        )

    @mock.patch.dict(
        os.environ, {"EVR_TASK_ID": "task", "EVR_AGENT_PID": "123", "evergreen_api_key": "test-key"}
    )
    def test_child_environment_keeps_cleanup_markers_and_private_paths(self) -> None:
        self.assertEqual(
            package_test_macos.child_environment(self.scratch),
            {
                "PATH": os.defpath,
                "HOME": str(self.scratch / "home"),
                "TMPDIR": str(self.scratch / "tmp"),
                "EVR_TASK_ID": "task",
                "EVR_AGENT_PID": "123",
            },
        )

    def test_validate_binary_rejects_an_intel_binary_for_arm64(self) -> None:
        binary = self.scratch / "mongod"
        binary.touch(mode=0o755)
        with mock.patch.object(subprocess, "check_output", return_value="x86_64\n") as check_output:
            with self.assertRaisesRegex(ValueError, "arm64"):
                package_test_macos.validate_binary(binary, "arm64", os.environ.copy())
            check_output.assert_called_once()

    def test_wait_for_port_reads_only_the_listener_record(self) -> None:
        log = self.scratch / "mongod.log"
        log.write_text(
            'not JSON\n{"id": 1, "attr": {"port": 7}}\n' '{"id": 23016, "attr": {"port": 49152}}\n'
        )
        process = mock.Mock()
        process.poll.return_value = None
        self.assertEqual(package_test_macos.wait_for_port(process, log), 49152)

    def test_wait_for_port_fails_when_the_child_exits(self) -> None:
        log = self.scratch / "mongod.log"
        log.touch()
        process = mock.Mock(returncode=2)
        process.poll.return_value = 2
        with self.assertRaisesRegex(RuntimeError, "exited during startup with status 2"):
            package_test_macos.wait_for_port(process, log)

    def test_lifecycle_reuses_dbpath_and_reads_back_the_document(self) -> None:
        with (
            mock.patch.object(package_test_macos, "running_mongod") as running_mongod,
            mock.patch.object(package_test_macos, "MongoClient") as mongo_client,
            mock.patch.object(package_test_macos, "require_listener_closed") as closed,
        ):
            running_mongod.return_value.__enter__.side_effect = [49152, 49153]
            client = mongo_client.return_value.__enter__.return_value
            client.package_test.smoke.find_one.return_value = {"_id": 1, "answer": 42}
            package_test_macos.test_server_lifecycle(self.scratch / "bin/mongod", self.scratch, {})

        self.assertEqual(running_mongod.call_count, 2)
        self.assertEqual(
            [call.args[1] for call in running_mongod.call_args_list],
            [self.scratch / "db"] * 2,
        )
        self.assertEqual([call.args[1] for call in mongo_client.call_args_list], [49152, 49153])
        client.package_test.smoke.insert_one.assert_called_once_with({"_id": 1, "answer": 42})
        client.package_test.smoke.find_one.assert_called_once_with({"_id": 1})
        self.assertEqual(closed.call_args_list, [mock.call(49152), mock.call(49153)])

    def test_cleanup_kills_and_reaps_a_child_that_will_not_stop(self) -> None:
        log = self.scratch / "mongod.log"
        process = mock.Mock()
        process.poll.return_value = None
        process.wait.side_effect = [subprocess.TimeoutExpired("mongod", 1), 1]
        with (
            mock.patch.object(subprocess, "Popen", return_value=process),
            mock.patch.object(package_test_macos, "wait_for_port", return_value=49152),
            self.assertRaises(subprocess.TimeoutExpired),
            package_test_macos.running_mongod(self.scratch / "mongod", self.scratch, log, {}),
        ):
            pass

        process.terminate.assert_called_once()
        process.kill.assert_called_once()
        self.assertEqual(process.wait.call_count, 2)


if __name__ == "__main__":
    unittest.main()
