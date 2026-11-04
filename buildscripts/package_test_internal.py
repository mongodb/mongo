# This script needs to be compatible with odler versions of python since it runs on older versions of OSs when testing packaging
# For example ubuntu 1604 uses python3.5

import hashlib
import json
import logging
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import time
import traceback
from logging.handlers import WatchedFileHandler
from typing import Dict, List, Optional, Tuple, Union

try:
    import grp
except ImportError:
    grp = None

try:
    import pwd
except ImportError:
    pwd = None

root = logging.getLogger()
root.setLevel(logging.DEBUG)

DOCKER_SYSTEMCTL_REPO = "https://raw.githubusercontent.com/gdraheim/docker-systemctl-replacement"
SYSTEMCTL_URL = (
    DOCKER_SYSTEMCTL_REPO + "/eb2a963a7d8413119b432bcb6151af6076b65f84/files/docker/systemctl3.py"
)
JOURNALCTL_URL = (
    DOCKER_SYSTEMCTL_REPO + "/eb2a963a7d8413119b432bcb6151af6076b65f84/files/docker/journalctl3.py"
)

TestArgs = Dict[str, Union[str, int, List[str]]]
test_args = {}  # type: TestArgs

SERVER_PACKAGE_RE = re.compile(r"^mongodb-(?:org|enterprise)(?:-unstable)?(?:-server)?$")
CRYPT_V1_PACKAGE_RE = re.compile(r"^mongodb-enterprise(?:-unstable)?-crypt-v1$")
_LOGGING_CONFIGURED = False


def validate_installed_release_binaries(
    expected_hashes: Dict[str, str], binary_dir: pathlib.Path = pathlib.Path("/usr/bin")
) -> None:
    """Require each host-selected installed binary to match the validated release archive."""
    if not expected_hashes:
        raise ValueError("Installed package provenance must contain at least one binary hash")
    for name, expected_hash in expected_hashes.items():
        binary_path = binary_dir / name
        if not binary_path.exists():
            # Match custom provenance names using the host's case-insensitive selection rules.
            matching_binaries = [
                path
                for path in binary_dir.iterdir()
                if path.name.lower() == name.lower() and path.is_file()
            ]
            if len(matching_binaries) > 1:
                raise ValueError("Ambiguous installed release binary name: {}".format(name))
            if matching_binaries:
                binary_path = matching_binaries[0]
        digest = hashlib.sha256()
        with binary_path.open("rb") as binary:
            for chunk in iter(lambda: binary.read(1024 * 1024), b""):
                digest.update(chunk)
        actual_hash = digest.hexdigest()
        if actual_hash != expected_hash:
            raise ValueError(
                "Installed release binary hash mismatch for {}: {} != {}".format(
                    name, actual_hash, expected_hash
                )
            )
    logging.info(
        "Installed binaries match the validated release binary provenance: %s",
        ", ".join(sorted(expected_hashes)),
    )


def configure_logging(log_path: str) -> None:
    global _LOGGING_CONFIGURED

    if _LOGGING_CONFIGURED:
        return

    stdout_handler = logging.StreamHandler(sys.stdout)
    stdout_handler.setLevel(logging.DEBUG)
    file_handler = WatchedFileHandler(log_path, mode="w", encoding="utf8")
    file_handler.setLevel(logging.DEBUG)
    formatter = logging.Formatter("[%(asctime)s]%(levelname)s:%(message)s")
    stdout_handler.setFormatter(formatter)
    file_handler.setFormatter(formatter)
    root.addHandler(stdout_handler)
    root.addHandler(file_handler)
    _LOGGING_CONFIGURED = True


def is_server_package(package_name: str) -> bool:
    return SERVER_PACKAGE_RE.match(package_name) is not None


def is_crypt_v1_package(package_name: str) -> bool:
    return CRYPT_V1_PACKAGE_RE.match(package_name) is not None


def get_package_kind(package_names: List[str]) -> str:
    if any(is_server_package(package_name) for package_name in package_names):
        return "server"

    if any(is_crypt_v1_package(package_name) for package_name in package_names):
        return "crypt_v1"

    raise RuntimeError("Unsupported package set: {}".format(", ".join(package_names)))


