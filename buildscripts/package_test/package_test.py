import argparse
import atexit
import dataclasses
import fnmatch
import json
import logging
import os
import platform
import re
import shlex
import subprocess
import sys
import tarfile
import threading
import time
import traceback
import uuid
from concurrent import futures
from pathlib import Path
from typing import Any, Generator, Optional
from urllib.parse import urlparse

import requests
from retry.api import retry_call

from buildscripts.package_test.package_test_archive import validate_top_level_directory
from buildscripts.package_test.package_test_commands import (
    PACKAGE_MANAGER_COMMANDS,
    build_os_setup_commands,
    build_package_test_internal_args,
    build_python_setup_commands,
    build_update_command,
)
from buildscripts.package_test.package_test_container import (
    CONTAINER_TIMEOUT_SECONDS,
    ContainerError,
    ContainerRuntime,
    ContainerTestRuntime,
    RunningContainer,
    create_container_runtime,
)
from buildscripts.package_test.package_test_internal import write_compressed_text_file
from buildscripts.package_test.package_test_provenance import (
    CRYPT_RELEASE_BINARY_NAMES,
    RELEASE_BINARY_NAMES,
    combine_execution_log_validation_summaries,
    extract_file_from_tar_by_basename,
    fetch_release_binary_provenance_from_tasks,
    fetch_release_execution_log_from_tasks,
    fetch_task_artifact_to_file,
    find_build_task,
    find_task_artifact_url_with_retry,
    is_release_branch_project,
    is_server_release_project,
    package_test_task_chain,
    release_binary_name_from_path,
    should_create_release_binary_provenance,
    validate_compact_execution_log_file,
    validate_release_binary_provenance_against_archive,
    validate_release_binary_provenance_identity,
    validate_release_toolchain_provenance,
    validate_task_toolchain_provenance,
)
from buildscripts.package_test.toolchain_versions import should_require_production_toolchain
from buildscripts.resmokelib.utils import evergreen_conn
from buildscripts.simple_report import Report, Result

root = logging.getLogger()
root.setLevel(logging.DEBUG)

handler = logging.StreamHandler(sys.stdout)
handler.setLevel(logging.DEBUG)
formatter = logging.Formatter("[%(asctime)s]%(levelname)s:%(message)s")
handler.setFormatter(formatter)
root.addHandler(handler)

ARCHIVE_DIST_TEST_EXECUTION_LOG_PATH = ".bazel_release_execution_log.binpb.zst"
DEFAULT_RELEASE_BINARY_ARCHIVE_PATH = Path("mongo-binaries.tgz")


def _package_test_tasks(api: Any, build_id: str) -> list[Any]:
    """Use the test's dependency chain in CI; allow build selection for local reproduction."""
    task_id = os.environ.get("task_id")
    if task_id:
        return package_test_task_chain(api, task_id, build_id)
    return api.tasks_by_build(build_id)


def download_packages_from_build(
    build_id: str, download_dir: Path, package_task_display_name: str = "package"
) -> Path:
    """
    Download the packages artifact from the Evergreen API.

    This is needed because private artifacts require authenticated access.
    The Evergreen API client handles authentication and downloads the file
    to a local path that can be mounted into Docker containers.

    Args:
        build_id: The Evergreen build ID to search for the package task
        download_dir: Directory where the packages tarball should be downloaded
        package_task_display_name: The Evergreen task display name that owns the Packages artifact

    Returns:
        The local path to the downloaded packages tarball
    """
    logging.info(
        "Fetching packages artifact from Evergreen API for build: %s (task: %s)",
        build_id,
        package_task_display_name,
    )

    evg_api = evergreen_conn.get_evergreen_api()
    tasks = _package_test_tasks(evg_api, build_id)

    package_task = find_build_task(tasks, package_task_display_name)
    logging.info("Found package task: %s", package_task.task_id)

    # The Evergreen API may serve a stale artifact list for the package task
    # due to secondary replication lag (DEVPROD-32223, BF-45409). Retry the
    # "Packages" artifact lookup, refetching the task each attempt.
    packages_url = find_task_artifact_url_with_retry(
        package_task,
        "Packages",
        lambda: find_build_task(evg_api.tasks_by_build(build_id), package_task_display_name),
    )
    logging.info("Found Packages artifact URL: %s", packages_url)

    # Download the packages file
    download_dir.mkdir(parents=True, exist_ok=True)
    local_path = download_dir / "packages.tgz"

    logging.info("Downloading packages to: %s", local_path)
    response = requests.get(packages_url, stream=True, timeout=300)
    response.raise_for_status()

    with open(local_path, "wb") as f:
        for chunk in response.iter_content(chunk_size=8192):
            f.write(chunk)

    logging.info("Downloaded packages successfully: %s", local_path)
    return local_path


def get_release_binary_provenance_for_validation(
    binary_provenance_file: Optional[str],
    evg_build_id: Optional[str],
    binary_provenance_task_name: str,
    download_dir: Path,
) -> str:
    """Get release binary provenance to validate package provenance."""

    if binary_provenance_file:
        binary_provenance_path = Path(binary_provenance_file)
        logging.info("Reading release binary provenance from: %s", binary_provenance_path)
        provenance_text = binary_provenance_path.read_text()
        if evg_build_id:
            tasks = _package_test_tasks(evergreen_conn.get_evergreen_api(), evg_build_id)
            build_task = find_build_task(tasks, binary_provenance_task_name)
            validate_release_binary_provenance_identity(json.loads(provenance_text), build_task)
        return provenance_text

    if not evg_build_id:
        raise RuntimeError(
            "Release package build provenance validation requires either "
            "--binary-provenance-file or --evg-build-id."
        )

    evg_project = os.environ.get("project")
    if not evg_project:
        raise RuntimeError(
            "Release package build provenance validation requires the Evergreen project "
            "expansion in the 'project' environment variable."
        )

    evg_api = evergreen_conn.get_evergreen_api()
    tasks = _package_test_tasks(evg_api, evg_build_id)

    if is_server_release_project(evg_project) or binary_provenance_task_name != "package":
        logging.info(
            "Fetching release binary provenance from Evergreen task: %s",
            binary_provenance_task_name,
        )
        return fetch_release_binary_provenance_from_tasks(tasks, binary_provenance_task_name)

    logging.info(
        "Fetching release binary provenance from archive_dist_test for Evergreen " "project: %s",
        evg_project,
    )
    return fetch_release_binary_provenance_from_tasks(tasks, "archive_dist_test")


