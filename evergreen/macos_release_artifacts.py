"""Transfer unsigned macOS release archives and their Bazel build metadata."""

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import tarfile
import tempfile
import time
from collections.abc import Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO

from evergreen import RetryingEvergreenApi

SERVER_OUTPUTS = (
    "dist-test-stripped.tgz",
    "dist-test-debug.tgz",
    "dist-stripped.tgz",
    "dist-debug.tgz",
    "mongo-stripped.tgz",
    "mongo-debug.tgz",
    "wiredtiger-stripped.tgz",
)
ENTERPRISE_OUTPUTS = ("mongocryptd-stripped.tgz", "mongocryptd-debug.tgz")
PRODUCER_TASKS = {"server": "build_macos_release_archives", "crypt": "build_macos_release_crypt"}
ARTIFACT_NAME_PREFIX = "macOS release handoff SHA-256: "
COPY_BUFFER_SIZE = 1024 * 1024


@dataclass(frozen=True)
class ProducerReceipt:
    task_id: str
    execution: int
    sha256: str


def _sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def _expected_producer(src: Path, kind: str) -> ProducerReceipt:
    # The digest is recorded on the Evergreen task, independently of the S3 object.
    api = RetryingEvergreenApi.get_api(config_file=str(src / ".evergreen.yml"))
    consumer = api.task_by_id(os.environ["task_id"])
    matches = []
    for dep in consumer.depends_on or []:
        task = api.task_by_id(dep["id"])
        if (
            task.display_name == PRODUCER_TASKS[kind]
            and task.build_id == consumer.build_id
            and task.version_id == consumer.version_id
        ):
            matches.append(task.task_id)
    if len(matches) != 1:
        raise ValueError(f"Expected one {PRODUCER_TASKS[kind]} dependency for {consumer.task_id}")

    # A completed task's artifact list can lag briefly on Evergreen's read replica.
    for attempt in range(6):
        task = api.task_by_id(matches[0])
        if task.status == "success" and isinstance(task.execution, int):
            digests = [
                artifact.name.removeprefix(ARTIFACT_NAME_PREFIX)
                for artifact in task.artifacts
                if artifact.name.startswith(ARTIFACT_NAME_PREFIX)
            ]
            if digests:
                if len(digests) != 1 or not re.fullmatch(r"[a-f0-9]{64}", digests[0]):
                    raise ValueError(f"Invalid or ambiguous handoff checksum for {task.task_id}")
                return ProducerReceipt(task.task_id, task.execution, digests[0])
        if attempt < 5:
            time.sleep(2**attempt)
    raise ValueError(f"No handoff checksum recorded for successful dependency {matches[0]}")


def _pack(bundle: Path, files: Mapping[str, Path]) -> None:
    with tarfile.open(bundle, "w", dereference=True) as archive:
        for name, source in files.items():
            if not source.is_file() or source.stat().st_size == 0:
                raise ValueError(f"Missing or empty macOS release artifact: {source}")
            # Bazel can expose outputs through symlinks. Transfer the bytes.
            archive.add(source, arcname=name, recursive=False)


def _unpack(bundle: BinaryIO, staging: Path, expected: set[str]) -> None:
    pending = expected.copy()
    with tarfile.open(fileobj=bundle, mode="r:") as archive:
        for member in archive:
            if member.name not in pending:
                raise ValueError(f"Unexpected or duplicate macOS release artifact: {member.name!r}")
            if member.type not in (tarfile.REGTYPE, tarfile.AREGTYPE) or member.size <= 0:
                raise ValueError(
                    f"macOS release artifact must be a nonempty regular file: {member.name!r}"
                )
            source = archive.extractfile(member)
            assert source is not None
            with source, (staging / member.name).open("xb") as dest:
                shutil.copyfileobj(source, dest, length=COPY_BUFFER_SIZE)
            pending.remove(member.name)
    if pending:
        raise ValueError(f"Missing macOS release artifacts: {', '.join(sorted(pending))}")


