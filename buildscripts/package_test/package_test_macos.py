"""Exercise the signed macOS server tarball in a private directory."""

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
from pathlib import Path
from types import FrameType

from pymongo import MongoClient

from buildscripts.package_test.package_test_archive import validate_top_level_directory
from buildscripts.package_test.package_test_provenance import (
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


def validate_package_provenance(binaries: Path, build_id: str, task_id: str) -> None:
    if skip_reason := release_binary_provenance_skip_reason():
        print(f"Skipping release binary provenance validation for {skip_reason}.", flush=True)
        return

    api = RetryingEvergreenApi.get_api(
        auth=EvgAuth(os.environ["evergreen_api_user"], os.environ["evergreen_api_key"])
    )
    tasks = package_test_task_chain(api, task_id, build_id)
    provenance = fetch_release_binary_provenance_from_tasks(
        tasks, "package", refetch_task=api.task_by_id
    )
    hashes = {name: {"sha256": hash_file(binaries / name)} for name in RELEASE_BINARY_NAMES}
    validate_release_binary_provenance_hashes(provenance, hashes, build_id)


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


def terminate_test(signum: int, _frame: FrameType | None) -> None:
    """Unwind the child process and scratch directory on Evergreen cancellation."""
    raise SystemExit(128 + signum)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--arch", choices=("arm64", "x86_64"), required=True)
    parser.add_argument("--edition", choices=("Community", "Enterprise"), required=True)
    parser.add_argument("--build-id", required=True)
    parser.add_argument("--task-id", required=True)
    parser.add_argument("--scratch-parent", type=Path, required=True)
    args = parser.parse_args()
    if sys.platform != "darwin" or platform.machine() != args.arch:
        parser.error(f"This test must run on native macOS {args.arch}")
    if os.geteuid() == 0:
        parser.error("This test must run as an unprivileged user")

    signal.signal(signal.SIGTERM, terminate_test)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with tempfile.TemporaryDirectory(dir=args.scratch_parent) as temporary_directory:
        scratch = Path(temporary_directory).resolve()
        package = extract_package(args.archive, scratch, args.arch, args.edition)
        validate_plist(package / "macos_mongodb.plist")
        env = child_environment(scratch)
        binaries = package / "bin"
        for name in RELEASE_BINARY_NAMES:
            validate_binary(binaries / name, args.arch, env)
        validate_package_provenance(binaries, args.build_id, args.task_id)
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
    print("macOS package checks passed.", flush=True)


if __name__ == "__main__":
    main()