def get_release_execution_logs_for_validation(
    execution_log_files: Optional[list[str]],
    evg_build_id: Optional[str],
    execution_log_task_name: Optional[str],
    download_dir: Path,
) -> list[tuple[str, Path]]:
    """Get release execution logs to validate package provenance."""

    if execution_log_files:
        return [(f"local:{path}", Path(path)) for path in execution_log_files]

    if not evg_build_id:
        raise RuntimeError(
            "Release package build provenance validation requires either "
            "--execution-log-file or --evg-build-id."
        )

    evg_project = os.environ.get("project")
    if not evg_project:
        raise RuntimeError(
            "Release package build provenance validation requires the Evergreen project "
            "expansion in the 'project' environment variable."
        )

    evg_api = evergreen_conn.get_evergreen_api()
    tasks = _package_test_tasks(evg_api, evg_build_id)

    if is_server_release_project(evg_project) or (
        execution_log_task_name and execution_log_task_name != "package"
    ):
        task_name = execution_log_task_name or "package"
        logging.info("Fetching release execution log from Evergreen task: %s", task_name)
        return [
            (
                task_name,
                fetch_release_execution_log_from_tasks(
                    tasks, task_name, download_dir / "release_execution_log.binpb.zst"
                ),
            )
        ]

    task_name = "archive_dist_test"
    logging.info(
        "Fetching release execution log from archive_dist_test Artifacts for Evergreen project: %s",
        evg_project,
    )
    return [
        (
            task_name,
            fetch_release_execution_log_from_archive_artifacts(
                tasks, task_name, download_dir / "archive_dist_test_artifacts.tgz", download_dir
            ),
        )
    ]


def get_release_binary_archive_for_validation(
    binary_archive_file: Optional[str],
    evg_build_id: Optional[str],
    binary_archive_task_name: str,
    binary_archive_artifact_name: Optional[str],
    download_dir: Path,
) -> Path:
    """Get the release binary archive whose binaries should match provenance."""

    if binary_archive_file:
        archive_path = Path(binary_archive_file)
        logging.info("Reading release binary archive from: %s", archive_path)
        return archive_path

    if binary_archive_artifact_name:
        if not evg_build_id:
            raise RuntimeError(
                "Release package build provenance validation requires --evg-build-id when "
                "--evg-binary-provenance-archive-artifact-name is provided."
            )

        evg_api = evergreen_conn.get_evergreen_api()
        tasks = _package_test_tasks(evg_api, evg_build_id)
        logging.info(
            "Fetching release binary archive artifact '%s' from Evergreen task: %s",
            binary_archive_artifact_name,
            binary_archive_task_name,
        )
        build_task = find_build_task(tasks, binary_archive_task_name)
        return fetch_task_artifact_to_file(
            build_task, binary_archive_artifact_name, download_dir / "release_binary_archive"
        )

    if DEFAULT_RELEASE_BINARY_ARCHIVE_PATH.is_file():
        logging.info("Reading release binary archive from: %s", DEFAULT_RELEASE_BINARY_ARCHIVE_PATH)
        return DEFAULT_RELEASE_BINARY_ARCHIVE_PATH

    raise RuntimeError(
        "Release package build provenance validation requires a release binary archive. "
        "Provide --binary-provenance-archive-file, provide "
        "--evg-binary-provenance-archive-artifact-name with --evg-build-id, or run from an "
        f"Evergreen package-test task with {DEFAULT_RELEASE_BINARY_ARCHIVE_PATH} present."
    )


def fetch_release_execution_log_from_archive_artifacts(
    tasks: list[Any], task_display_name: str, artifacts_path: Path, output_dir: Path
) -> Path:
    """Fetch the archive_dist_test execution log from the existing Artifacts tarball."""

    archive_task = find_build_task(tasks, task_display_name)
    fetch_task_artifact_to_file(archive_task, "Artifacts", artifacts_path)
    return extract_file_from_tar_by_basename(
        artifacts_path, ARCHIVE_DIST_TEST_EXECUTION_LOG_PATH, output_dir
    )


def should_validate_package_build_provenance() -> bool:
    """Return whether this package test invocation should validate build provenance."""

    is_patch = os.environ.get("is_patch")
    is_release = os.environ.get("is_release", "false")
    should_validate = should_create_release_binary_provenance()
    logging.info(
        "Release package provenance validation: %s (is_patch=%s, is_release=%s)",
        should_validate,
        is_patch,
        is_release,
    )
    return should_validate


# Lookup table used when building and running containers
# os_name, Optional[(base_image, package_manager, frozenset(base_packages), python_command)]
# Pin the RHEL 7 Python image so package tests do not depend on the mutable RHSCL repository.
RHEL7_PYTHON_IMAGE = (
    "registry.access.redhat.com/ubi7/python-38@"
    "sha256:6d8cf22d54a80f6e1c9ef394ed155fe9fe12864aa3b5f25547c149bd87ff8a89"
)
RHEL7_PYTHON_COMMAND = "/opt/rh/rh-python38/root/usr/bin/python3"
RHEL7_OS_NAMES = frozenset(["rhel70", "rhel71", "rhel72", "rhel79"])
RHEL7_DOCKER_CONFIG = (
    RHEL7_PYTHON_IMAGE,
    "yum",
    frozenset(
        [
            "wget",
            "pkgconfig",
            "systemd",
            "procps",
            "file",
        ]
    ),
    RHEL7_PYTHON_COMMAND,
)