def get_required_files(test_args: TestArgs) -> List[pathlib.Path]:
    if test_args["package_kind"] == "server":
        return [
            pathlib.Path("/etc/mongod.conf"),
            pathlib.Path("/usr/bin/mongod"),
            pathlib.Path("/var/log/mongodb/mongod.log"),
            pathlib.Path(test_args["systemd_units_dir"]) / "mongod.service",
        ]

    if test_args["package_kind"] == "crypt_v1":
        return [
            pathlib.Path("/usr/include/mongo_crypt/v1/mongo_crypt/mongo_crypt.h"),
            pathlib.Path(test_args["lib_dir"]) / "mongo_crypt_v1.so",
        ]

    raise RuntimeError("Unknown package kind: {}".format(test_args["package_kind"]))


def get_required_dirs(test_args: TestArgs) -> List[pathlib.Path]:
    if test_args["package_kind"] != "server":
        return []

    required_dirs = [
        pathlib.Path("/run/mongodb"),
        pathlib.Path("/var/run/mongodb"),
        pathlib.Path(test_args["mongo_work_dir"]),
    ]  # type: List[pathlib.Path]

    if test_args["package_manager"] in ("yum", "zypper"):
        # Only RPM-based distros create the home directory. Debian/Ubuntu
        # distros use a non-existent directory in /home
        required_dirs.append(pathlib.Path(test_args["mongo_home_dir"]))

    return required_dirs


def get_leftover_files(test_args: TestArgs) -> List[pathlib.Path]:
    if test_args["package_kind"] == "server":
        return [
            pathlib.Path("/usr/bin/mongod"),
            pathlib.Path(test_args["systemd_units_dir"]) / "mongod.service",
        ]

    if test_args["package_kind"] == "crypt_v1":
        return [
            pathlib.Path("/usr/include/mongo_crypt/v1/mongo_crypt/mongo_crypt.h"),
            pathlib.Path(test_args["lib_dir"]) / "mongo_crypt_v1.so",
        ]

    raise RuntimeError("Unknown package kind: {}".format(test_args["package_kind"]))


def run_and_log(cmd: str, end_on_error: bool = True) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, shell=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    logging.debug(cmd)
    logging.debug(proc.stdout.decode("UTF-8").strip())
    if end_on_error and proc.returncode != 0:
        logging.error("Command %s failed, failing test\n", cmd)
        raise RuntimeError("Command failed")
    return proc


def download_extract_package(package: str) -> List[str]:
    # Handle local files (file:// protocol) - these are pre-downloaded by package_test.py
    # when using --evg-build-id for private artifacts
    if package.startswith("file://"):
        local_path = package[7:]  # Remove "file://" prefix
        logging.info("Using local file: %s", local_path)
        downloaded_file = os.path.basename(local_path)
        # Copy the file to the current directory if it's not already here
        if local_path != downloaded_file and local_path != os.path.join(".", downloaded_file):
            shutil.copy(local_path, downloaded_file)
    else:
        # Use wget here because using urllib we get errors like the following
        # https://stackoverflow.com/questions/27835619/urllib-and-ssl-certificate-verify-failed-error
        run_and_log('wget -q "{}"'.format(package))
        downloaded_file = package.split("/")[-1]

    if not downloaded_file.endswith(".tgz"):
        return [downloaded_file]

    extracted_paths = []  # type: List[str]
    with tarfile.open(downloaded_file) as tf:
        for member in tf.getmembers():
            if member.name.endswith(".deb") or member.name.endswith(".rpm"):
                extracted_paths.append(member.name)
        tf.extractall()

    return extracted_paths


def download_extract_all_packages(package_urls: List[str]) -> List[str]:
    all_packages = []  # type: List[str]
    for package_url in package_urls:
        if package_url:
            package_names = download_extract_package(package_url)
            all_packages.extend(["./" + package_name for package_name in package_names])
    return all_packages


def run_apt_test(packages: List[str]):
    logging.info("Detected apt running test.")
    run_and_log("DEBIAN_FRONTEND=noninteractive apt-get install -y {}".format(" ".join(packages)))


def run_yum_test(packages: List[str]):
    logging.info("Detected yum running test.")
    run_and_log("yum install -y {}".format(" ".join(packages)))


def run_zypper_test(packages: List[str]):
    logging.info("Detected zypper running test.")
    run_and_log("zypper -n --no-gpg-checks install {}".format(" ".join(packages)))


