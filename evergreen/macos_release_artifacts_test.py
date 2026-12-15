import json
import os
import shutil
import tarfile
import tempfile
import unittest
from pathlib import Path
from typing import BinaryIO
from unittest.mock import Mock, patch

from macos_release_artifacts import (
    ARTIFACT_NAME_PREFIX,
    ENTERPRISE_OUTPUTS,
    SERVER_OUTPUTS,
    ProducerReceipt,
    _expected_producer,
    _unpack,
    handoff,
)

from evergreen.task import Task


class MacosReleaseArtifactsTest(unittest.TestCase):
    def test_native_crypt_restore_needs_no_bundle(self):
        handoff("restore", "crypt", "", "community", Path("unused"))

    def test_handoff_round_trip(self):
        def unpack_snapshot(snapshot: BinaryIO, staging: Path, expected: set[str]) -> None:
            self.assertEqual(snapshot.tell(), 0)
            if os.name == "posix":
                self.assertEqual(os.fstat(snapshot.fileno()).st_nlink, 0)
            _unpack(snapshot, staging, expected)

        for kind, arch, edition, outputs in (
            ("server", "arm64", "community", SERVER_OUTPUTS),
            ("server", "x86_64", "enterprise", SERVER_OUTPUTS + ENTERPRISE_OUTPUTS),
            ("crypt", "arm64", "enterprise", ("mongo_crypt-stripped.tgz",)),
        ):
            with self.subTest(kind=kind, arch=arch), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                producer = root / "producer" / "src"
                publisher = root / "publisher" / "src"
                (producer / "bazel-bin").mkdir(parents=True)
                publisher.mkdir(parents=True)
                if kind == "server":
                    invocation = ".bazel_provenance_build_invocation"
                    execution_log = ".bazel_release_execution_log.binpb.zst"
                else:
                    invocation = ".bazel_crypt_build_invocation"
                    execution_log = "release_execution_log.binpb.zst"
                metadata = (
                    invocation,
                    f"{invocation}.distro_id",
                    execution_log,
                    ".bazel_toolchain_provenance.json",
                    ".bazel_build_invocation",
                    "build_events.json",
                )
                for name in metadata:
                    (producer / name).write_bytes(name.encode())
                for name in outputs:
                    (producer / "bazel-bin" / name).write_bytes(name.encode())

                with patch.dict(os.environ, {"task_id": "release-builder", "execution": "0"}):
                    handoff("pack", kind, arch, edition, producer)
                bundle = publisher.parent / f"macos-release-{kind}.tar"
                shutil.copyfile(producer.parent / bundle.name, bundle)
                receipt_file = producer.parent / f"macos-release-{kind}-receipt.json"
                [artifact] = json.loads(receipt_file.read_text(encoding="utf-8"))
                digest = artifact["name"].removeprefix(ARTIFACT_NAME_PREFIX)
                receipt = ProducerReceipt("release-builder", 0, digest)
                for system, machine in (("Linux", arch), ("Darwin", "wrong"), ("Darwin", arch)):
                    with (
                        patch("platform.system", return_value=system),
                        patch("platform.machine", return_value=machine),
                    ):
                        if system == "Darwin" and machine == arch:
                            for incorrect, error in (
                                (ProducerReceipt("release-builder", 0, "0" * 64), "SHA-256"),
                                (ProducerReceipt("different-task", 0, digest), "producer"),
                                (ProducerReceipt("release-builder", 1, digest), "producer"),
                            ):
                                with (
                                    patch(
                                        "macos_release_artifacts._expected_producer",
                                        return_value=incorrect,
                                    ),
                                    self.assertRaisesRegex(ValueError, error),
                                ):
                                    handoff("restore", kind, arch, edition, publisher)
                                self.assertFalse(
                                    (publisher / ".tmp" / f"macos-release-{kind}").exists()
                                )
                                self.assertFalse((publisher / invocation).exists())
                            with (
                                patch(
                                    "macos_release_artifacts._expected_producer",
                                    return_value=receipt,
                                ),
                                patch(
                                    "macos_release_artifacts._unpack",
                                    side_effect=unpack_snapshot,
                                ) as unpack,
                            ):
                                handoff("restore", kind, arch, edition, publisher)
                            unpack.assert_called_once()
                        else:
                            with self.assertRaisesRegex(ValueError, "matching macOS signing host"):
                                handoff("restore", kind, arch, edition, publisher)
                for name in metadata:
                    self.assertEqual((publisher / name).read_bytes(), name.encode())
                for name in outputs:
                    staged = publisher / ".tmp" / f"macos-release-{kind}" / name
                    self.assertEqual(staged.read_bytes(), name.encode())
                self.assertEqual(
                    (publisher / f"{invocation}.producer").read_bytes(), b"release-builder\n0\n"
                )
                self.assertFalse(bundle.exists())

    def test_expected_producer_uses_current_build_dependency(self):
        api = Mock()
        build = {"build_id": "release-build", "version_id": "nightly-version"}
        consumer = {
            **build,
            "task_id": "publisher",
            "depends_on": [{"id": "release-builder", "status": "success"}],
        }
        producer = {
            **build,
            "task_id": "release-builder",
            "display_name": "build_macos_release_archives",
            "status": "success",
            "execution": 3,
            "artifacts": [{"name": ARTIFACT_NAME_PREFIX + "a" * 64}],
        }
        tasks = {"publisher": consumer, "release-builder": producer}
        api.task_by_id.side_effect = lambda task_id: Task(tasks[task_id], api)
        with (
            patch.dict(os.environ, {"task_id": "publisher"}),
            patch("macos_release_artifacts.RetryingEvergreenApi.get_api", return_value=api),
        ):
            self.assertEqual(
                _expected_producer(Path("src"), "server"),
                ProducerReceipt("release-builder", 3, "a" * 64),
            )
            producer["build_id"] = "another-build"
            with self.assertRaisesRegex(ValueError, "Expected one.*dependency"):
                _expected_producer(Path("src"), "server")

    def test_unpack_rejects_non_file_entry(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            bundle = root / "bundle.tar"
            staging = root / "staging"
            staging.mkdir()
            with tarfile.open(bundle, "w") as archive:
                member = tarfile.TarInfo("expected")
                member.type = tarfile.DIRTYPE
                archive.addfile(member)
            with (
                bundle.open("rb") as stream,
                self.assertRaisesRegex(ValueError, "nonempty regular file"),
            ):
                _unpack(stream, staging, {"expected"})
            self.assertEqual(list(staging.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
