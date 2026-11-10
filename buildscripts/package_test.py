import argparse
import dataclasses
import json
import logging
import os
import platform
import re
import sys
import time
import traceback
import uuid

from concurrent import futures
from pathlib import Path
from typing import Any, Dict, Generator, List, Optional, Set, Tuple
from urllib.parse import urlparse

import docker
import docker.errors
import requests

from docker.client import DockerClient
from docker.models.containers import Container
from docker.models.images import Image

from simple_report import Report, Result

from buildscripts.resmokelib.utils import evergreen_conn
from buildscripts.package_test_provenance import validate_package_build_provenance

root = logging.getLogger()
root.setLevel(logging.DEBUG)

handler = logging.StreamHandler(sys.stdout)
handler.setLevel(logging.DEBUG)
formatter = logging.Formatter('[%(asctime)s]%(levelname)s:%(message)s')
handler.setFormatter(formatter)
root.addHandler(handler)

# The Evergreen API serves artifact lists from a secondary node
# (DEVPROD-32223), so artifacts attached by a recently-finished task can be
# missing from the response due to replication lag. Retry the "Packages"
# artifact lookup with exponential backoff before giving up (BF-45409).
NUM_ARTIFACT_URL_RETRIES = 8
ARTIFACT_URL_RETRY_INITIAL_DELAY_SECS = 15
ARTIFACT_URL_RETRY_MAX_DELAY_SECS = 120


def download_packages_from_build(build_id: str, download_dir: Path) -> Path:
    """
    Download the packages artifact from the Evergreen API.

    This is needed because private artifacts require authenticated access.
    The Evergreen API client handles authentication and downloads the file
    to a local path that can be mounted into Docker containers.
    """
    logging.info("Fetching packages artifact from Evergreen API for build: %s", build_id)

    evg_api = evergreen_conn.get_evergreen_api()

    # The Evergreen API may serve a stale artifact list for the package task
    # due to secondary replication lag (DEVPROD-32223, BF-45409). Retry the
    # "Packages" artifact lookup, refetching the task each attempt.
    packages_url = None
    package_task = None
    for attempt in range(NUM_ARTIFACT_URL_RETRIES):
        tasks = evg_api.tasks_by_build(build_id)
        package_task = None
        for task in tasks:
            if task.display_name == "package":
                package_task = task
                break

        if package_task is None:
            raise RuntimeError(f"Could not find 'package' task in build {build_id}")
        if attempt == 0:
            logging.info("Found package task: %s", package_task.task_id)

        for artifact in package_task.artifacts:
            if artifact.name == "Packages":
                packages_url = artifact.url
                break

        if packages_url is not None:
            break

        if attempt + 1 >= NUM_ARTIFACT_URL_RETRIES:
            raise RuntimeError(
                f"Could not find 'Packages' artifact for package task {package_task.task_id}")
        delay = min(
            ARTIFACT_URL_RETRY_INITIAL_DELAY_SECS * (2**attempt),
            ARTIFACT_URL_RETRY_MAX_DELAY_SECS,
        )
        logging.warning(
            "Could not find 'Packages' artifact for package task %s on attempt %d of %d. "
            "This can happen when the Evergreen API's secondary node lags behind on "
            "recently attached artifacts; retrying in %ds.",
            package_task.task_id,
            attempt + 1,
            NUM_ARTIFACT_URL_RETRIES,
            delay,
        )
        time.sleep(delay)

    logging.info("Found Packages artifact URL: %s", packages_url)

    # Download the packages file
    download_dir.mkdir(parents=True, exist_ok=True)
    local_path = download_dir / "packages.tgz"

    logging.info("Downloading packages to: %s", local_path)
    response = requests.get(packages_url, stream=True, timeout=300)
    response.raise_for_status()

    with open(local_path, "wb") as file_handle:
        for chunk in response.iter_content(chunk_size=8192):
            file_handle.write(chunk)

    logging.info("Downloaded packages successfully: %s", local_path)
    return local_path


PACKAGE_MANAGER_COMMANDS = {
    "apt": {
        "update": "export DEBIAN_FRONTEND=noninteractive && apt-get update -y",
        "install": "export DEBIAN_FRONTEND=noninteractive && apt-get install -y {}",
    },
    "yum": {
        "update": "yum update -y",
        "install": "yum install -y {}",
    },
    "zypper": {
        "update": "zypper -n update",
        "install": "zypper -n install {}",
    },
}

