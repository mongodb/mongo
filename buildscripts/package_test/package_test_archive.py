"""Directory structure checks for MongoDB distribution archives."""

import tarfile
import unicodedata
from pathlib import Path, PurePosixPath
from typing import Literal


def validate_top_level_directory(
    archive_path: str | Path,
    target_arch: str,
    *,
    target_os: Literal["linux", "macos"] = "linux",
    additional_required_files: tuple[str, ...] = (),
) -> str:
    """Return the single target directory containing the required package files."""
    archive_arch = {
        "x86_64": "x86_64",
        "amd64": "x86_64",
        "arm64": "aarch64",
        "aarch64": "aarch64",
        "ppc64le": "ppc64le",
        "ppc64el": "ppc64le",
        "s390x": "s390x",
    }.get(target_arch)
    if archive_arch is None:
        raise ValueError(
            f"Unsupported target architecture for package directory checks: {target_arch}"
        )

    expected_prefix = f"mongodb-{target_os}-{archive_arch}-"
    top_level_directories: set[str] = set()
    files: set[PurePosixPath] = set()
    macos_member_names: set[str] = set()
    with tarfile.open(archive_path, "r|*") as archive:
        for member in archive:
            path = PurePosixPath(member.name)
            if path.is_absolute() or ".." in path.parts:
                raise ValueError(f"Unexpected archive member path in {archive_path}: {member.name}")
            if not path.parts and member.isdir():
                continue
            if not path.parts:
                raise ValueError(f"Unexpected archive member path in {archive_path}: {member.name}")
            if target_os == "macos":
                # macOS volumes can treat differently cased or normalized names as the same path.
                name = unicodedata.normalize("NFD", str(path)).casefold()
                if name in macos_member_names:
                    raise ValueError(f"Duplicate archive member in {archive_path}: {member.name}")
                macos_member_names.add(name)
            top_level_directories.add(path.parts[0])
            if member.isfile():
                files.add(path)

    if len(top_level_directories) != 1:
        raise ValueError(
            f"Expected exactly one top-level directory in {archive_path}; "
            f"found {sorted(top_level_directories)}"
        )
    directory = top_level_directories.pop()
    if not directory.startswith(expected_prefix) or directory == expected_prefix:
        raise ValueError(
            f"Expected package directory starting with '{expected_prefix}' "
            f"for target architecture '{target_arch}' in {archive_path}; found '{directory}'"
        )

    missing_files = [
        filename
        for filename in ("bin/mongod", "bin/mongos", *additional_required_files)
        if PurePosixPath(directory, filename) not in files
    ]
    if missing_files:
        raise ValueError(
            f"Missing required package files under '{directory}' in {archive_path}: "
            f"{', '.join(missing_files)}"
        )
    return directory