def run_mongo_query(
    shell: str, query: str, should_fail: bool = False, tries: int = 60, interval: float = 1.0
) -> Optional[subprocess.CompletedProcess]:
    assert tries >= 1

    exec_result = None  # type: Union[subprocess.CompletedProcess[bytes], None]
    current_try = 1

    command = "{} --eval '{}'".format(shell, query)

    # Keep trying the query until we either get a successful return code or we
    # run out of tries.
    while current_try <= tries:
        try:
            logging.debug("Sending query: %s - try %s", query, current_try)
            exec_result = run_and_log(command, end_on_error=False)
        except (IOError, OSError) as exc:
            logging.error("Command execution failed: %s", command)
            traceback.print_exception(type(exc), exc, exc.__traceback__)
            raise
        else:
            if (not should_fail and exec_result.returncode == 0) or (
                should_fail and exec_result.returncode != 0
            ):
                return exec_result

            logging.error(
                "Command failed with output: %s", exec_result.stdout.decode("UTF-8").rstrip()
            )

            current_try += 1

            if current_try < tries:
                time.sleep(interval)

    raise RuntimeError("Query retries exceeded, failing test.")


def parse_os_release(path: str) -> Dict[str, str]:
    result = {}  # type: Dict[str, str]
    with open(path, "r", encoding="utf-8") as os_release:
        for line in os_release:
            try:
                key, value = line.rstrip().split("=", 1)
            except ValueError:
                continue
            value = value.strip('"')
            result[key] = value
    return result


def get_os_release() -> Tuple[str, int, int]:
    if os.path.exists("/etc/os-release"):
        release_info = parse_os_release("/etc/os-release")
    elif os.path.exists("/usr/lib/os-release"):
        release_info = parse_os_release("/etc/os-release")
    else:
        logging.error("SYSFAIL: Could not find os-release file")
        sys.exit(2)

    os_name = release_info["ID"]
    os_version = release_info["VERSION_ID"]

    try:
        os_version_major, os_version_minor = (int(text) for text in os_version.split("."))
    except ValueError:
        os_version_major = int(os_version)
        os_version_minor = 0

    return os_name, os_version_major, os_version_minor


def parse_ulimits(pid: int) -> Dict[str, Tuple[int, int, Optional[str]]]:
    ulimit_line_re = re.compile(
        r"(?P<name>.*?)\s{2,}(?P<soft>\S+)\s+(?P<hard>\S+)(?:\s+(?P<units>\S+))?", re.MULTILINE
    )

    result = {}  # type: Dict[str, Tuple[int, int, Optional[str]]]
    with open("/proc/{}/limits".format(pid), "r", encoding="utf-8") as ulimits_file:
        next(ulimits_file)
        for line in ulimits_file:
            limits = ulimit_line_re.match(line)
            if limits is None:
                continue
            try:
                soft_limit = int(limits.group("soft"))
            except ValueError:
                # unlimited
                soft_limit = -1
            try:
                hard_limit = int(limits.group("hard"))
            except ValueError:
                # unlimited
                hard_limit = -1

            result[limits.group("name")] = (soft_limit, hard_limit, limits.group("units"))

    return result


def get_package_library_dir(package_manager: str) -> str:
    """Return the library install directory used by the package manager."""
    if package_manager in ("yum", "zypper"):
        return run_and_log("rpm --eval '%{_libdir}'").stdout.decode("utf-8").strip()
    return "/usr/lib"