RHEL7_PYTHON_IMAGE = ("registry.access.redhat.com/ubi7/python-38@"
                      "sha256:6d8cf22d54a80f6e1c9ef394ed155fe9fe12864aa3b5f25547c149bd87ff8a89")
RHEL7_PYTHON_COMMAND = "/opt/rh/rh-python38/root/usr/bin/python3"
RHEL7_DOCKER_CONFIG = (
    RHEL7_PYTHON_IMAGE,
    "yum",
    frozenset([
        "wget",
        "pkgconfig",
        "systemd",
        "procps",
        "file",
    ]),
    RHEL7_PYTHON_COMMAND,
)
RHEL7_OS_NAMES = frozenset(["rhel70", "rhel71", "rhel72"])

# Lookup table used when building and running containers
# os_name, Optional[(base_image, package_manager, frozenset(base_packages), python_command)]
OS_DOCKER_LOOKUP = {
    'amazon': None,
    'amzn64': None,
    'amazon2': ('amazonlinux:2', "yum",
                frozenset(["python", "python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
                "python3"),
    'amazon2023': ('amazonlinux:2023', "yum",
                   frozenset(
                       ["python", "python3", "wget", "pkgconfig", "systemd", "procps", "file"]),
                   "python3"),
    'debian10': ('debian:10-slim', "apt",
                 frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps",
                            "file"]), "python3"),
    'debian11': ('debian:11-slim', "apt",
                 frozenset([
                     "python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps",
                     "file"
                 ]), "python3"),
    'debian12': ('debian:12-slim', "apt",
                 frozenset([
                     "python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps",
                     "file"
                 ]), "python3"),
    'debian71': ('debian:7-slim', "apt",
                 frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps",
                            "file"]), "python3"),
    'debian81': ('debian:8-slim', "apt",
                 frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps",
                            "file"]), "python3"),
    'debian92': ('debian:9-slim', "apt",
                 frozenset(["python", "python3", "wget", "pkg-config", "systemd", "procps",
                            "file"]), "python3"),
    'linux_i686': None,
    'linux_x86_64': None,
    'macos': None,
    'osx': None,
    'osx-ssl': None,
    'rhel55': None,
    'rhel57': None,
    'rhel62': None,
    'rhel70': RHEL7_DOCKER_CONFIG,
    'rhel71': RHEL7_DOCKER_CONFIG,
    'rhel72': RHEL7_DOCKER_CONFIG,
    'rhel8': ('almalinux:8', "yum",
              frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]), "python3"),
    'rhel80': ('almalinux:8', "yum",
               frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]), "python3"),
    'rhel81': ('almalinux:8', "yum",
               frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]), "python3"),
    'rhel82': ('almalinux:8', "yum",
               frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]), "python3"),
    'rhel83': ('almalinux:8', "yum",
               frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]), "python3"),
    'rhel90': ('almalinux:9', "yum",
               frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]), "python3"),
    'rhel10': ('almalinux:10', "yum",
               frozenset(["python3", "wget", "pkgconfig", "systemd", "procps", "file"]), "python3"),
    'sunos5': None,
    'suse11': None,
    'suse12': None,
    'suse15': ('registry.suse.com/suse/sle15:15.5', "zypper",
               frozenset(["python3", "wget", "pkg-config", "systemd", "procps", "file"]),
               "python3"),
    # Has the same error as above
    'ubuntu1204': None,
    'ubuntu1404': None,
    'ubuntu1604': ('ubuntu:16.04', "apt",
                   frozenset([
                       "apt-utils", "python", "python3", "wget", "pkg-config", "systemd", "procps",
                       "file"
                   ]), "python3"),
    'ubuntu1804': ('ubuntu:18.04', "apt",
                   frozenset(
                       ["python", "python3", "wget", "pkg-config", "systemd", "procps", "file"]),
                   "python3"),
    'ubuntu2004': ('ubuntu:20.04', "apt",
                   frozenset([
                       "python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps",
                       "file"
                   ]), "python3"),
    'ubuntu2204': ('ubuntu:22.04', "apt",
                   frozenset([
                       "python3", "python-is-python3", "wget", "pkg-config", "systemd", "procps",
                       "file"
                   ]), "python3"),
    'windows': None,
    'windows_i686': None,
    'windows_x86_64': None,
    'windows_x86_64-2008plus': None,
    'windows_x86_64-2008plus-ssl': None,
    'windows_x86_64-2012plus': None,
}