def handoff(mode: str, kind: str, arch: str, edition: str, src: Path) -> None:
    # Evergreen omits the empty argument for native variants of crypt_create_lib.
    if mode == "restore" and kind == "crypt" and not arch:
        return
    if arch not in ("arm64", "x86_64"):
        raise ValueError(f"Invalid macOS release target: {arch!r}")

    if kind == "server":
        invocation = ".bazel_provenance_build_invocation"
        execution_log = ".bazel_release_execution_log.binpb.zst"
        outputs = SERVER_OUTPUTS + (ENTERPRISE_OUTPUTS if edition == "enterprise" else ())
    else:
        invocation = ".bazel_crypt_build_invocation"
        execution_log = "release_execution_log.binpb.zst"
        outputs = ("mongo_crypt-stripped.tgz",)
    producer = f"{invocation}.producer"
    metadata = (
        invocation,
        f"{invocation}.distro_id",
        producer,
        execution_log,
        ".bazel_toolchain_provenance.json",
        ".bazel_build_invocation",
        "build_events.json",
    )
    bundle = src.parent / f"macos-release-{kind}.tar"

    if mode == "pack":
        task_id = os.environ["task_id"]
        execution = os.environ["execution"]
        (src / producer).write_text(f"{task_id}\n{execution}\n", encoding="utf-8")
        files = {name: src / name for name in metadata}
        files.update({name: src / "bazel-bin" / name for name in outputs})
        _pack(bundle, files)
        # Attach the checksum as task metadata without exposing a link to the private bundle.
        receipt = {
            "name": ARTIFACT_NAME_PREFIX + _sha256(bundle),
            "link": f"https://spruce.corp.mongodb.com/task/{task_id}?execution={execution}",
            "visibility": "private",
            "ignore_for_fetch": True,
        }
        (src.parent / f"macos-release-{kind}-receipt.json").write_text(
            json.dumps([receipt]), encoding="utf-8"
        )
        return

    if platform.system() != "Darwin" or platform.machine() != arch:
        raise ValueError(f"macOS {arch} release artifacts require a matching macOS signing host")
    receipt = _expected_producer(src, kind)
    staging = src / ".tmp" / f"macos-release-{kind}"
    staging.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=staging.parent) as directory:
        incoming = Path(directory) / "incoming"
        incoming.mkdir()
        # Hash a private snapshot as it is written. Extract from that same file
        # without reopening the download or exposing a path to the verified bytes.
        with tempfile.TemporaryFile(dir=directory) as snapshot:
            digest = hashlib.sha256()
            with bundle.open("rb") as download:
                while chunk := download.read(COPY_BUFFER_SIZE):
                    snapshot.write(chunk)
                    digest.update(chunk)
            if digest.hexdigest() != receipt.sha256:
                raise ValueError(f"macOS release bundle SHA-256 does not match {receipt.task_id}")
            snapshot.seek(0)
            _unpack(snapshot, incoming, set(metadata + outputs))
        if (incoming / producer).read_text(encoding="utf-8").splitlines() != [
            receipt.task_id,
            str(receipt.execution),
        ]:
            raise ValueError(f"macOS release bundle producer does not match {receipt.task_id}")
        if staging.exists():
            shutil.rmtree(staging)
        incoming.rename(staging)
    for name in metadata:
        (staging / name).replace(src / name)
    bundle.unlink()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("pack", "restore"))
    parser.add_argument("kind", choices=("server", "crypt"))
    parser.add_argument("arch", nargs="?", default="")
    parser.add_argument(
        "edition", nargs="?", choices=("community", "enterprise"), default="community"
    )
    args = parser.parse_args()
    try:
        handoff(args.mode, args.kind, args.arch, args.edition, Path.cwd())
    except (ValueError, OSError, tarfile.TarError) as exc:
        parser.exit(1, f"macOS release handoff: {exc}\n")


if __name__ == "__main__":
    main()