def get_test_args(package_manager: str, package_files: List[str]) -> TestArgs:
    # Set up data for later tests
    test_args = {}  # type: TestArgs

    test_args["package_manager"] = package_manager
    test_args["package_files"] = package_files
    test_args["lib_dir"] = get_package_library_dir(package_manager)

    os_name, os_version_major, os_version_minor = get_os_release()
    test_args["os_name"] = os_name
    test_args["os_version_major"] = os_version_major
    test_args["os_version_minor"] = os_version_minor

    test_args["systemd_units_dir"] = (
        run_and_log("pkg-config systemd --variable=systemdsystemunitdir")
        .stdout.decode("utf-8")
        .strip()
    )
    test_args["systemd_presets_dir"] = (
        run_and_log("pkg-config systemd --variable=systemdsystempresetdir")
        .stdout.decode("utf-8")
        .strip()
    )

    if package_manager in ("yum", "zypper"):
        test_args["mongo_username"] = "mongod"
        test_args["mongo_groupname"] = "mongod"
        test_args["mongo_home_dir"] = "/var/lib/mongo"
        test_args["mongo_work_dir"] = "/var/lib/mongo"
        test_args["mongo_user_shell"] = "/bin/false"
    else:
        test_args["mongo_username"] = "mongodb"
        test_args["mongo_groupname"] = "mongodb"
        test_args["mongo_home_dir"] = "/home/mongodb"
        test_args["mongo_work_dir"] = "/var/lib/mongodb"

        if (os_name == "debian" and os_version_major >= 10) or (
            os_name == "ubuntu" and os_version_major >= 18
        ):
            test_args["mongo_user_shell"] = "/usr/sbin/nologin"
        else:
            test_args["mongo_user_shell"] = "/bin/false"

    test_args["arch"] = platform.machine()

    deb_output_re = re.compile(r"(?<=Package: ).*$", re.MULTILINE)

    def get_package_name(package_file: str) -> str:
        if package_manager in ("yum", "zypper"):
            result = run_and_log(
                "rpm --nosignature -qp --queryformat '%{{NAME}}' {0}".format(package_file)
            )
            return result.stdout.decode("utf-8").strip()
        else:
            result = run_and_log("dpkg -I {}".format(package_file))
            match = deb_output_re.search(result.stdout.decode("utf-8"))
            if match is not None:
                return match.group(0)
            return ""

    package_names = []  # type: List[str]
    for package in package_files:
        package_names.append(get_package_name(package))
    test_args["package_names"] = package_names
    test_args["package_kind"] = get_package_kind(package_names)

    if pathlib.Path("/usr/bin/systemd").exists():
        test_args["systemd_path"] = "/usr/bin"
    else:
        test_args["systemd_path"] = "/bin"

    if not pathlib.Path("/usr/bin/mongosh").exists():
        test_args["mongo_shell"] = "/usr/bin/mongo"
    else:
        test_args["mongo_shell"] = "/usr/bin/mongosh"

    return test_args


def setup(test_args: TestArgs):
    logging.info("Setting up test environment.")

    # Ensure systemd doesn't try to start anything automatically so we can do
    # it in our tests
    run_and_log("mkdir -p /run/systemd/system")
    run_and_log("mkdir -p {}".format(test_args["systemd_presets_dir"]))
    run_and_log("echo 'disable *' > {}/00-test.preset".format(test_args["systemd_presets_dir"]))


def install_fake_systemd(test_args: TestArgs):
    # TODO SERVER-70426: Remove this when we have a fake systemd package
    # that does all of it for us.
    # Ensure that mongod doesn't start automatically so we can do it as a test.
    logging.info("Installing systemd emulator script.")

    # Install a systemd emulator script so we can test services the way they are
    # actually installed on user systems.
    run_and_log("wget -P /usr/local/bin " + SYSTEMCTL_URL)
    run_and_log("wget -P /usr/local/bin " + JOURNALCTL_URL)
    run_and_log("chmod +x /usr/local/bin/systemctl3.py /usr/local/bin/journalctl3.py")

    # Overwrite the installed systemd with the emulator script and set up
    # the required symlinks so it all works correctly.
    run_and_log("ln -sf /usr/local/bin/systemctl3.py /usr/bin/systemd")
    run_and_log("ln -sf /usr/local/bin/systemctl3.py /usr/bin/systemctl")
    run_and_log("ln -sf /usr/local/bin/journalctl3.py /usr/bin/journalctl")
    run_and_log("ln -sf /usr/local/bin/systemctl3.py /bin/systemd")
    run_and_log("ln -sf /usr/local/bin/systemctl3.py /bin/systemctl")
    run_and_log("ln -sf /usr/local/bin/journalctl3.py /bin/journalctl")

    # Do some workarounds for problems in older Ubuntu policykit-1 packages
    # that cause package installation failures.
    run_and_log("sed -iE '/--runtime/{s/# //;n;s/# //}' /usr/local/bin/systemctl3.py")
    run_and_log("touch {}/polkitd.service".format(test_args["systemd_units_dir"]))


def test_start():
    logging.info("Starting mongod.")

    run_and_log("systemctl enable mongod.service")
    run_and_log("systemctl start mongod.service")

    run_mongo_query(test_args["mongo_shell"], "db.smoke.insertOne({answer: 42})")
    run_and_log("systemctl is-active mongod.service")


