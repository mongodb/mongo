"""Install the integration test archive downloaded by Evergreen."""

import subprocess
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path

INSTALL_DIR = Path("bazel-bin/install")
TEST_LIST = "install-mongo_integration_test_test_list.txt"


def _validate_install(install: Path, mongod: str, archive: Path) -> None:
    test_list = install / TEST_LIST
    if not test_list.is_file() or not (install / "bin" / mongod).is_file():
        raise ValueError(f"The integration test install is incomplete in {archive}")

    tests = [
        Path(line.strip())
        for line in test_list.read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]
    if not tests:
        raise ValueError(f"The integration test list is empty in {archive}")

    install = install.resolve()
    for test in tests:
        if not test.is_relative_to(INSTALL_DIR) or ".." in test.parts:
            raise ValueError(f"The integration test list has an invalid path in {archive}: {test}")
        binary = (install / test.relative_to(INSTALL_DIR)).resolve()
        if not binary.is_relative_to(install):
            raise ValueError(f"The integration test list has an invalid path in {archive}: {test}")
        if not binary.is_file():
            raise ValueError(
                f"The integration test install is incomplete in {archive}: missing {test.as_posix()}"
            )


def restore_install(archive: Path, install_dir: Path = INSTALL_DIR) -> None:
    """Replace the local integration test install with the downloaded one."""
    bazel_bin = install_dir.parent
    if bazel_bin.is_symlink() and not bazel_bin.exists():
        bazel_bin.unlink()
    bazel_bin.mkdir(parents=True, exist_ok=True)

    # Stage beside the destination so publishing the extracted tree is a rename,
    # even if bazel-bin points to a different filesystem.
    with tempfile.TemporaryDirectory(prefix=".integration-test-install-", dir=bazel_bin) as scratch:
        staging_dir = Path(scratch)
        extracted = staging_dir / "extracted"
        if archive.suffix == ".zip":
            with zipfile.ZipFile(archive) as package:
                package.extractall(extracted)
            mongod = "mongod.exe"
        elif archive.suffix == ".zst":
            with subprocess.Popen(
                ["zstd", "-dc", "--", archive], stdout=subprocess.PIPE
            ) as decoder:
                assert decoder.stdout is not None
                with tarfile.open(
                    fileobj=decoder.stdout, mode="r|", bufsize=1024 * 1024, copybufsize=1024 * 1024
                ) as package:
                    package.extractall(extracted, filter="data")
                # tarfile can stop at the end marker before zstd has checked the frame checksum.
                while decoder.stdout.read(1024 * 1024):
                    pass
                if decoder.wait():
                    raise subprocess.CalledProcessError(decoder.returncode, decoder.args)
            mongod = "mongod"
        else:
            with tarfile.open(archive, "r:gz") as package:
                package.extractall(extracted, filter="data")
            mongod = "mongod"

        packaged_install = extracted / "dist-test"
        _validate_install(packaged_install, mongod, archive)

        previous = staging_dir / "previous-install"
        had_previous = install_dir.exists() or install_dir.is_symlink()
        if had_previous:
            install_dir.rename(previous)
        try:
            packaged_install.rename(install_dir)
        except OSError:
            if had_previous:
                previous.rename(install_dir)
            raise


if __name__ == "__main__":
    archive = Path(sys.argv[1])
    try:
        restore_install(archive)
    finally:
        archive.unlink(missing_ok=True)
