"""Publish and select the pinned Windows release sysroot."""

import argparse
import hashlib
import json
import os
import re
import tarfile
import tempfile
from collections.abc import Mapping
from pathlib import Path

from bazel.wrapper_hook.hermetic_container.cross import windows

_VERSION_PINS = ("BAZEL_VC_FULL_VERSION", "BAZEL_WINSDK_FULL_VERSION")
_REDIST_PIN = "MONGO_VC_REDIST_FULL_VERSION"
_REDIST_NAME = "vc_redist.x64.exe"
_SYSROOT_LAYOUT_VERSION = 2
_SYSROOT_BUCKET = "mdb-build-private"
_SYSROOT_SHA256_BY_KEY = {
    "windows-cross-sysroots/v2/x64/msvc-14.44.35207/winsdk-10.0.20348.0/redist-v143/sysroot.tgz": (
        "59140ec7cdf75f72b9ca11a083683c1865331ba3b9ef91f3a0ea26cfe353224e"
    ),
}


def _pinned_versions(repo_root: Path) -> dict[str, str]:
    values = windows._windows_cross_repo_env_values((), {}, repo_root)
    pins = {key: windows._required_windows_pin(values, key) for key in _VERSION_PINS}
    for key, value in pins.items():
        if not re.fullmatch(r"[0-9]+(?:\.[0-9]+)+", value):
            raise ValueError(f"Expected a dotted version in {key}, got {value!r}")
    redist = windows._required_windows_pin(values, _REDIST_PIN)
    if not re.fullmatch(r"v[0-9]+|[0-9]+(?:\.[0-9]+)+", redist):
        raise ValueError(f"Expected a VC redistributable version in {_REDIST_PIN}, got {redist!r}")
    pins[_REDIST_PIN] = redist
    return pins


def sysroot_key(repo_root: Path) -> str:
    """Select the same versioned object on the publisher and every consumer."""
    versions = _pinned_versions(repo_root)
    msvc, sdk = (versions[key] for key in _VERSION_PINS)
    return (
        f"windows-cross-sysroots/v{_SYSROOT_LAYOUT_VERSION}/x64/"
        f"msvc-{msvc}/winsdk-{sdk}/redist-{versions[_REDIST_PIN]}/sysroot.tgz"
    )


def write_sysroot_key(repo_root: Path, output: Path) -> None:
    key = sysroot_key(repo_root)
    output.write_text(json.dumps({"windows_cross_sysroot_s3_key": key}) + "\n", encoding="utf-8")
    print(f"Windows cross sysroot key: {key}")


def fetch_sysroot(repo_root: Path, output: Path) -> None:
    """Download and extract the pinned bundle before starting the release build."""
    import boto3
    from botocore.config import Config
    from botocore.exceptions import ClientError

    key = sysroot_key(repo_root)
    expected_sha256 = _SYSROOT_SHA256_BY_KEY.get(key)
    if expected_sha256 is None:
        raise RuntimeError(
            f"No SHA-256 pin for s3://{_SYSROOT_BUCKET}/{key}. "
            "Publish the bundle and pin the uploaded archive in evergreen/windows_cross_linux.py."
        )

    client = boto3.client(
        "s3",
        config=Config(
            retries={"mode": "standard", "total_max_attempts": 4},
            connect_timeout=15,
            read_timeout=60,
        ),
    )
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="windows-sysroot-", dir=output.parent) as directory:
        archive_path = Path(directory) / "sysroot.tgz"
        print(f"Downloading s3://{_SYSROOT_BUCKET}/{key}", flush=True)
        try:
            client.download_file(_SYSROOT_BUCKET, key, str(archive_path))
        except ClientError as error:
            raise RuntimeError(
                f"Could not fetch s3://{_SYSROOT_BUCKET}/{key}. "
                "Check the Evergreen task's S3 read access and that publish_windows_cross_sysroot has run."
            ) from error
        with archive_path.open("rb") as archive_file:
            actual_sha256 = hashlib.file_digest(archive_file, "sha256").hexdigest()
        if actual_sha256 != expected_sha256:
            raise RuntimeError(
                f"SHA-256 mismatch for s3://{_SYSROOT_BUCKET}/{key}: "
                f"expected {expected_sha256}, got {actual_sha256}"
            )
        output.mkdir(exist_ok=True)
        with tarfile.open(archive_path, "r:gz") as archive:
            archive.extractall(output, filter="data")


def export_sysroot(repo_root: Path, env: Mapping[str, str], output: Path) -> None:
    """Find the image's installation paths but always use the file's version pins."""
    install = windows._windows_cross_repo_env_values((), env, repo_root)
    pins = _pinned_versions(repo_root)
    spec = windows._windows_cross_sysroot_spec(install | pins)
    write_sysroot_archive(spec, output, redist_version=pins[_REDIST_PIN])


def write_sysroot_archive(
    spec: windows.WindowsCrossSysrootSpec, output: Path, *, redist_version: str
) -> None:
    """Archive the SDK and MSVC inputs and the redistributable for the release ZIP."""
    missing = [str(source) for source in spec.sources.values() if not source.is_dir()]
    if missing:
        raise RuntimeError("Missing pinned Windows SDK or MSVC directories:\n" + "\n".join(missing))
    redist_dir = spec.vc_path / "Redist" / "MSVC" / redist_version
    installers = [path for path in redist_dir.rglob(_REDIST_NAME) if path.is_file()]
    if len(installers) != 1:
        raise RuntimeError(
            f"Expected one {_REDIST_NAME} under {redist_dir}, found {len(installers)}"
        )
    print(
        f"Archiving MSVC {spec.vc_full_version}, Windows SDK {spec.winsdk_full_version}, "
        f"and VC redistributable {redist_version}"
    )
    with tarfile.open(output, "w:gz", compresslevel=1, dereference=True) as archive:
        for name, source in sorted(spec.sources.items()):
            archive.add(source, arcname=name)
        archive.add(installers[0], arcname=f"redist/{_REDIST_NAME}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    key = commands.add_parser("write-sysroot-key")
    key.add_argument("output", type=Path)
    fetch = commands.add_parser("fetch-sysroot")
    fetch.add_argument("output", type=Path)
    export = commands.add_parser("export-sysroot")
    export.add_argument("output", type=Path)
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parents[1]
    if args.command == "write-sysroot-key":
        write_sysroot_key(repo_root, args.output)
    elif args.command == "fetch-sysroot":
        fetch_sysroot(repo_root, args.output)
    elif os.name != "nt":
        parser.error(f"{args.command} must run on Windows")
    else:
        export_sysroot(repo_root, os.environ, args.output)


if __name__ == "__main__":
    main()