def test_install_is_complete(test_args: TestArgs):
    logging.info("Checking that the installation is complete.")

    required_files = get_required_files(test_args)
    required_dirs = get_required_dirs(test_args)

    for path in required_files:
        if not (path.exists() and path.is_file()):
            raise RuntimeError("Required file missing: {}".format(path))

    for path in required_dirs:
        if not (path.exists() and path.is_dir()):
            raise RuntimeError("Required directory missing: {}".format(path))

    if test_args["package_kind"] != "server":
        return

    grp_module = grp
    pwd_module = pwd
    if pwd_module is None or grp_module is None:
        raise RuntimeError("POSIX account lookup modules are unavailable on this platform")

    try:
        user_info = pwd_module.getpwnam(test_args["mongo_username"])
    except KeyError:
        raise RuntimeError("Required user missing: {}".format(test_args["mongo_username"]))

    try:
        grp_module.getgrnam(test_args["mongo_groupname"])
    except KeyError:
        raise RuntimeError("Required group missing: {}".format(test_args["mongo_username"]))

    # All of the supplemental groups (the .deb pattern)
    mongo_user_groups = [
        g.gr_name for g in grp_module.getgrall() if test_args["mongo_username"] in g.gr_mem
    ]

    # The user's primary group (the .rpm pattern)
    mongo_user_groups.append(grp_module.getgrgid(user_info.pw_gid).gr_name)

    if test_args["mongo_groupname"] not in mongo_user_groups:
        raise RuntimeError(
            "Required group `{}' is not in configured groups: {}".format(
                test_args["mongo_groupname"], mongo_user_groups
            )
        )

    if test_args["package_manager"] in ("yum", "zypper"):
        # Only RPM-based distros create the home directory. Debian/Ubuntu
        # distros use a non-existent directory in /home
        if user_info.pw_dir != test_args["mongo_home_dir"]:
            raise RuntimeError(
                "Configured home directory `{}' does not match required path `{}'".format(
                    user_info.pw_dir, test_args["mongo_home_dir"]
                )
            )

    if user_info.pw_shell != test_args["mongo_user_shell"]:
        raise RuntimeError(
            "Configured user shell `{}' does not match required path `{}'".format(
                user_info.pw_shell, test_args["mongo_user_shell"]
            )
        )


def test_ulimits_correct():
    logging.info("Checking that mongod process limits are correct.")

    exec_result = run_and_log("pgrep '^mongod$'")
    mongod_pid = int(exec_result.stdout.decode("utf-8").strip())

    ulimits = parse_ulimits(mongod_pid)

    if ulimits["Max file size"][0] != -1:
        raise RuntimeError("RLMIT_FSIZE != unlimited: {}".format(ulimits["Max file size"]))

    if ulimits["Max cpu time"][0] != -1:
        raise RuntimeError("RLMIT_CPU != unlimited: {}".format(ulimits["Max cpu time"]))

    if ulimits["Max address space"][0] != -1:
        raise RuntimeError("RLMIT_AS != unlimited: {}".format(ulimits["Max address space"]))

    if ulimits["Max open files"][0] != -1 and ulimits["Max open files"][0] < 64000:
        raise RuntimeError("RLMIT_NOFILE < 64000: {}".format(ulimits["Max open files"]))

    if ulimits["Max resident set"][0] != -1:
        raise RuntimeError("RLMIT_RSS != unlimited: {}".format(ulimits["Max resident set"]))

    if ulimits["Max processes"][0] != -1 and ulimits["Max processes"][0] < 64000:
        raise RuntimeError("RLMIT_NPROC < 64000: {}".format(ulimits["Max processes"]))


def test_restart():
    logging.info("Restarting mongod.")

    run_and_log("systemctl restart mongod.service")

    logging.debug("Waiting up to 60 seconds for mongod to restart...")
    run_mongo_query(test_args["mongo_shell"], "db.smoke.insertOne({answer: 42})")

    run_and_log("systemctl is-active mongod.service")


def test_stop():
    logging.info("Stopping mongod.")

    run_and_log("systemctl stop mongod.service")

    logging.debug("Waiting up to 60 seconds for mongod to finish shutting down...")
    run_mongo_query(test_args["mongo_shell"], "db.smoke.insertOne({answer: 42})", should_fail=True)

    run_and_log("systemctl is-active mongod.service", end_on_error=False)