# These versions are marked "current" but in fact are EOL
VERSIONS_TO_SKIP: Set[str] = set(['3.0.15', '3.2.22', '3.4.24', '3.6.23', '4.0.28'])
DISABLED_TESTS: Set[Tuple[str, str]] = set()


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
    base_packages: List[str] = dataclasses.field(default_factory=list)
    python_command: str = dataclasses.field(default="", repr=False)
    packages_urls: List[str] = dataclasses.field(default_factory=list)
    packages_paths: List[Path] = dataclasses.field(default_factory=list)
    attempts: int = dataclasses.field(default=0)
    release_binary_hashes: Optional[Dict[str, str]] = None

    def __post_init__(self) -> None:
        assert OS_DOCKER_LOOKUP[self.os_name] is not None

        self.base_image = OS_DOCKER_LOOKUP[self.os_name][0]
        self.package_manager = OS_DOCKER_LOOKUP[self.os_name][1]
        self.base_packages = list(OS_DOCKER_LOOKUP[self.os_name][2])
        self.python_command = OS_DOCKER_LOOKUP[self.os_name][3]

        self.update_command = PACKAGE_MANAGER_COMMANDS[self.package_manager]["update"]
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


def get_image(test: Test, client: DockerClient) -> Image:
    tries = 1
    while True:
        try:
            logging.info("Pulling base image for %s: %s, try %s", test.os_name, test.base_image,
                         tries)
            base_image = client.images.pull(test.base_image)
        except docker.errors.ImageNotFound as exc:
            if tries >= 5:
                logging.error("Base image %s not found after %s tries", test.base_image, tries)
                raise exc
        else:
            return base_image
        finally:
            tries += 1
            time.sleep(1)


def join_commands(commands: List[str], sep: str = ' && ') -> str:
    return sep.join(commands)


def build_python_setup_commands(python_command: str) -> List[str]:
    """Validate the interpreter before exposing it as /usr/bin/python3."""

    commands = [(f"if ! {python_command} --version; then "
                 f"echo 'Required Python interpreter {python_command} is unavailable' >&2; "
                 "exit 1; "
                 "fi")]
    if python_command != 'python3':
        commands.append(f"ln -s {python_command} /usr/bin/python3")
    return commands


