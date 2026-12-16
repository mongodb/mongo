"""Exercise signed macOS release tarballs in a private directory."""

import argparse
import errno
import json
import os
import platform
import plistlib
import signal
import socket
import subprocess
import sys
import tarfile
import tempfile
import time
from collections import deque
from collections.abc import Iterator
from contextlib import contextmanager
from pathlib import Path, PurePosixPath
from types import FrameType
from typing import Literal

from pymongo import MongoClient

from buildscripts.package_test.package_test_archive import validate_top_level_directory
from buildscripts.package_test.package_test_provenance import (
    CRYPT_RELEASE_BINARY_NAMES,
    RELEASE_BINARY_NAMES,
    fetch_release_binary_provenance_from_tasks,
    hash_file,
    package_test_task_chain,
    release_binary_provenance_skip_reason,
    validate_release_binary_provenance_hashes,
)
from evergreen import RetryingEvergreenApi
from evergreen.config import EvgAuth

if sys.platform == "darwin":
    import resource

STARTUP_TIMEOUT_SECS = 60
SHUTDOWN_TIMEOUT_SECS = 30
COMMAND_TIMEOUT_SECS = 15
LISTENING_LOG_ID = 23016
EVERGREEN_PROCESS_MARKERS = ("EVR_TASK_ID", "EVR_AGENT_PID")
CRYPT_LIBRARY = PurePosixPath("lib/mongo_crypt_v1.dylib")
CRYPT_HEADER = PurePosixPath("include/mongo_crypt/v1/mongo_crypt/mongo_crypt.h")


def filter_package_member(member: tarfile.TarInfo, destination: str) -> tarfile.TarInfo:
    member = tarfile.data_filter(member, destination)
    path = Path(destination) / member.name
    if path.resolve() != path:
        raise tarfile.FilterError(f"Archive member would be written through a link: {member.name}")
    return member


def extract_package(archive: Path, scratch: Path, arch: str, edition: str) -> Path:
    """Check the archive layout and extract within the scratch directory."""
    directory = validate_top_level_directory(
        archive,
        arch,
        target_os="macos",
        additional_required_files=(
            "README",
            "MPL-2",
            "THIRD-PARTY-NOTICES",
            f"LICENSE-{edition}.txt",
            "macos_mongodb.plist",
        ),
    )
    with tarfile.open(archive, "r:gz") as package:
        package.extractall(scratch.resolve(), filter=filter_package_member)
    return scratch / directory


def extract_crypt_package(archive: Path, scratch: Path) -> Path:
    required = {CRYPT_LIBRARY, CRYPT_HEADER}
    pending = required.copy()
    with tarfile.open(archive, "r:gz") as package:
        for member in package:
            path = PurePosixPath(member.name)
            if path not in required:
                continue
            if path not in pending:
                raise ValueError(f"Duplicate crypt package file: {path}")
            if not member.isfile() or member.size == 0:
                raise ValueError(f"Expected a nonempty regular file in the crypt package: {path}")
            pending.remove(path)
        if pending:
            raise ValueError(f"Missing crypt package files: {', '.join(map(str, sorted(pending)))}")
        package.extractall(scratch.resolve(), filter=filter_package_member)
    return scratch / CRYPT_LIBRARY


def validate_plist(path: Path) -> None:
    """Validate the service template without registering it with launchd."""
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"{path} must be a regular package file")
    with path.open("rb") as plist_file:
        plist = plistlib.load(plist_file)
    if plist.get("ProgramArguments") != ["#{opt_bin}/mongod", "--config", "#{etc}/mongod.conf"]:
        raise ValueError(f"{path.name} has unexpected ProgramArguments")
    for key in ("HardResourceLimits", "SoftResourceLimits"):
        if plist.get(key, {}).get("NumberOfFiles") != 64_000:
            raise ValueError(f"{path.name} {key} must set NumberOfFiles to 64000")


def validate_binary(binary: Path, arch: str, env: dict[str, str]) -> None:
    if binary.is_symlink() or not binary.is_file() or not os.access(binary, os.X_OK):
        raise ValueError(f"{binary} must be an executable package file")
    architectures = subprocess.check_output(
        ["/usr/bin/lipo", "-archs", str(binary)],
        env=env,
        text=True,
        timeout=COMMAND_TIMEOUT_SECS,
    ).split()
    if arch not in architectures:
        raise ValueError(f"{binary.name} must contain {arch}, found {architectures}")