def test_install_compass(test_args: TestArgs):
    if test_args["arch"] != "x86_64" or test_args["os_name"] not in ["ubuntu", "almalinux"]:
        logging.info(
            "Not installing compass on unsupported platform, see the docs: https://www.mongodb.com/docs/compass/current/install/"
        )
        return

    logging.info("Installing Compass.")

    cmd = []  # type: List[str]
    if test_args["package_manager"] == "apt":
        cmd += ["DEBIAN_FRONTEND=noninteractive"]
    cmd += ["install_compass"]

    run_and_log(" ".join(cmd))


def test_uninstall(test_args: TestArgs):
    logging.info("Uninstalling packages:\n\t%s", "\n\t".join(test_args["package_names"]))

    command = ""  # type: str
    if test_args["package_manager"] == "apt":
        command = "apt-get remove -y {}"
    elif test_args["package_manager"] == "yum":
        command = "yum remove -y {}"
    elif test_args["package_manager"] == "zypper":
        command = "zypper -n remove {}"
    else:
        raise RuntimeError(
            "Don't know how to uninstall with package manager: {}".format(
                test_args["package_manager"]
            )
        )

    run_and_log(command.format(" ".join(test_args["package_names"])))


def test_uninstall_is_complete(test_args: TestArgs):
    logging.info("Checking that the uninstallation is complete.")

    leftover_files = get_leftover_files(test_args)

    for path in leftover_files:
        if path.exists():
            raise RuntimeError("Failed to uninstall cleanly, found: {}".format(path))


def parse_package_test_arguments(package_args: List[str]) -> Tuple[List[str], str]:
    """Parse package URLs and the optional expected package kind after the log path."""

    package_kind = "server"
    if "--package-kind" in package_args:
        kind_index = package_args.index("--package-kind")
        if kind_index + 1 >= len(package_args):
            raise ValueError("Missing value for --package-kind (expected one of: server, crypt_v1)")
        package_kind = package_args[kind_index + 1]
        if package_kind not in ("server", "crypt_v1"):
            raise ValueError("Unsupported package kind: {}".format(package_kind))
        package_args = package_args[:kind_index] + package_args[kind_index + 2 :]
    return package_args, package_kind


def main() -> int:
    global test_args

    if len(sys.argv) < 3:
        print(
            "Usage: {} <log-path> [--package-kind <server|crypt_v1>] "
            "<package-url> [package-url ...]".format(sys.argv[0])
        )
        return 1

    configure_logging(sys.argv[1])
    try:
        package_urls, expected_package_kind = parse_package_test_arguments(sys.argv[2:])
    except ValueError as exc:
        logging.error(str(exc))
        return 1

    if len(package_urls) == 0:
        logging.error("No packages to test... Failing test")
        return 1

    package_files = download_extract_all_packages(package_urls)

    package_manager = ""  # type: str
    apt_proc = run_and_log("apt --help", end_on_error=False)
    yum_proc = run_and_log("yum --help", end_on_error=False)
    zypper_proc = run_and_log("zypper -n --help", end_on_error=False)
    # zypper
    if apt_proc.returncode == 0:
        run_apt_test(packages=package_files)
        package_manager = "apt"
    elif yum_proc.returncode == 0:
        run_yum_test(packages=package_files)
        package_manager = "yum"
    elif zypper_proc.returncode == 0:
        run_zypper_test(packages=package_files)
        package_manager = "zypper"
    else:
        logging.error("Found no supported package manager...Failing Test\n")
        return 1

    if "MONGO_RELEASE_BINARY_HASHES" in os.environ:
        expected_hashes = json.loads(os.environ["MONGO_RELEASE_BINARY_HASHES"])
        if expected_package_kind == "crypt_v1":
            validate_installed_release_binaries(
                expected_hashes, pathlib.Path(get_package_library_dir(package_manager))
            )
        else:
            validate_installed_release_binaries(expected_hashes)

    test_args = get_test_args(package_manager, package_files)
    logging.info("Test Args:\n%s", json.dumps(test_args, sort_keys=True, indent=4))
    logging.info("Detected package kind: %s", test_args["package_kind"])
    if test_args["package_kind"] != expected_package_kind:
        logging.error(
            "Expected %s packages, but detected %s packages",
            expected_package_kind,
            test_args["package_kind"],
        )
        return 1

    if test_args["package_kind"] == "server":
        setup(test_args)
        install_fake_systemd(test_args)
        test_start()

    test_install_is_complete(test_args)

    if test_args["package_kind"] == "server":
        test_ulimits_correct()
        test_restart()
        test_stop()
        test_install_compass(test_args)

    test_uninstall(test_args)
    test_uninstall_is_complete(test_args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