def run_test(test: Test, client: DockerClient) -> Tuple[Test, Result]:
    result = Result(status="pass", test_file=test.name(), start=time.time(), log_raw="")

    log_name = f"logs/{test.name()}_{test.version}_{uuid.uuid4().hex}.log"
    test_docker_root = Path("/mnt/package_test").resolve()
    log_docker_path = Path.joinpath(test_docker_root, log_name)
    test_external_root = Path(__file__).parent.resolve()
    logging.debug(test_external_root)
    log_external_path = Path.joinpath(test_external_root, log_name)

    commands: List[str] = ["export PYTHONIOENCODING=UTF-8"]

    # Custom builds (see etc/evergreen_yml_components/custom_builds/README.md) may link
    # the produced packages against libraries installed on the host but not in the
    # stock container image (e.g. a system OpenSSL 3, mounted into the container
    # below). Register the library directories with the dynamic linker so the
    # installed binaries resolve them no matter how they are launched (the test starts
    # mongod via a systemctl emulator, which does not propagate this process's
    # environment). A no-op unless the variant sets the custom_ld_library_path
    # expansion.
    custom_ld_library_path = os.environ.get("custom_ld_library_path")
    if custom_ld_library_path:
        ld_dirs = " ".join(f"'{d}'" for d in custom_ld_library_path.split(":"))
        commands.append(
            f"printf '%s\\n' {ld_dirs} > /etc/ld.so.conf.d/zz-mongo-custom-build.conf && ldconfig")

    if test.os_name.startswith('rhel'):
        # RHEL distros need EPEL for Compass dependencies
        commands += [
            "yum -y install yum-utils epel-release",
            "yum-config-manager --enable epel",
        ]

    if test.os_name.startswith('debian11'):
        # Debian 11 (bullseye) reached end-of-life on 2026-08-31
        # (https://www.debian.org/News/2026/20260831) and its repositories are being
        # moved to archive.debian.org. The security repository is in a partially-pruned
        # state in the meantime: its release files still list packages whose .debs have
        # been removed from the pool (404 on install), and it has not yet been mirrored
        # to archive.debian.org. The container image ships no curl/wget, so probe
        # archive.debian.org with apt itself: point bullseye-security at
        # archive.debian.org, tolerate a failed update, and check whether the security
        # index was actually fetched. If archive.debian.org does not serve
        # bullseye-security yet, fall back to a pinned pre-EOL snapshot.debian.org
        # timestamp, which retains the complete security pool. Once the archive mirror
        # is populated, the snapshot fallback becomes dead code and the final
        # archive.debian.org layout matches the debian92/debian10 handling.
        commands += [
            "sed -i 's|deb.debian.org/debian-security|archive.debian.org/debian-security|g' /etc/apt/sources.list",
            "apt-get update -o Acquire::Check-Valid-Until=false || true",
            "if ! ls /var/lib/apt/lists/*archive.debian.org_debian-security_dists_bullseye-security* > /dev/null 2>&1; then "
            "sed -i 's|archive.debian.org/debian-security|snapshot.debian.org/archive/debian-security/20260831T033337Z|g' /etc/apt/sources.list; fi",
        ]
        test.update_command += " -o Acquire::Check-Valid-Until=false"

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

    commands.append(f"python3 /mnt/package_test/package_test_internal.py {log_docker_path} "
                    f"{' '.join(docker_packages_urls)}")
    logging.debug("Attempting to run the following docker commands:\n\t%s",
                  join_commands(commands, sep='\n\t'))

    image: Image | None = None
    container: Container | None = None
    try:
        image = get_image(test, client)
        # Mount the custom build's library prefix (e.g. a system OpenSSL 3) into the
        # container; the ld.so.conf.d command above makes the linker find it.
        # A no-op unless the variant sets the mongo_openssl_root expansion.
        volumes = [
            f'{test_external_root}:{test_docker_root}',
            '/etc/pki/entitlement/:/run/secrets/etc-pki-entitlement:ro',
            '/etc/pki/consumer/:/run/secrets/etc-pki-consumer:ro',
            '/etc/rhsm:/run/secrets/rhsm:ro',
            '/etc/yum.repos.d/redhat.repo:/run/secrets/redhat.repo:ro',
            '/etc/yum.repos.d/redhat-rhsm.repo:/run/secrets/redhat-rhsm.repo:ro',
        ]
        openssl_root = os.environ.get("mongo_openssl_root")
        if openssl_root:
            volumes.append(f"{openssl_root}:{openssl_root}:ro")
        container = client.containers.run(
            image,
            command=f"bash -c \"{join_commands(commands)}\"",
            auto_remove=True,
            detach=True,
            volumes=volumes,
            user="root",
            environment={"MONGO_RELEASE_BINARY_HASHES": json.dumps(test.release_binary_hashes)}
            if test.release_binary_hashes is not None else {},
        )
        for log in container.logs(stream=True):
            result["log_raw"] += log.decode('UTF-8')
            # This is pretty verbose, lets run this way for a while and we can delete this if it ends up being too much
            logging.debug(log.decode('UTF-8').strip())
        exit_code = container.wait()
        result["exit_code"] = exit_code['StatusCode']
    except docker.errors.APIError as exc:
        traceback.print_exception(type(exc), exc, exc.__traceback__)
        logging.error("Failed to start test")
        result["end"] = time.time()
        result['status'] = 'fail'
        result["exit_code"] = 1
        return test, result

    if exit_code['StatusCode'] == 0:
        try:
            with open(log_external_path, 'r') as log_raw:
                result["log_raw"] += log_raw.read()
        except OSError as oserror:
            logging.error("Failed to open %s with error %s", log_external_path, oserror)

    if exit_code['StatusCode'] != 0:
        logging.error("Failed test %s with exit code %s", test, exit_code)
        result['status'] = 'fail'
    result["end"] = time.time()
    return test, result


logging.info("Attempting to download current mongo releases json")
r = requests.get('https://downloads.mongodb.org/current.json')
current_releases = r.json()

logging.info("Attempting to download current mongo tools releases json")
r = requests.get('https://downloads.mongodb.org/tools/db/release.json')
current_tools_releases = r.json()