def validate_package_provenance(
    binaries: Path,
    build_id: str,
    task_id: str,
    *,
    package_kind: Literal["server", "crypt_v1"] = "server",
) -> None:
    if (
        os.environ.get("project") == "mongodb-mongo-master"
        and os.environ.get("is_release", "false") == "false"
    ):
        print("Skipping release binary provenance validation for a development build.", flush=True)
        return
    if skip_reason := release_binary_provenance_skip_reason():
        print(f"Skipping release binary provenance validation for {skip_reason}.", flush=True)
        return

    api = RetryingEvergreenApi.get_api(
        auth=EvgAuth(os.environ["evergreen_api_user"], os.environ["evergreen_api_key"])
    )
    tasks = package_test_task_chain(api, task_id, build_id)
    if package_kind == "crypt_v1":
        package_task = "crypt_create_lib"
        paths = {CRYPT_RELEASE_BINARY_NAMES[0]: binaries / CRYPT_LIBRARY.name}
    else:
        package_task = "package"
        paths = {name: binaries / name for name in RELEASE_BINARY_NAMES}
    provenance = fetch_release_binary_provenance_from_tasks(
        tasks, package_task, refetch_task=api.task_by_id
    )
    hashes = {name: {"sha256": hash_file(path)} for name, path in paths.items()}
    validate_release_binary_provenance_hashes(
        provenance, hashes, build_id, binary_names=tuple(paths)
    )


def child_environment(scratch: Path) -> dict[str, str]:
    home = scratch / "home"
    home.mkdir()
    tmp = scratch / "tmp"
    tmp.mkdir()
    # Evergreen's agent sweeps task-owned processes even if Python is killed.
    markers = {name: os.environ[name] for name in EVERGREEN_PROCESS_MARKERS if name in os.environ}
    return {"PATH": os.defpath, "HOME": str(home), "TMPDIR": str(tmp), **markers}


def wait_for_port(process: subprocess.Popen[bytes], log: Path) -> int:
    """Read the actual port selected by mongod's listener."""
    deadline = time.monotonic() + STARTUP_TIMEOUT_SECS
    with log.open(encoding="utf-8", errors="replace") as output:
        while time.monotonic() < deadline:
            if process.poll() is not None:
                raise RuntimeError(f"mongod exited during startup with status {process.returncode}")
            position = output.tell()
            line = output.readline()
            if not line.endswith("\n"):
                output.seek(position)
                time.sleep(0.1)
                continue
            try:
                record = json.loads(line)
            except json.JSONDecodeError:
                continue
            if isinstance(record, dict) and record.get("id") == LISTENING_LOG_ID:
                port = record["attr"]["port"]
                if type(port) is not int or not 0 < port < 65_536:
                    raise ValueError(f"Invalid listener port in {log}: {port!r}")
                return port
    raise TimeoutError(f"mongod did not report a listener within {STARTUP_TIMEOUT_SECS} seconds")


@contextmanager
def running_mongod(binary: Path, dbpath: Path, log: Path, env: dict[str, str]) -> Iterator[int]:
    with log.open("wb") as output:
        process = subprocess.Popen(
            [
                str(binary),
                "--dbpath",
                str(dbpath),
                "--bind_ip",
                "127.0.0.1",
                "--port",
                "0",
                "--nounixsocket",
            ],
            cwd=dbpath.parent,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=output,
            stderr=subprocess.STDOUT,
        )
        try:
            yield wait_for_port(process, log)
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                status = process.wait(timeout=SHUTDOWN_TIMEOUT_SECS)
            except BaseException:
                process.kill()
                process.wait()
                raise
    if status != 0:
        raise RuntimeError(f"mongod exited with status {status}")


def require_listener_closed(port: int) -> None:
    with socket.socket() as connection:
        connection.settimeout(2)
        if connection.connect_ex(("127.0.0.1", port)) != errno.ECONNREFUSED:
            raise RuntimeError(f"Expected the listener on port {port} to close")


