"""Helpers for validating package build provenance."""

from __future__ import annotations

import argparse
import hashlib
import json
import logging
import os
import re
import shlex
import stat
import tarfile
import time
import zipfile
from pathlib import Path
from collections.abc import Callable, Iterable, Mapping
from typing import Any

import requests

RELEASE_BINARY_PROVENANCE_ARTIFACT_NAME = "Release Binary Provenance"
RELEASE_BINARY_NAMES = ("mongod", "mongos")
CRYPT_RELEASE_BINARY_NAMES = ("mongo_crypt_v1.so", )

RELEASE_LOCAL_SAFETY_FLAGS = "--cache-disable CCACHE= ICECC="


class ArtifactNotFoundError(RuntimeError):
    """Raised when an expected artifact is missing from an Evergreen task.

    Distinct from a plain RuntimeError so callers can retry only on a missing
    artifact (e.g. due to Evergreen secondary replication lag) and fail fast on
    other errors such as a duplicate artifact.
    """


def find_build_task(tasks: list[Any], task_display_name: str) -> Any:
    """Find a unique Evergreen task by display name."""

    matching_tasks = [task for task in tasks if task.display_name == task_display_name]

    if not matching_tasks:
        raise RuntimeError(f"Could not find task '{task_display_name}' in build task list")

    if len(matching_tasks) > 1:
        matching_task_ids = ", ".join(task.task_id for task in matching_tasks)
        raise RuntimeError(f"Found multiple tasks named '{task_display_name}' in build task list: "
                           f"{matching_task_ids}")

    return matching_tasks[0]


def find_task_artifact_url(task: Any, artifact_name: str) -> str:
    """Find a unique artifact URL on a task."""

    matching_artifacts = [artifact for artifact in task.artifacts if artifact.name == artifact_name]

    if not matching_artifacts:
        raise ArtifactNotFoundError(
            f"Could not find '{artifact_name}' artifact for task {task.task_id} "
            f"({task.display_name})")

    if len(matching_artifacts) > 1:
        matching_urls = ", ".join(artifact.url for artifact in matching_artifacts)
        raise RuntimeError(
            f"Found multiple '{artifact_name}' artifacts for task {task.task_id}: {matching_urls}")

    return matching_artifacts[0].url


# The Evergreen API serves artifact lists from a secondary node
# (DEVPROD-32223), so artifacts attached by a recently-finished task can be
# missing from the response due to replication lag. Retry the artifact URL
# lookup with exponential backoff before giving up (BF-45409).
NUM_ARTIFACT_URL_RETRIES = 8
ARTIFACT_URL_RETRY_INITIAL_DELAY_SECS = 15
ARTIFACT_URL_RETRY_MAX_DELAY_SECS = 120


def find_task_artifact_url_with_retry(task: Any, artifact_name: str,
                                      refetch_task: Callable[[], Any]) -> str:
    """Find a unique artifact URL on a task, retrying against Evergreen secondary lag.

    The Evergreen API may serve a stale artifact list for a recently-finished
    task. ``refetch_task`` is called to obtain a fresh task (with a fresh
    artifact list) before each retry; ``task`` is used for the first attempt.
    """

    for attempt in range(NUM_ARTIFACT_URL_RETRIES):
        try:
            return find_task_artifact_url(task, artifact_name)
        except ArtifactNotFoundError:
            if attempt + 1 >= NUM_ARTIFACT_URL_RETRIES:
                raise
            delay = min(
                ARTIFACT_URL_RETRY_INITIAL_DELAY_SECS * (2**attempt),
                ARTIFACT_URL_RETRY_MAX_DELAY_SECS,
            )
            logging.warning(
                "Could not find '%s' artifact for task %s on attempt %d of %d. "
                "This can happen when the Evergreen API's secondary node lags behind "
                "on recently attached artifacts; retrying in %ds.",
                artifact_name,
                task.task_id,
                attempt + 1,
                NUM_ARTIFACT_URL_RETRIES,
                delay,
            )
            time.sleep(delay)
            task = refetch_task()

    # Unreachable: the loop either returns or re-raises on the final attempt.
    raise ArtifactNotFoundError(  # pragma: no cover
        f"Could not find '{artifact_name}' artifact after {NUM_ARTIFACT_URL_RETRIES} attempts")