logging.info("Attempting to download current mongosh releases json")
r = requests.get('https://s3.amazonaws.com/info-mongodb-com/com-download-center/mongosh.json')
mongosh_releases = r.json()


def iterate_over_downloads() -> Generator[Dict[str, Any], None, None]:
    # TODO: TOOLS-3204 - we need to sub the arch alias until package
    # rchitectures are named consistently with the server packages
    for version in current_releases["versions"]:
        for download in version["downloads"]:
            if download["edition"] == "source":
                continue
            if version["version"] in VERSIONS_TO_SKIP:
                continue
            download["version"] = version["version"]
            yield download


def get_tools_package(arch_name: str, os_name: str) -> Optional[str]:
    # Tools packages are only published to the latest RHEL version supported on master, but
    # the tools binaries are cross compatible with other RHEL versions
    # (see https://jira.mongodb.org/browse/SERVER-92939)
    def rhel_major_version(name: str) -> Optional[str]:
        rhel_match = re.match(r"^rhel(\d+)", name)
        if not rhel_match:
            return None

        digits = rhel_match.group(1)
        if len(digits) >= 2 and digits[0] == "1":
            return digits[:2]
        return digits[0]

    def major_version_matches(download_name: str) -> bool:
        os_rhel_major = rhel_major_version(os_name)
        download_rhel_major = rhel_major_version(download_name)
        if os_rhel_major and download_rhel_major and os_rhel_major == download_rhel_major:
            return True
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
        arch_name = "x64"
    pkg_ext = "rpm"
    if "debian" in os_name or "ubuntu" in os_name:
        pkg_ext = "deb"
    for platform_type in mongosh_releases["versions"][0]["platform"]:
        if platform_type["os"] == pkg_ext and platform_type["arch"] == arch_name:
            return platform_type["download_link"]
    return None


def get_arch_aliases(arch_name: str) -> List[str]:
    if arch_name in ('amd64', 'x86_64'):
        return ['amd64', 'x86_64']
    if arch_name in ('ppc64le', 'ppc64el'):
        return ['ppc64le', 'ppc64el']
    return [arch_name]


def get_edition_alias(edition_name: str) -> str:
    if edition_name in ("base", "targeted"):
        return "org"
    return edition_name


arches: Set[str] = set()
oses: Set[str] = set()
editions: Set[str] = set()
versions: Set[str] = set()

for dl in iterate_over_downloads():
    editions.add(get_edition_alias(dl["edition"]))
    arches.add(dl["arch"])
    oses.add(dl["target"])
    versions.add(dl["version"])

parser = argparse.ArgumentParser(
    description=
    'Test packages on various hosts. This will spin up docker containers and test the installs.')
parser.add_argument("--arch", type=str, help="Arch of packages to test",
                    choices=["auto"] + list(arches), default="auto")
parser.add_argument("-r", "--retries", type=int, help="Number of times to retry failed tests",
                    default=3)
subparsers = parser.add_subparsers(dest="command")
release_test_parser = subparsers.add_parser("release")
release_test_parser.add_argument(
    "--os", type=str, help=
    "OS of docker image to run test(s) on. All means run all os tests on this arch. None means run no os test on this arch (except for one specified in extra-packages.",
    choices=["all"] + list(oses), default="all")
release_test_parser.add_argument("-e", "--edition", help="Server edition to run tests for",
                                 choices=["all"] + list(editions), default="all")
release_test_parser.add_argument("-v", "--server-version", type=str,
                                 help="Version of MongoDB to run tests for",
                                 choices=["all"] + list(versions), default="all")
branch_test_parser = subparsers.add_parser("branch")
branch_test_parser.add_argument(
    "-t", "--test", type=str, help=
    "Space-separated tuple of (test_os, package_archive_path). For example: ubuntu2004 https://s3.amazonaws.com/mciuploads/${project}/${build_variant}/${revision}/artifacts/${build_id}-packages.tgz.",
    action='append', nargs=2, default=[])
branch_test_parser.add_argument("-e", "--edition", type=str, help="Server edition being tested",
                                required=True)
branch_test_parser.add_argument("-v", "--server-version", type=str,
                                help="Server version being tested", required=True)