def test_server_lifecycle(mongod: Path, scratch: Path, env: dict[str, str]) -> None:
    dbpath = scratch / "db"
    dbpath.mkdir()
    document = {"_id": 1, "answer": 42}
    client_options = {"directConnection": True, "timeoutMS": 5_000}

    with running_mongod(mongod, dbpath, scratch / "mongod-start.log", env) as port:
        with MongoClient("127.0.0.1", port, **client_options) as client:
            client.admin.command("ping")
            client.package_test.smoke.insert_one(document)
    require_listener_closed(port)

    with running_mongod(mongod, dbpath, scratch / "mongod-restart.log", env) as port:
        with MongoClient("127.0.0.1", port, **client_options) as client:
            if client.package_test.smoke.find_one({"_id": 1}) != document:
                raise RuntimeError("The smoke test document did not survive a restart")
    require_listener_closed(port)


def test_crypt_package(
    archive: Path, scratch: Path, arch: str, *, provenance: tuple[str, str] | None
) -> None:
    library = extract_crypt_package(archive, scratch)
    env = child_environment(scratch)
    validate_binary(library, arch, env)
    if provenance is not None:
        validate_package_provenance(library.parent, *provenance, package_kind="crypt_v1")
    # Use a child process so the library cannot inherit the Evergreen API credentials.
    subprocess.run(
        [
            sys.executable,
            "-I",
            "-c",
            """
import ctypes
import sys

version = ctypes.CDLL(sys.argv[1]).mongo_crypt_v1_get_version_str
version.argtypes = []
version.restype = ctypes.c_char_p
value = version()
if not value or not value.startswith(b"mongo_crypt_v1-"):
    raise RuntimeError(f"Unexpected crypt_shared version: {value!r}")
print(value.decode())
""",
            str(library),
        ],
        cwd=scratch,
        env=env,
        stdin=subprocess.DEVNULL,
        timeout=COMMAND_TIMEOUT_SECS,
        check=True,
    )


def test_server_package(
    archive: Path, scratch: Path, arch: str, edition: str, *, provenance: tuple[str, str] | None
) -> None:
    package = extract_package(archive, scratch, arch, edition)
    validate_plist(package / "macos_mongodb.plist")
    env = child_environment(scratch)
    binaries = package / "bin"
    for name in RELEASE_BINARY_NAMES:
        validate_binary(binaries / name, arch, env)
    if provenance is not None:
        validate_package_provenance(binaries, *provenance)
    subprocess.run(
        [str(binaries / "mongos"), "--version"],
        cwd=scratch,
        env=env,
        stdin=subprocess.DEVNULL,
        timeout=COMMAND_TIMEOUT_SECS,
        check=True,
    )
    try:
        test_server_lifecycle(binaries / "mongod", scratch, env)
    except BaseException:
        for log in sorted(scratch.glob("mongod-*.log")):
            with log.open(encoding="utf-8", errors="replace") as output:
                print(f"Last 200 lines of {log.name}:", file=sys.stderr)
                sys.stderr.writelines(deque(output, maxlen=200))
        raise


def terminate_test(signum: int, _frame: FrameType | None) -> None:
    """Unwind the child process and scratch directory on Evergreen cancellation."""
    raise SystemExit(128 + signum)


def initialize_package_test(arch: str) -> None:
    if sys.platform != "darwin" or platform.machine() != arch:
        raise ValueError(f"This test must run on native macOS {arch}")
    if os.geteuid() == 0:
        raise ValueError("This test must run as an unprivileged user")
    signal.signal(signal.SIGTERM, terminate_test)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--arch", choices=("arm64", "x86_64"), required=True)
    parser.add_argument("--package-kind", choices=("server", "crypt_v1"), default="server")
    parser.add_argument("--edition", choices=("Community", "Enterprise"), required=True)
    parser.add_argument("--build-id", required=True)
    parser.add_argument("--task-id", required=True)
    parser.add_argument("--scratch-parent", type=Path, required=True)
    args = parser.parse_args()
    try:
        initialize_package_test(args.arch)
    except ValueError as exc:
        parser.error(str(exc))
    provenance = (args.build_id, args.task_id)
    with tempfile.TemporaryDirectory(dir=args.scratch_parent) as temporary_directory:
        scratch = Path(temporary_directory).resolve()
        if args.package_kind == "crypt_v1":
            test_crypt_package(args.archive, scratch, args.arch, provenance=provenance)
            print("macOS crypt_shared package checks passed.", flush=True)
            return
        test_server_package(args.archive, scratch, args.arch, args.edition, provenance=provenance)
    print("macOS package checks passed.", flush=True)


if __name__ == "__main__":
    main()