def validate_package_build_provenance(evg_api: Any, build_id: str, download_dir: Path,
                                      archive_path: Path | None = None) -> dict[str, str] | None:
    """Validate the package task's primary archive, including on ARM64 test hosts."""
    skip_reason = release_binary_provenance_skip_reason()
    if skip_reason:
        logging.info("Skipping release binary provenance validation for %s", skip_reason)
        return None
    task = find_build_task(evg_api.tasks_by_build(build_id), "package")

    # Both artifact lists may lag behind a recently completed package task.
    def refetch():
        return evg_api.task_by_id(task.task_id)

    provenance_url = find_task_artifact_url_with_retry(
        task, RELEASE_BINARY_PROVENANCE_ARTIFACT_NAME, refetch)
    response = requests.get(provenance_url, timeout=300)
    response.raise_for_status()
    provenance_text = response.text
    provenance = json.loads(provenance_text)
    if not isinstance(provenance, dict) or provenance.get("task_id") != task.task_id:
        raise ValueError("Release binary provenance task_id does not match the package build task")
    if provenance.get("build_id") != build_id:
        raise ValueError("Release binary provenance build_id does not match the package build")
    if archive_path is None or not archive_path.is_file():
        archive_url = find_task_artifact_url_with_retry(task, "Dist Tarball", refetch)
        response = requests.get(archive_url, stream=True, timeout=300)
        response.raise_for_status()
        download_dir.mkdir(parents=True, exist_ok=True)
        archive_path = download_dir / "provenance-dist-archive"
        with archive_path.open("wb") as output:
            for chunk in response.iter_content(chunk_size=1024 * 1024):
                if chunk:
                    output.write(chunk)
    release_binary_hashes = validate_release_binary_provenance_against_archive(
        provenance_text, archive_path, build_id)
    logging.info(
        "Validated release binary provenance for build %s, task %s: "
        "release-safe SCons command and archive hashes match", build_id, task.task_id)
    return release_binary_hashes


def release_build_environment(args: list[str]) -> tuple[dict[str, str], list[str]]:
    """Split an env command into explicit environment assignments and SCons arguments."""
    environment = {}
    if args[:1] == ['env']:
        args = args[1:]
        while args and re.match(r'^[A-Za-z_][A-Za-z0-9_]*=', args[0]):
            key, value = args[0].split('=', 1)
            environment[key] = value
            args = args[1:]
        if environment.get('SCONSFLAGS') != '':
            raise ValueError('Release build environment must explicitly clear SCONSFLAGS')
    else:
        raise ValueError('Expected an env command with the captured release build environment')
    return environment, args


def validate_local_build_command(build_command: str) -> None:
    """Require a SCons command with cache and distributed compilers disabled."""
    _, args = release_build_environment(shlex.split(build_command))
    if len(args) < 2 or not args[1].replace("\\", "/").endswith("buildscripts/scons.py"):
        raise ValueError("Expected a captured SCons build command")
    if args[-3:] != shlex.split(RELEASE_LOCAL_SAFETY_FLAGS):
        raise ValueError("SCons build command is missing the final release-local safety suffix")
    if "--" in args[2:] or any(arg.startswith("--cache-enable") for arg in args[2:]):
        raise ValueError("SCons build command can bypass the release-local safety flags")


def validate_release_build_command(build_command: str) -> None:
    """Require a release SCons command with cache and distributed compilers disabled."""
    validate_local_build_command(build_command)
    _, args = release_build_environment(shlex.split(build_command))
    if "--release" not in args[2:]:
        raise ValueError("SCons build command is missing --release")