branch_test_parser.add_argument(
    "--evg-build-id",
    type=str,
    help="Evergreen build ID. If provided, the packages URL will be fetched "
    "from the Evergreen API (required for private artifacts).",
    default=None,
)
args = parser.parse_args()

arch: str = args.arch
if arch == "auto":
    arch = platform.machine()

tests: List[Test] = []
urls: List[str] = []

if args.command == "branch":
    # If evg-build-id is provided, download the packages locally using the Evergreen API
    # This is required for private artifacts which need authenticated access
    local_packages_path: Optional[Path] = None
    release_binary_hashes: Optional[Dict[str, str]] = None
    if args.evg_build_id:
        download_dir_inner = Path(__file__).parent / "downloaded_packages"
        release_binary_hashes = validate_package_build_provenance(
            evergreen_conn.get_evergreen_api(), args.evg_build_id, download_dir_inner,
            Path(__file__).resolve().parents[1] / "mongo-binaries.tgz")
        local_packages_path = download_packages_from_build(args.evg_build_id, download_dir_inner)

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
            logging.error("We have not seen this OS %s before, please add it to OS_DOCKER_LOOKUP",
                          test_os)
            sys.exit(1)

        if not OS_DOCKER_LOOKUP[test_os]:
            logging.info(
                "Skipping test on target because the OS has no associated container %s->???",
                test_os)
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

        tests.append(
            Test(os_name=test_os, edition=args.edition, version=args.server_version,
                 packages_urls=urls, release_binary_hashes=release_binary_hashes))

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
                dl['target'], dl['version'])
            continue

        if "packages" not in dl:
            logging.info(
                "Skipping test on target because there are no packages %s->??? on mongo version %s",
                dl['target'], dl['version'])
            continue

        if (dl["target"], dl["version"]) in DISABLED_TESTS:
            continue

        test_os: str = dl["target"]
        urls: List[str] = dl["packages"]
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
        match = re.match(r'(\w+-(\w+(?:-unstable)?))-[^-_]+((?:-|_).*)', package)
        if match:
            urls.insert(0, f"{repo_uri}/{match.group(1)}{match.group(3)}")
            # The actual "edition" may be an unstable package release, so we
            # need to capture that.
            package_type = match.group(0).split(".")[-1]
            edition = match.group(2)

            if version_major > 4:
                urls.append(f"{repo_uri}/{match.group(1)}-database{match.group(3)}")

            if version_major > 4 or (version_major == 4 and version_minor >= 3):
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

        if version_major > 4 or (version_major == 4 and version_minor >= 3):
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

        tests.append(
            Test(os_name=test_os, packages_urls=urls, edition=edition, version=server_version))

docker_client = docker.client.from_env()
docker_username = os.environ.get('docker_username')
docker_password = os.environ.get('docker_password')
if all((docker_username, docker_password)):
    logging.info("Logging into docker.io")
    login_response = docker_client.login(username=docker_username, password=docker_password)
    logging.debug("Login response: %s", login_response)
else:
    logging.warning("Skipping docker login")

report = Report(results=[], failures=0)
with futures.ThreadPoolExecutor() as tpe:
    test_futures = {tpe.submit(run_test, test, docker_client) for test in tests}
    completed_tests = 0  # pylint: disable=invalid-name
    while test_futures:
        finished_futures, test_futures = futures.wait(test_futures, timeout=None,
                                                      return_when="FIRST_COMPLETED")
        for f in finished_futures:
            completed_test, test_result = f.result()
            if test_result["exit_code"] != 0:
                if completed_test.attempts < args.retries:
                    completed_test.attempts += 1
                    test_futures.add(tpe.submit(run_test, completed_test, docker_client))
                    continue
                report["failures"] += 1

            completed_tests += 1
            report["results"].append(test_result)
            logging.info("Completed %s/%s tests", completed_tests, len(test_futures))

with open("report.json", "w") as fh:
    json.dump(report, fh)

if report["failures"] == 0:
    logging.info("All %s tests passed :)", len(report['results']))
    sys.exit(0)
else:
    failed_tests = [
        test_result["test_file"] for test_result in report["results"]
        if test_result["exit_code"] != 0
    ]
    success_count = len(report['results']) - len(failed_tests)
    logging.info("%s/%s tests passed", success_count, len(report['results']))
    if len(failed_tests) > 0:
        logging.info("Failed tests:\n\t%s", "\n\t".join(failed_tests))
    sys.exit(1)
