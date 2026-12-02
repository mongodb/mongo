import hashlib
import json
import shutil
import tempfile
import unittest
from pathlib import Path
from types import ModuleType
from unittest.mock import patch

from bazel.wrapper_hook.hermetic_container.cross.windows import WindowsCrossSysrootSpec
from evergreen.windows_cross_linux import (
    _SYSROOT_SHA256_BY_KEY,
    export_sysroot,
    fetch_sysroot,
    write_sysroot_key,
)

_PINNED_KEY = (
    "windows-cross-sysroots/v2/x64/msvc-14.44.35207/winsdk-10.0.20348.0/redist-v143/sysroot.tgz"
)


class WindowsCrossLinuxTest(unittest.TestCase):
    def test_sysroot_key_uses_all_repository_version_pins(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            rc = root / ".bazelrc"
            rc.write_text(
                "common:windows --repo_env=BAZEL_VC_FULL_VERSION=14.44.35207\n"
                "common:windows --repo_env=BAZEL_WINSDK_FULL_VERSION=10.0.20348.0\n"
                "common:windows --repo_env=MONGO_VC_REDIST_FULL_VERSION=v143\n",
                encoding="utf-8",
            )
            output = root / "sysroot-key.json"
            write_sysroot_key(root, output)
            key = json.loads(output.read_text(encoding="utf-8"))["windows_cross_sysroot_s3_key"]
            self.assertEqual(key, _PINNED_KEY)

            rc.write_text(
                rc.read_text(encoding="utf-8")
                .replace("10.0.20348.0", "10.0.26100.0")
                .replace("v143", "v145"),
                encoding="utf-8",
            )
            write_sysroot_key(root, output)
            self.assertIn("winsdk-10.0.26100.0/redist-v145/", output.read_text(encoding="utf-8"))

    def test_export_uses_repo_pins_with_the_image_installation_paths(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / ".bazelrc").write_text(
                "common:windows --repo_env=BAZEL_VC_FULL_VERSION=14.44.35207\n"
                "common:windows --repo_env=BAZEL_WINSDK_FULL_VERSION=10.0.20348.0\n"
                "common:windows --repo_env=MONGO_VC_REDIST_FULL_VERSION=v143\n",
                encoding="utf-8",
            )
            env = {
                "BAZEL_VC": str(root / "vc"),
                "BAZEL_VC_FULL_VERSION": "14.50.0",
                "BAZEL_WINSDK_FULL_VERSION": "10.0.26100.0",
                "MONGO_VC_REDIST_FULL_VERSION": "v145",
            }
            output = root / "sysroot.tgz"
            with patch("evergreen.windows_cross_linux.write_sysroot_archive") as archive:
                export_sysroot(root, env, output)
            spec, destination = archive.call_args.args
            self.assertEqual(spec.vc_path, root / "vc")
            self.assertEqual(spec.vc_full_version, "14.44.35207")
            self.assertEqual(spec.winsdk_full_version, "10.0.20348.0")
            self.assertEqual(destination, output)
            self.assertEqual(archive.call_args.kwargs["redist_version"], "v143")

    def test_pinned_sysroot_archive_round_trip(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / ".bazelrc").write_text(
                "common:windows --repo_env=BAZEL_VC_FULL_VERSION=14.44.35207\n"
                "common:windows --repo_env=BAZEL_WINSDK_FULL_VERSION=10.0.20348.0\n"
                "common:windows --repo_env=MONGO_VC_REDIST_FULL_VERSION=v143\n",
                encoding="utf-8",
            )
            source = root / "pinned-sdk" / "ucrt"
            source.mkdir(parents=True)
            (source / "example.h").write_text("header", encoding="utf-8")
            spec = WindowsCrossSysrootSpec(
                vc_path=root / "vc",
                vc_full_version="14.44.35207",
                winsdk_root=root / "pinned-sdk",
                winsdk_full_version="10.0.20348.0",
                sources={"winsdk/include/ucrt": source},
            )
            redist = spec.vc_path / "Redist/MSVC/v143/x64/vc_redist.x64.exe"
            redist.parent.mkdir(parents=True)
            redist.write_bytes(b"redistributable")
            archive = root / "sysroot.tgz"
            with patch(
                "evergreen.windows_cross_linux.windows._windows_cross_sysroot_spec",
                return_value=spec,
            ):
                export_sysroot(root, {}, archive)

            output = root / "consumer" / "sysroot"
            # On Evergreen workers, evergreen-py takes precedence over the checkout's
            # namespace package. The downloader must work with that package installed.
            installed_evergreen = ModuleType("evergreen")
            installed_evergreen.__path__ = []
            with (
                patch.dict("sys.modules", {"evergreen": installed_evergreen}),
                patch("boto3.client") as make_client,
                patch.dict(
                    _SYSROOT_SHA256_BY_KEY,
                    {_PINNED_KEY: hashlib.sha256(archive.read_bytes()).hexdigest()},
                ),
            ):
                download = make_client.return_value.download_file
                download.side_effect = lambda bucket, key, filename: shutil.copyfile(
                    archive, filename
                )
                fetch_sysroot(root, output)
            self.assertEqual(download.call_args.args[:2], ("mdb-build-private", _PINNED_KEY))
            self.assertEqual(
                (output / "winsdk/include/ucrt/example.h").read_text(encoding="utf-8"), "header"
            )
            self.assertEqual((output / "redist/vc_redist.x64.exe").read_bytes(), b"redistributable")

    def test_rejects_download_when_sha256_does_not_match(self) -> None:
        with (
            tempfile.TemporaryDirectory() as directory,
            patch("evergreen.windows_cross_linux.sysroot_key", return_value=_PINNED_KEY),
            patch("boto3.client") as make_client,
        ):
            root = Path(directory)
            output = root / "consumer" / "sysroot"
            make_client.return_value.download_file.side_effect = lambda bucket, key, filename: Path(
                filename
            ).write_bytes(b"corrupt archive")

            with self.assertRaisesRegex(RuntimeError, "SHA-256 mismatch"):
                fetch_sysroot(root, output)
            self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