OS_DOCKER_LOOKUP = {
    "amazon": None,
    "amzn64": None,
    "amazon2": (
        "amazonlinux:2",
        "yum",
        frozenset(["python", "python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "amazon2023": (
        "amazonlinux:2023",
        "yum",
        frozenset(["python", "python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "debian10": (
        "debian:10-slim",
        "apt",
        frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps", "file"]),
        "python3",
    ),
    "debian11": (
        "debian:11-slim",
        "apt",
        frozenset(
            ["python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps", "file"]
        ),
        "python3",
    ),
    "debian12": (
        "debian:12-slim",
        "apt",
        frozenset(
            ["python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps", "file"]
        ),
        "python3",
    ),
    "debian13": (
        "debian:13-slim",
        "apt",
        frozenset(
            [
                "python3",
                "python-is-python3",
                "wget",
                "pkg-config",
                "systemd",
                "systemd-dev",
                "procps",
                "file",
            ]
        ),
        "python3",
    ),
    "debian71": (
        "debian:7-slim",
        "apt",
        frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps", "file"]),
        "python3",
    ),
    "debian81": (
        "debian:8-slim",
        "apt",
        frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps", "file"]),
        "python3",
    ),
    "debian92": (
        "debian:9-slim",
        "apt",
        frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps", "file"]),
        "python3",
    ),
    "linux_i686": None,
    "linux_x86_64": None,
    "macos": None,
    "osx": None,
    "osx-ssl": None,
    "rhel55": None,
    "rhel57": None,
    "rhel62": None,
    "rhel70": RHEL7_DOCKER_CONFIG,
    "rhel71": RHEL7_DOCKER_CONFIG,
    "rhel72": RHEL7_DOCKER_CONFIG,
    "rhel79": RHEL7_DOCKER_CONFIG,
    "rhel8": (
        "almalinux:8",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel80": (
        "almalinux:8",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel81": (
        "almalinux:8",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel82": (
        "almalinux:8",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel83": (
        "almalinux:8",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel88": (
        "almalinux:8",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel9": (
        "almalinux:9",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel90": (
        "almalinux:9",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel93": (
        "almalinux:9",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "rhel10": (
        "almalinux:10",
        "yum",
        frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
        "python3",
    ),
    "sunos5": None,
    "suse11": None,
    "suse12": None,
    "suse15": (
        "registry.suse.com/suse/sle15:15.5",
        "zypper",
        frozenset(["python3", "wget", "pkg-config", "systemd", "procps", "file"]),
        "python3",
    ),
    "suse16": (
        "registry.suse.com/bci/bci-base:16.0",
        "zypper",
        frozenset(["python3", "wget", "pkg-config", "systemd", "procps", "file"]),
        "python3",
    ),
    # Has the same error as above
    "ubuntu1204": None,
    "ubuntu1404": None,
    "ubuntu1604": (
        "ubuntu:16.04",
        "apt",
        frozenset(
            ["apt-utils", "python", "python3", "wget", "pkg-config", "systemd", "procps", "file"]
        ),
        "python3",
    ),
    "ubuntu1804": (
        "ubuntu:18.04",
        "apt",
        frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps", "file"]),
        "python3",
    ),
    "ubuntu2004": (
        "ubuntu:20.04",
        "apt",
        frozenset(
            ["python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps", "file"]
        ),
        "python3",
    ),
    "ubuntu2204": (
        "ubuntu:22.04",
        "apt",
        frozenset(
            ["python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps", "file"]
        ),
        "python3",
    ),
    "ubuntu2404": (
        "ubuntu:24.04",
        "apt",
        frozenset(
            ["python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps", "file"]
        ),
        "python3",
    ),
    "ubuntu2604": (
        "ubuntu:26.04",
        "apt",
        frozenset(
            [
                "python3",
                "python-is-python3",
                "wget",
                "pkg-config",
                "systemd",
                "systemd-dev",
                "procps",
                "file",
            ]
        ),
        "python3",
    ),
    "windows": None,
    "windows_i686": None,
    "windows_x86_64": None,
    "windows_x86_64-2008plus": None,
    "windows_x86_64-2008plus-ssl": None,
    "windows_x86_64-2012plus": None,
}

# These versions are marked "current" but in fact are EOL
VERSIONS_TO_SKIP: set[str] = set(["3.*", "4.*", "5.*", "6.*"])
DISABLED_TESTS: set[tuple[str, str]] = set()


@dataclasses.dataclass
class Test:
    """Class to track a single test."""

    os_name: str
    version: str
    edition: str
    base_image: str = dataclasses.field(default="", repr=False)
    package_manager: str = dataclasses.field(default="", repr=False)
    update_command: str = dataclasses.field(default="", repr=False)
    install_command: str = dataclasses.field(default="", repr=False)
    base_packages: list[str] = dataclasses.field(default_factory=list)
    python_command: str = dataclasses.field(default="", repr=False)
    packages_urls: list[str] = dataclasses.field(default_factory=list)
    package_kind: str = "server"
    release_binary_hashes: dict[str, str] | None = dataclasses.field(default=None, repr=False)
    packages_paths: list[Path] = dataclasses.field(default_factory=list)
    attempts: int = dataclasses.field(default=0)

    def __post_init__(self) -> None:
        assert OS_DOCKER_LOOKUP[self.os_name] is not None

        self.base_image = OS_DOCKER_LOOKUP[self.os_name][0]
        self.package_manager = OS_DOCKER_LOOKUP[self.os_name][1]
        self.base_packages = sorted(set(OS_DOCKER_LOOKUP[self.os_name][2]) | {"binutils"})
        self.python_command = OS_DOCKER_LOOKUP[self.os_name][3]

        self.update_command = build_update_command(self.package_manager, self.os_name)
        self.install_command = PACKAGE_MANAGER_COMMANDS[self.package_manager]["install"]

    def __repr__(self) -> str:
        ret = f"\nTest:\n\tos: {self.os_name}\n"
        ret += f"image: {self.base_image}\n"
        ret += f"\tversion: {self.version}\n"
        ret += f"\tpackages_urls: {self.packages_urls}\n"
        ret += f"\tpackages_paths: {self.packages_paths}\n"
        return ret

    def name(self) -> str:
        return self.os_name + "-" + self.edition + "-" + self.version


def get_image(test: Test, runtime: ContainerRuntime) -> str:
    tries = 1
    while True:
        try:
            logging.info(
                "Pulling base image for %s: %s, try %s", test.os_name, test.base_image, tries
            )
            base_image = runtime.pull(test.base_image)
        except ContainerError as exc:
            if tries >= 5:
                logging.error(
                    "Could not pull base image %s after %s tries: %s", test.base_image, tries, exc
                )
                raise exc
        else:
            return base_image
        finally:
            tries += 1
            time.sleep(1)


def join_commands(commands: list[str], sep: str = " && ") -> str:
    return sep.join(commands)


def build_rhel_subscription_volumes() -> list[str]:
    """Mount the subscribed Evergreen host's material into the package-test container."""

    return [
        "/etc/pki/entitlement/:/run/secrets/etc-pki-entitlement:ro",
        "/etc/pki/consumer/:/run/secrets/etc-pki-consumer:ro",
        "/etc/rhsm:/run/secrets/rhsm:ro",
        "/etc/yum.repos.d/redhat.repo:/run/secrets/redhat.repo:ro",
        "/etc/yum.repos.d/redhat-rhsm.repo:/run/secrets/redhat-rhsm.repo:ro",
    ]


def run_test_with_timeout(test: Test, runtime: ContainerRuntime, timeout: int) -> Result:
    start_time = time.time()
    test_runtime = ContainerTestRuntime(runtime)
    future: futures.Future[Result] = futures.Future()

    def execute_test() -> None:
        try:
            future.set_result(run_test(test, test_runtime))
        except BaseException as exc:
            future.set_exception(exc)

    # ThreadPoolExecutor joins workers at interpreter shutdown even with wait=False.
    # A canceled test must not keep the report or the Python process from finishing.
    threading.Thread(target=execute_test, daemon=True).start()
    result: Result | None = None
    try:
        try:
            result = future.result(timeout=timeout)
        except futures.TimeoutError:
            end_time = time.time()
            logging.debug("Test %s timed out", test)
            result = Result(
                status="fail",
                test_file=test.name(),
                start=start_time,
                log_raw="test timed out",
                end=end_time,
                exit_code=1,
            )
    finally:
        try:
            test_runtime.close()
        except ContainerError as exc:
            logging.error("Failed to clean up test containers: %s", exc)
            if result is not None:
                result["log_raw"] += f"\nFailed to clean up test containers: {exc}\n"
                result["status"] = "fail"
                result["exit_code"] = 1
    assert result is not None
    return result


def run_test(test: Test, runtime: ContainerRuntime) -> Result:
    result = Result(status="pass", test_file=test.name(), start=time.time(), log_raw="")

    log_name = f"logs/{test.name()}_{test.version}_{uuid.uuid4().hex}.log"
    test_docker_root = Path("/mnt/package_test").resolve()
    log_docker_path = Path.joinpath(test_docker_root, log_name)
    test_external_root = Path(__file__).parent.resolve()
    logging.debug(test_external_root)
    log_external_path = Path.joinpath(test_external_root, log_name)
    commands: list[str] = ["export PYTHONIOENCODING=UTF-8"]

    # Custom builds (see etc/evergreen_yml_components/custom_builds/README.md) may
    # link the produced packages against libraries installed on the host but not in
    # the stock container image (e.g. a system OpenSSL 3, mounted into the container
    # below). Register the library directories with the dynamic linker so the
    # installed binaries resolve them no matter how they are launched (the test
    # starts mongod via a systemctl emulator, which does not propagate this
    # process's environment). A no-op unless the variant sets the
    # custom_ld_library_path expansion.
    custom_ld_library_path = os.environ.get("custom_ld_library_path")
    if custom_ld_library_path:
        ld_dirs = " ".join(f"'{d}'" for d in custom_ld_library_path.split(":"))
        commands.append(
            f"printf '%s\n' {ld_dirs} > /etc/ld.so.conf.d/zz-mongo-custom-build.conf && ldconfig"
        )

    if test.os_name.startswith("rhel"):
        # RHEL distros need EPEL for Compass dependencies
        commands += [
            "yum -y install yum-utils epel-release",
            "yum-config-manager --enable epel",
        ]
    if test.os_name.startswith("debian92") or test.os_name.startswith("debian10"):
        # Adapted from https://stackoverflow.com/questions/76094428/debian-stretch-repositories-404-not-found
        # Debian92 renamed its repos to archive
        # The first two sed commands are to replace debian92's sources list to archive repo
        # The last sed command will delete all lines matching "stretch-updates"
        commands += [
            "sed -i -e 's/deb.debian.org/archive.debian.org/g' \
                -e 's|security.debian.org|archive.debian.org/|g' \
                -e '/stretch-updates/d' /etc/apt/sources.list",
        ]

    commands += build_os_setup_commands(test.package_manager, test.os_name)

    commands += [
        test.update_command,
        test.install_command.format(" ".join(test.base_packages)),
    ]

    commands += build_python_setup_commands(test.python_command)

    os.makedirs(log_external_path.parent, exist_ok=True)

    # Transform file:// URLs to use Docker-mounted paths
    docker_packages_urls = []
    for url in test.packages_urls:
        parsed_url = urlparse(url)
        if parsed_url.scheme == "file":
            host_path = Path(parsed_url.path)
            # Check if the path is within the test_external_root (buildscripts dir)
            try:
                relative_path = host_path.relative_to(test_external_root)
                # Transform to Docker-mounted path
                docker_path = Path(test_docker_root) / relative_path
                docker_packages_urls.append(f"file://{docker_path}")
            except ValueError:
                # Path is not relative to test_external_root
                docker_packages_urls.append(url)
        else:
            docker_packages_urls.append(url)

    internal_test_options = build_package_test_internal_args(
        test.edition,
        test.os_name,
        docker_packages_urls,
        getattr(args, "skip_system_library_check", False),
        test.package_kind,
    )
    commands.append(
        shlex.join(
            [
                "python3",
                "/mnt/package_test/package_test_internal.py",
                str(log_docker_path),
                *internal_test_options,
            ]
        )
    )
    logging.debug(
        "Attempting to run the following container commands:\n\t%s",
        join_commands(commands, sep="\n\t"),
    )

    container: RunningContainer | None = None
    try:
        image = get_image(test, runtime)
        # Mount the custom build's library prefix (e.g. a system OpenSSL 3) into the
        # container; the ld.so.conf.d command above makes the linker find it.
        # A no-op unless the variant sets the mongo_openssl_root expansion.
        volumes = [f"{test_external_root}:{test_docker_root}"]
        if test.os_name in RHEL7_OS_NAMES:
            volumes.extend(build_rhel_subscription_volumes())
        openssl_root = os.environ.get("mongo_openssl_root")
        if openssl_root:
            volumes.append(f"{openssl_root}:{openssl_root}:ro")
        container = runtime.run(
            image,
            command=["bash", "-c", join_commands(commands)],
            volumes=volumes,
            environment={"MONGO_RELEASE_BINARY_HASHES": json.dumps(test.release_binary_hashes)}
            if test.release_binary_hashes is not None
            else {},
        )
        for log in container.logs():
            result["log_raw"] += log.decode("UTF-8")
            # This is pretty verbose, lets run this way for a while and we can delete this if it ends up being too much
            logging.debug(log.decode("UTF-8").strip())
        result["exit_code"] = container.wait()
    except ContainerError as exc:
        traceback.print_exception(type(exc), exc, exc.__traceback__)
        logging.error("Container operation failed: %s", exc)
        result["log_raw"] += f"\nContainer operation failed: {exc}\n"
        result["end"] = time.time()
        result["status"] = "fail"
        result["exit_code"] = 1
        return result
    finally:
        if container is not None:
            try:
                container.remove()
            except ContainerError as exc:
                logging.error("Failed to remove test container: %s", exc)
                result["log_raw"] += f"\nFailed to remove test container: {exc}\n"
                result["status"] = "fail"
                result["exit_code"] = 1

    if result["exit_code"] == 0:
        try:
            with open(log_external_path, "r") as log_raw:
                result["log_raw"] += log_raw.read()
        except OSError as oserror:
            logging.error("Failed to open %s with error %s", log_external_path, oserror)

    if result["exit_code"] != 0:
        logging.error("Failed test %s with exit code %s", test, result["exit_code"])
        result["status"] = "fail"
    result["end"] = time.time()
    return result


logging.info("Attempting to download current mongo releases json")
r = retry_call(
    requests.get,
    fargs=["https://downloads.mongodb.org/current.json"],
    fkwargs={"timeout": 30},
    tries=5,
    delay=5,
)
current_releases = r.json()

logging.info("Attempting to download current mongo tools releases json")
r = retry_call(
    requests.get,
    fargs=["https://downloads.mongodb.org/tools/db/release.json"],
    fkwargs={"timeout": 30},
    tries=5,
    delay=5,
)
current_tools_releases = r.json()

logging.info("Attempting to download current mongosh releases json")
r = retry_call(
    requests.get,
    fargs=["https://downloads.mongodb.com/compass/mongosh.json"],
    fkwargs={"timeout": 30},
    tries=5,
    delay=5,
)
mongosh_releases = r.json()


def iterate_over_downloads() -> Generator[dict[str, Any], None, None]:
    # TODO: TOOLS-3204 - we need to sub the arch alias until package
    # rchitectures are named consistently with the server packages
    for version in current_releases["versions"]:
        for download in version["downloads"]:
            if download["edition"] == "source":
                continue
            if should_skip_version(version["version"]):
                continue
            download["version"] = version["version"]
            yield download


def should_skip_version(version: str) -> bool:
    """Return True when version matches a skip entry (supports wildcards such as '4.*')."""
    return any(fnmatch.fnmatchcase(version, pattern) for pattern in VERSIONS_TO_SKIP)


def get_tools_package(arch_name: str, os_name: str) -> Optional[str]:
    # TODO: MONGOSH-1308 - we need to sub the arch alias until package
    # architectures are named consistently with the server packages
    if (
        arch_name == "aarch64"
        and not os_name.startswith("amazon")
        and not os_name.startswith("rhel")
    ):
        arch_name = "arm64"

    # Tools packages are only published to the latest RHEL version supported on master, but
    # the tools binaries are cross compatible with other RHEL versions
    # (see https://jira.mongodb.org/browse/SERVER-92939)
    def extract_rhel_major(rhel_string: str) -> str:
        """Extract major version from rhel string (e.g., 'rhel93' -> '9', 'rhel10' -> '10')."""
        version_part = rhel_string[4:]  # Remove 'rhel' prefix
        if not version_part:
            return ""
        # For rhel10+, take first 2 digits; otherwise take first digit
        if version_part[0] == "1" and len(version_part) > 1 and version_part[1].isdigit():
            return version_part[:2]
        return version_part[0]

    def major_version_matches(download_name: str) -> bool:
        if os_name.startswith("rhel") and download_name.startswith("rhel"):
            return extract_rhel_major(os_name) == extract_rhel_major(download_name)
        return download_name == os_name

    for download in current_tools_releases["versions"][0]["downloads"]:
        if major_version_matches(download["name"]) and download["arch"] == arch_name:
            return download["package"]["url"]
    return None


def get_mongosh_package(arch_name: str, os_name: str) -> Optional[str]:
    # TODO: MONGOSH-1308 - we need to sub the arch alias until package
    # architectures are named consistently with the server packages
    if arch_name == "aarch64":
        arch_name = "arm64"
    if arch_name in ("x86_64", "amd64"):
        arch_name = "x86_64"
    pkg_ext = "rpm"
    if "debian" in os_name or "ubuntu" in os_name:
        pkg_ext = "deb"
    for platform_type in mongosh_releases["versions"][0]["downloads"]:
        if platform_type["distro"] == pkg_ext and platform_type["arch"] == arch_name:
            return platform_type["archive"]["url"]
    return None


def get_arch_aliases(arch_name: str) -> list[str]:
    if arch_name in ("amd64", "x86_64"):
        return ["amd64", "x86_64"]
    if arch_name in ("ppc64le", "ppc64el"):
        return ["ppc64le", "ppc64el"]
    return [arch_name]


def get_edition_alias(edition_name: str) -> str:
    if edition_name in ("base", "targeted"):
        return "org"
    return edition_name


def validate_enterprise(sources_text, edition, binfile):
    if edition != "enterprise" and edition != "atlas":
        if "src/mongo/db/modules/enterprise" in sources_text:
            raise Exception(f"Found enterprise code in {edition} binary {binfile}.")
    else:
        if "src/mongo/db/modules/enterprise" not in sources_text:
            raise Exception(f"Failed to find enterprise code in {edition} binary {binfile}.")


def validate_atlas(sources_text, edition, binfile):
    if edition != "atlas":
        if "/modules/atlas/" in sources_text:
            raise Exception(f"Found atlas code in {edition} binary {binfile}.")
    else:
        if "/modules/enterprise/" not in sources_text:
            raise Exception(f"Failed to find atlas code in {edition} binary {binfile}.")


def validate_no_libdwarf(sources_text, edition, binfile):
    if "third_party/libdwarf" in sources_text:
        raise Exception(f"Found LGPL code from libdwarf in {edition} binary {binfile}.")


arches: set[str] = set()
oses: set[str] = set()
editions: set[str] = set()
versions: set[str] = set()

for dl in iterate_over_downloads():
    editions.add(get_edition_alias(dl["edition"]))
    arches.add(dl["arch"])
    oses.add(dl["target"])
    versions.add(dl["version"])

parser = argparse.ArgumentParser(
    description="Test package installs in Docker or Podman containers on native hosts."
)
parser.add_argument(
    "--container-runtime",
    choices=("docker", "podman"),
    default="docker",
    help="Container runtime used to test package installs (default: docker).",
)
parser.add_argument(
    "--arch",
    type=str,
    help="Arch of packages to test",
    choices=["auto"] + list(arches),
    default="auto",
)
parser.add_argument(
    "--skip-enterprise-check",
    action="store_true",
    help="Skip checking archives debug symbols to make sure enterprise code was correctly used.",
    default=False,
)
parser.add_argument(
    "--skip-release-binary-provenance-check",
    action="store_true",
    help="Skip release binary provenance validation.",
    default=False,
)
parser.add_argument(
    "-r", "--retries", type=int, help="Number of times to retry failed tests", default=3
)
subparsers = parser.add_subparsers(dest="command")
release_test_parser = subparsers.add_parser("release")
release_test_parser.add_argument(
    "--os",
    type=str,
    help="OS of docker image to run test(s) on. All means run all os tests on this arch. None means run no os test on this arch (except for one specified in extra-packages.",
    choices=["all"] + list(oses),
    default="all",
)
release_test_parser.add_argument(
    "-e",
    "--edition",
    help="Server edition to run tests for",
    choices=["all"] + list(editions),
    default="all",
)
release_test_parser.add_argument(
    "-v",
    "--server-version",
    type=str,
    help="Version of MongoDB to run tests for",
    choices=["all"] + list(versions),
    default="all",
)
release_test_parser.add_argument(
    "--skip-system-library-check",
    action="store_true",
    help="Skip checking the direct system-library dependencies of server binaries.",
    default=False,
)
release_test_parser.add_argument(
    "--evg-project",
    type=str,
    help="The evergreen project this is intended to run under (master only). Note that this interface is primarly for evergreen to set, and so the script will check if its is appropriate to run the tests.",
    default="",
)
branch_test_parser = subparsers.add_parser("branch")
branch_test_parser.add_argument(
    "--package-kind",
    choices=["server", "crypt_v1"],
    default="server",
    help="Expected package kind; fail if the archive contains a different kind.",
)
branch_test_parser.add_argument(
    "-t",
    "--test",
    type=str,
    help="Space-separated tuple of (test_os, package_archive_path). For example: ubuntu2004 https://s3.amazonaws.com/mciuploads/${project}/${build_variant}/${revision}/artifacts/${build_id}-packages.tgz.",
    action="append",
    nargs=2,
    default=[],
)
branch_test_parser.add_argument(
    "-e", "--edition", type=str, help="Server edition being tested", required=True
)
branch_test_parser.add_argument(
    "-v", "--server-version", type=str, help="Server version being tested", required=True
)
branch_test_parser.add_argument(
    "--evg-build-id",
    type=str,
    help="Evergreen build ID. If provided, the packages URL will be fetched "
    "from the Evergreen API (required for private artifacts).",
    default=None,
)
branch_test_parser.add_argument(
    "--evg-package-task-name",
    type=str,
    help="Evergreen task display name that owns the Packages artifact when using --evg-build-id.",
    default="package",
)
branch_test_parser.add_argument(
    "--binary-provenance-file",
    type=str,
    help="Path to a release binary provenance JSON file. Validates that release binaries "
    "match binaries produced by a release-safe Bazel build command.",
    default=None,
)
branch_test_parser.add_argument(
    "--binary-provenance-archive-file",
    type=str,
    help="Path to the release binary archive whose binaries should match provenance.",
    default=None,
)
branch_test_parser.add_argument(
    "--evg-binary-provenance-task-name",
    type=str,
    help=(
        "Evergreen task display name that owns the Release Binary Provenance artifact when using "
        "--evg-build-id."
    ),
    default="package",
)
branch_test_parser.add_argument(
    "--evg-binary-provenance-archive-artifact-name",
    type=str,
    help=(
        "Evergreen artifact display name for the release binary archive whose binaries should "
        "match provenance. The artifact is fetched from --evg-binary-provenance-task-name."
    ),
    default=None,
)
branch_test_parser.add_argument(
    "--release-binary-name",
    type=str,
    help=(
        "Release binary basename to validate in provenance. Overrides the defaults: "
        "mongod and mongos for server packages, mongo_crypt_v1.so for crypt packages. "
        "May be specified more than once."
    ),
    action="append",
    default=None,
)
branch_test_parser.add_argument(
    "--execution-log-file",
    type=str,
    help="Path to a Bazel compact execution log file. Validates that the release build did not "
    "use remote execution or remote cache hits.",
    action="append",
    default=None,
)
branch_test_parser.add_argument(
    "--evg-execution-log-task-name",
    type=str,
    help=(
        "Evergreen task display name that owns the Release Execution Log artifact when using "
        "--evg-build-id. Non-server projects use archive_dist_test unless this is set to a "
        "non-default task."
    ),
    default=None,
)
args = parser.parse_args()

if args.command == "release":
    evg_project = args.evg_project
    if not evg_project:
        logging.error(
            "Missing '--evg-project' command line option. If trying to run this locally, you will need to set the environment so that --evg-project=mongodb-mongo-master."
        )
        sys.exit(1)
    if is_release_branch_project(evg_project):
        logging.info(
            "Non-master evergreen project detected: '%s', skipping release package testing which is expected to only be run from master branches.",
            evg_project,
        )
        sys.exit(0)

arch: str = args.arch
if arch == "auto":
    arch = platform.machine()

tests: list[Test] = []
urls: list[str] = []

if args.command == "branch":
    if args.package_kind == "server":
        validate_top_level_directory(DEFAULT_RELEASE_BINARY_ARCHIVE_PATH, arch)

    # If evg-build-id is provided, download the packages locally using the Evergreen API
    # This is required for private artifacts which need authenticated access
    download_dir = Path(__file__).parent / "downloaded_packages"
    local_packages_path: Optional[Path] = None
    release_binary_provenance: Optional[str] = None
    release_binary_hashes: dict[str, str] | None = None
    release_execution_logs: list[tuple[str, Path]] = []
    should_validate_provenance = (
        should_validate_package_build_provenance() and not args.skip_release_binary_provenance_check
    )
    release_binary_names = args.release_binary_name or list(
        CRYPT_RELEASE_BINARY_NAMES if args.package_kind == "crypt_v1" else RELEASE_BINARY_NAMES
    )
    if args.evg_build_id:
        local_packages_path = download_packages_from_build(
            args.evg_build_id, download_dir, args.evg_package_task_name
        )
    build_task = None
    if args.evg_build_id and not args.skip_release_binary_provenance_check:
        evg_api = evergreen_conn.get_evergreen_api()
        build_task_name = args.evg_binary_provenance_task_name
        if (
            should_validate_provenance
            and not args.binary_provenance_file
            and not is_server_release_project(os.environ.get("project"))
            and build_task_name == "package"
        ):
            build_task_name = "archive_dist_test"
        build_task = find_build_task(
            _package_test_tasks(evg_api, args.evg_build_id), build_task_name
        )
    if should_validate_provenance:
        release_binary_provenance = get_release_binary_provenance_for_validation(
            args.binary_provenance_file,
            args.evg_build_id,
            args.evg_binary_provenance_task_name,
            download_dir,
        )
        release_binary_archive = get_release_binary_archive_for_validation(
            args.binary_provenance_archive_file,
            args.evg_build_id,
            args.evg_binary_provenance_task_name,
            args.evg_binary_provenance_archive_artifact_name,
            download_dir,
        )
        release_binary_hashes = validate_release_binary_provenance_against_archive(
            release_binary_provenance,
            release_binary_archive,
            args.evg_build_id,
            release_binary_names,
        )
        validate_release_toolchain_provenance(
            release_binary_provenance,
            should_require_production_toolchain(os.environ),
            build_task=build_task,
        )
        logging.info(
            "Validated release binary provenance from %s hash(es) in %s",
            ", ".join(release_binary_names),
            release_binary_archive,
        )
        release_execution_logs = get_release_execution_logs_for_validation(
            args.execution_log_file,
            args.evg_build_id,
            args.evg_execution_log_task_name,
            download_dir,
        )
        execution_log_summaries = []
        for execution_log_source, execution_log_path in release_execution_logs:
            summary = validate_compact_execution_log_file(execution_log_path, allow_empty=True)
            execution_log_summaries.append(summary)
            logging.info(
                "Validated release execution log candidate from %s: checked %s Bazel spawn "
                "action(s), cache hits=%s, runners=%s",
                execution_log_source,
                summary.spawn_count,
                summary.cache_hit_count,
                summary.runner_counts,
            )

        combine_execution_log_validation_summaries(execution_log_summaries)

    elif not args.skip_release_binary_provenance_check:
        # Ordinary patches do not create release binary/hash provenance. They still
        # capture tool versions, including patches using a production release profile.
        if args.binary_provenance_file:
            validate_release_toolchain_provenance(
                Path(args.binary_provenance_file).read_text(),
                should_require_production_toolchain(os.environ),
                build_task=build_task,
            )
        elif args.evg_build_id:
            validate_task_toolchain_provenance(
                build_task,
                lambda: evg_api.task_by_id(build_task.task_id),
                should_require_production_toolchain(os.environ),
            )
        elif should_require_production_toolchain(os.environ):
            raise RuntimeError(
                "Toolchain provenance validation requires --binary-provenance-file or --evg-build-id"
            )

    for test_pair in args.test:
        test_os = test_pair[0]
        # Use local path if packages were downloaded, otherwise use the URL from --test argument
        if local_packages_path:
            # Use file:// protocol for local files - package_test_internal.py will handle this
            package_url = f"file://{local_packages_path.resolve()}"
        else:
            package_url = test_pair[1]
        urls = [package_url]
        if test_os not in OS_DOCKER_LOOKUP:
            logging.error(
                "We have not seen this OS %s before, please add it to OS_DOCKER_LOOKUP", test_os
            )
            sys.exit(1)

        if not OS_DOCKER_LOOKUP[test_os]:
            logging.info(
                "Skipping test on target because the OS has no associated container %s->???",
                test_os,
            )
            continue

        tools_package = get_tools_package(arch, test_os)
        mongosh_package = get_mongosh_package(arch, test_os)
        if tools_package:
            urls.append(tools_package)
        else:
            logging.error("Could not find tools package for %s and %s", arch, test_os)
            sys.exit(1)

        if mongosh_package:
            urls.append(mongosh_package)
        else:
            logging.error("Could not find mongosh package for %s and %s", arch, test_os)
            sys.exit(1)

        # Skip testing the actual deb/rpm packages on Atlas since it only relies on the tarball
        if args.edition != "atlas":
            tests.append(
                Test(
                    os_name=test_os,
                    edition=args.edition,
                    version=args.server_version,
                    packages_urls=urls,
                    package_kind=args.package_kind,
                    release_binary_hashes=release_binary_hashes,
                )
            )

        if not args.skip_enterprise_check:
            logging.info(
                "Checking the source files used to build the binaries, use --skip-enterprise-check to skip this check."
            )

            os.makedirs("dist-test", exist_ok=True)

            tar = tarfile.open("mongo-binaries.tgz", "r:gz")
            for member_info in tar.getmembers():
                logging.info("- extracting: " + member_info.name)
                tar.extract(member_info, path="dist-test")
            tar.close()

            tar = tarfile.open("mongo-debugsymbols.tgz", "r:gz")
            for member_info in tar.getmembers():
                logging.info("- extracting: " + member_info.name)
                tar.extract(member_info, path="dist-test")
            tar.close()

            binary_names_to_check = ["mongod", "mongos"]
            bin_files_to_check = {}
            bin_dir = None
            for dirpath, _dirnames, filenames in os.walk("dist-test"):
                local_bin_files = {}
                for filename in filenames:
                    binary_name = release_binary_name_from_path(filename)
                    if binary_name in binary_names_to_check:
                        local_bin_files[binary_name] = filename
                if set(binary_names_to_check).issubset(local_bin_files):
                    bin_files_to_check = local_bin_files
                    bin_dir = dirpath
                    break

            if bin_dir is None:
                raise Exception("Could not find mongod and mongos in extracted binary archive")

            with open("gdb_commands.txt", "w") as f:
                f.write("info sources")

            for binary_name in binary_names_to_check:
                binfile = bin_files_to_check[binary_name]
                p = subprocess.run(
                    [
                        "/opt/mongodbtoolchain/v5/bin/gdb",
                        "--batch",
                        "--nx",
                        "--command=gdb_commands.txt",
                        f"{os.path.join(bin_dir, binfile)}",
                    ],
                    capture_output=True,
                    text=True,
                )
                output_text = p.stdout + p.stderr
                source_output_path = Path(f"package-test-gdb-sources-{binary_name}.txt.gz")
                write_compressed_text_file(source_output_path, output_text)
                logging.info(
                    "Wrote GDB source output for %s to %s (%d compressed bytes)",
                    binary_name,
                    source_output_path,
                    source_output_path.stat().st_size,
                )

                validate_no_libdwarf(output_text, args.edition, binfile)
                validate_enterprise(output_text, args.edition, binfile)
                validate_atlas(output_text, args.edition, binfile)

                if p.returncode != 0:
                    raise Exception("GDB process exited non-zero!")

# If os is None we only want to do the tests specified in the arguments
if args.command == "release":
    for dl in iterate_over_downloads():
        if args.os not in ["all", dl["target"]]:
            continue

        if args.server_version not in ("all", dl["version"]):
            continue

        # "base" and "targeted" should both match "org"
        if args.edition not in ("all", get_edition_alias(dl["edition"])):
            continue

        # amd64 and x86_64 should be treated as aliases of each other
        if dl["arch"] not in get_arch_aliases(arch):
            continue

        if not OS_DOCKER_LOOKUP[dl["target"]]:
            logging.info(
                "Skipping test on target because the OS has no associated container %s->??? on mongo version %s",
                dl["target"],
                dl["version"],
            )
            continue

        if "packages" not in dl:
            logging.info(
                "Skipping test on target because there are no packages %s->??? on mongo version %s",
                dl["target"],
                dl["version"],
            )
            continue

        if (dl["target"], dl["version"]) in DISABLED_TESTS:
            continue

        test_os: str = dl["target"]
        urls: list[str] = dl["packages"]
        server_version: str = dl["version"]
        edition: str

        version_major, version_minor, _ = server_version.split(".", 2)
        version_major = int(version_major)
        version_minor = int(version_minor)

        # The feeds don't include metapackages, so we need to add them to our
        # URL list for a complete installation.
        repo_uri: str
        package: str
        repo_uri, package = urls[0].rsplit("/", 1)
        match = re.match(r"(\w+-(\w+(?:-unstable)?))-[^-_]+((?:-|_).*)", package)
        if match:
            urls.insert(0, f"{repo_uri}/{match.group(1)}{match.group(3)}")
            # The actual "edition" may be an unstable package release, so we
            # need to capture that.
            package_type = match.group(0).split(".")[-1]
            edition = match.group(2)

            if version_major > 4:
                urls.append(f"{repo_uri}/{match.group(1)}-database{match.group(3)}")

            if (version_major, version_minor) >= (4, 3):
                urls.append(f"{repo_uri}/{match.group(1)}-database-tools-extra{match.group(3)}")

            urls.append(f"{repo_uri}/{match.group(1)}-tools{match.group(3)}")
            urls.append(f"{repo_uri}/{match.group(1)}-mongos{match.group(3)}")

            if package_type == "deb":
                # We removed the built-in shell package for RPM, but for some reason
                # we never removed it from the DEB packages. It's just an empty package
                # we require users to install now...
                urls.append(f"{repo_uri}/{match.group(1)}-shell{match.group(3)}")
        else:
            logging.error("Failed to match package name: %s", package)
            sys.exit(1)

        if (version_major, version_minor) >= (4, 3):
            # The external `tools' package is only compatible with server
            # versions 4.3 and above. Before that, we used the `tools`
            # package built in the server repo.
            tools_package = get_tools_package(arch, test_os)
            if tools_package:
                urls.append(tools_package)
            else:
                logging.error("Could not find tools package for %s and %s", arch, test_os)
                sys.exit(1)

        mongosh_package = get_mongosh_package(arch, test_os)
        if mongosh_package:
            # The mongosh package doesn't work on Ubuntu 16.04
            if test_os != "ubuntu1604":
                urls.append(mongosh_package)
        else:
            logging.error("Could not find mongosh package for %s and %s", arch, test_os)
            sys.exit(1)

        # Skip testing the actual deb/rpm packages on Atlas since it only relies on the tarball
        if args.edition != "atlas":
            tests.append(
                Test(os_name=test_os, packages_urls=urls, edition=edition, version=server_version)
            )

for i in range(5):
    try:
        container_runtime = create_container_runtime(args.container_runtime)
        atexit.register(container_runtime.close)
        docker_username = os.environ.get("docker_username")
        docker_password = os.environ.get("docker_password")
        if all((docker_username, docker_password)):
            logging.info("Logging into docker.io")
            container_runtime.login(username=docker_username, password=docker_password)
        else:
            logging.warning("Skipping container registry login")
        break
    except Exception as ex:
        logging.warning("Failed to initialize %s container runtime: %s", args.container_runtime, ex)
        if i == 4:
            logging.error("Failed to initialize container runtime after 5 tries, exiting")
            sys.exit(1)
        else:
            logging.warning("Retrying...")
            time.sleep(5)

report = Report(results=[], failures=0)
with futures.ThreadPoolExecutor(max_workers=os.cpu_count()) as tpe:
    # Set a timeout of 10mins timeout for a single test
    SINGLE_TEST_TIMEOUT = CONTAINER_TIMEOUT_SECONDS
    test_futures = {
        tpe.submit(run_test_with_timeout, test, container_runtime, SINGLE_TEST_TIMEOUT): test
        for test in tests
    }
    completed_tests: int = 0
    retried_tests: int = 0
    total_tests: int = len(tests)
    while len(test_futures.keys()) > 0:
        finished_futures, active_futures = futures.wait(
            test_futures.keys(), timeout=None, return_when="FIRST_COMPLETED"
        )
        for f in finished_futures:
            completed_test = test_futures.pop(f)
            test_result = f.result()
            if test_result["exit_code"] != 0:
                if completed_test.attempts < args.retries:
                    retried_tests += 1
                    completed_test.attempts += 1
                    test_futures[
                        tpe.submit(
                            run_test_with_timeout,
                            completed_test,
                            container_runtime,
                            SINGLE_TEST_TIMEOUT,
                        )
                    ] = completed_test
                    continue
                report["failures"] += 1

            completed_tests += 1
            report["results"].append(test_result)

        logging.info(
            "Completed %s tests, retried %s tests, total %s tests, %s tests are in progress.",
            completed_tests,
            retried_tests,
            total_tests,
            len(test_futures),
        )

        # We are printing here to help diagnose hangs
        # This adds a bit of logging so we are only going to log running tests after a test completes
        for active_test in test_futures.values():
            logging.info("Test in progress: %s", active_test)

with open("report.json", "w") as fh:
    json.dump(report, fh)

if report["failures"] == 0:
    logging.info("All %s tests passed :)", len(report["results"]))
    sys.exit(0)
else:
    failed_tests = [
        test_result["test_file"]
        for test_result in report["results"]
        if test_result["exit_code"] != 0
    ]
    success_count = len(report["results"]) - len(failed_tests)
    logging.info("%s/%s tests passed", success_count, len(report["results"]))
    if len(failed_tests) > 0:
        logging.info("Failed tests:\n\t%s", "\n\t".join(failed_tests))
    sys.exit(1)