def hash_file(path: Path) -> str:
    """Return the SHA256 digest for a file."""

    digest = hashlib.sha256()
    with path.open("rb") as file_handle:
        for chunk in iter(lambda: file_handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def release_binary_name_from_path(path: str,
                                  binary_names: Iterable[str] = RELEASE_BINARY_NAMES) -> str | None:
    """Return the canonical release binary name for a path, accepting platform suffixes."""

    filename = path.replace("\\", "/").rsplit("/", 1)[-1].lower()

    for binary_name in binary_names:
        normalized_binary_name = binary_name.lower()
        accepted_filenames = {normalized_binary_name}
        if "." not in normalized_binary_name:
            accepted_filenames.add(f"{normalized_binary_name}.exe")
        if normalized_binary_name.endswith(".so"):
            shared_library_stem = normalized_binary_name.removesuffix(".so")
            accepted_filenames.update({
                f"{shared_library_stem}.dylib",
                f"{shared_library_stem}.dll",
            })
        if filename in accepted_filenames:
            return binary_name

    return None


def hash_release_binaries_in_directory(
        binary_dir: Path,
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES) -> dict[str, dict[str, str]]:
    """Hash release binaries from a directory, accepting Windows .exe suffixes."""

    hashes = {}
    binary_names = tuple(binary_names)
    for binary_path in binary_dir.iterdir():
        if not binary_path.is_file():
            continue
        binary_name = release_binary_name_from_path(binary_path.name, binary_names)
        if binary_name is None:
            continue
        _reject_duplicate_binary(hashes, binary_name, str(binary_path))
        hashes[binary_name] = {
            "path": str(binary_path),
            "sha256": hash_file(binary_path),
        }

    missing_binaries = sorted(set(binary_names) - set(hashes))
    if missing_binaries:
        raise RuntimeError(
            f"Could not find release binaries in {binary_dir}: {', '.join(missing_binaries)}")
    return hashes


def hash_release_binaries_in_archive(
        archive_path: Path,
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES) -> dict[str, dict[str, str]]:
    """Hash release binaries from a tar or zip archive, accepting Windows .exe suffixes."""

    hashes = {}
    binary_names = tuple(binary_names)
    if zipfile.is_zipfile(archive_path):
        with zipfile.ZipFile(archive_path) as archive:
            for member in archive.infolist():
                if member.is_dir():
                    continue
                binary_name = release_binary_name_from_path(member.filename, binary_names)
                if binary_name is None:
                    continue
                _reject_duplicate_binary(hashes, binary_name, member.filename)
                if stat.S_ISLNK(member.external_attr >> 16):
                    raise ValueError(f'Release binary must be a regular file: {member.filename}')
                digest = hashlib.sha256()
                with archive.open(member) as extracted:
                    while chunk := extracted.read(1024 * 1024):
                        digest.update(chunk)
                hashes[binary_name] = {
                    "path": member.filename,
                    "sha256": digest.hexdigest(),
                }
        return _ensure_release_binary_hashes_complete(archive_path, hashes, binary_names)

    with tarfile.open(archive_path, "r:*") as tar:
        for member in tar.getmembers():
            binary_name = release_binary_name_from_path(member.name, binary_names)
            if binary_name is None:
                continue
            _reject_duplicate_binary(hashes, binary_name, member.name)
            if not member.isfile():
                raise ValueError(f'Release binary must be a regular file: {member.name}')
            extracted = tar.extractfile(member)
            if extracted is None:
                continue
            digest = hashlib.sha256()
            try:
                while chunk := extracted.read(1024 * 1024):
                    digest.update(chunk)
            finally:
                extracted.close()
            hashes[binary_name] = {
                "path": member.name,
                "sha256": digest.hexdigest(),
            }

    return _ensure_release_binary_hashes_complete(archive_path, hashes, binary_names)


def _reject_duplicate_binary(hashes: dict[str, dict[str, str]], name: str, path: str) -> None:
    """Reject ambiguous binary names, including aliases and members in other directories."""
    if name in hashes:
        raise ValueError(f'Duplicate release binary {name}: {hashes[name]["path"]}, {path}')


def _ensure_release_binary_hashes_complete(
        search_path: Path,
        hashes: dict[str, dict[str, str]],
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES,
) -> dict[str, dict[str, str]]:
    """Raise if the release binary hash set is incomplete."""

    missing_binaries = sorted(set(binary_names) - set(hashes))
    if missing_binaries:
        raise RuntimeError(
            f"Could not find release binaries in {search_path}: {', '.join(missing_binaries)}")
    return hashes


def make_release_binary_provenance(
        build_command_file: Path,
        dist_archive: Path,
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES,
) -> dict[str, Any]:
    """Create release binary provenance from a build command and release archive."""

    build_command = build_command_file.read_text()
    validate_release_build_command(build_command)
    metadata_path = Path(f"{build_command_file}.metadata.json")
    try:
        metadata = json.loads(metadata_path.read_text())
    except FileNotFoundError as exc:
        raise ValueError(f"Missing captured build metadata: {metadata_path}") from exc
    if not isinstance(metadata, dict) or metadata.get("build_command") != build_command.strip():
        raise ValueError("Captured build metadata does not match the primary build command")
    environment, _ = release_build_environment(shlex.split(build_command))
    if metadata.get('build_environment') != environment:
        raise ValueError('Captured build environment does not match the primary build command')
    return {
        **metadata,
        "build_command": build_command,
        "binaries": hash_release_binaries_in_archive(dist_archive, binary_names),
    }


def capture_build_invocation(output_file: Path, args: list[str],
                             env: Mapping[str, str] | None = None) -> None:
    """Capture arguments and task metadata before executing the primary compile."""
    if env is None:
        env = os.environ
    build_command = shlex.join(args)
    validate_release_build_command(build_command)
    metadata = {
        key: env.get(key, "")
        for key in ("build_id", "build_variant", "execution", "revision", "task_id", "task_name",
                    "distro_id")
    }
    metadata["build_command"] = build_command
    metadata['build_environment'], _ = release_build_environment(args)
    output_file.write_text(build_command + "\n")
    Path(f"{output_file}.metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")


def release_binary_provenance_skip_reason() -> str | None:
    """Return the reason to skip release binary provenance, if any."""

    if os.environ.get("is_patch") == "true" and os.environ.get("is_release", "false") == "false":
        return ("ordinary patch build "
                f"(is_patch={os.environ.get('is_patch')}, "
                f"is_release={os.environ.get('is_release', 'false')})")

    if not os.environ.get("push_bucket"):
        return "build without a release push bucket"

    if os.environ.get("compiling_for_test") == "true":
        return "build compiled only for testing"

    return None


def validate_release_binary_provenance(
        provenance_text: str,
        binary_dir: Path,
        expected_build_id: str | None = None,
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES,
) -> None:
    """Validate command provenance and hashes for extracted release binaries."""

    actual_binaries = hash_release_binaries_in_directory(binary_dir, binary_names)
    validate_release_binary_provenance_hashes(provenance_text, actual_binaries, expected_build_id,
                                              binary_names)


def validate_release_binary_provenance_against_archive(
        provenance_text: str,
        archive_path: Path,
        expected_build_id: str | None = None,
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES,
) -> dict[str, str]:
    """Validate archive provenance and return the verified hashes for installation checks."""

    actual_binaries = hash_release_binaries_in_archive(archive_path, binary_names)
    validate_release_binary_provenance_hashes(provenance_text, actual_binaries, expected_build_id,
                                              binary_names)

    return {name: binary["sha256"] for name, binary in actual_binaries.items()}


def validate_release_binary_provenance_hashes(
        provenance_text: str,
        actual_binaries: dict[str, dict[str, str]],
        expected_build_id: str | None = None,
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES,
) -> None:
    """Validate command provenance and release binary hashes."""

    binary_names = tuple(binary_names)
    try:
        provenance = json.loads(provenance_text)
    except json.JSONDecodeError as exc:
        raise ValueError(f"Could not parse release binary provenance JSON: {exc}") from exc

    if not isinstance(provenance, dict):
        raise ValueError("Release binary provenance must be a JSON object")

    if expected_build_id and provenance.get("build_id") not in {None, "", expected_build_id}:
        raise ValueError("Release binary provenance build_id does not match package test build_id: "
                         f"{provenance.get('build_id')} != {expected_build_id}")

    build_command = provenance.get("build_command")
    if not isinstance(build_command, str):
        raise ValueError("Release binary provenance is missing a string build_command")
    validate_release_build_command(build_command)
    environment, _ = release_build_environment(shlex.split(build_command))
    if provenance.get('build_environment') != environment:
        raise ValueError('Release binary provenance build_environment does not match build_command')

    expected_binaries = provenance.get("binaries")
    if not isinstance(expected_binaries, dict):
        raise ValueError("Release binary provenance is missing a binaries object")

    for binary_name in binary_names:
        expected_binary = expected_binaries.get(binary_name)
        if not isinstance(expected_binary, dict):
            raise ValueError(f"Release binary provenance is missing binary: {binary_name}")

        expected_hash = expected_binary.get("sha256")
        actual_hash = actual_binaries[binary_name]["sha256"]
        if expected_hash != actual_hash:
            raise ValueError(f"Release binary hash mismatch for {binary_name}: "
                             f"expected {expected_hash}, found {actual_hash}")


def create_provenance_file(
        build_command_file: Path,
        dist_archive: Path,
        output_file: Path,
        binary_names: Iterable[str] = RELEASE_BINARY_NAMES,
        skip_if_build_command_not_release_safe: bool = False,
) -> None:
    """Write release binary provenance JSON."""

    skip_reason = release_binary_provenance_skip_reason()
    if skip_reason:
        output_file.unlink(missing_ok=True)
        print(f"Skipping release binary provenance creation for {skip_reason}")
        return

    if skip_if_build_command_not_release_safe:
        build_command = build_command_file.read_text()
        try:
            validate_release_build_command(build_command)
        except ValueError as exc:
            output_file.unlink(missing_ok=True)
            print(f"Skipping release binary provenance creation: {exc}")
            return

    provenance = make_release_binary_provenance(build_command_file, dist_archive, binary_names)
    output_file.write_text(json.dumps(provenance, indent=2, sort_keys=True) + "\n")


def main() -> None:
    parser = argparse.ArgumentParser(description="Create package test provenance artifacts.")
    subparsers = parser.add_subparsers(dest="command", required=True)

    capture_parser = subparsers.add_parser("capture")
    capture_parser.add_argument("--output", type=Path, required=True)
    capture_parser.add_argument("args", nargs=argparse.REMAINDER)

    validate_local_parser = subparsers.add_parser("validate-local")
    validate_local_parser.add_argument("args", nargs=argparse.REMAINDER)

    create_parser = subparsers.add_parser("create")
    create_parser.add_argument("--build-command-file", type=Path, required=True)
    create_parser.add_argument("--dist-archive", type=Path, required=True)
    create_parser.add_argument("--binary-name", action="append", dest="binary_names")
    create_parser.add_argument("--skip-if-build-command-not-release-safe", action="store_true")
    create_parser.add_argument("--output", type=Path, required=True)

    args = parser.parse_args()
    if args.command in {"capture", "validate-local"}:
        build_args = args.args[1:] if args.args[:1] == ["--"] else args.args
        if args.command == "capture":
            capture_build_invocation(args.output, build_args)
        else:
            validate_local_build_command(shlex.join(build_args))
    if args.command == "create":
        create_provenance_file(
            args.build_command_file,
            args.dist_archive,
            args.output,
            args.binary_names or RELEASE_BINARY_NAMES,
            args.skip_if_build_command_not_release_safe,
        )


if __name__ == "__main__":
    main()
