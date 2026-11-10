"""Prepare the pinned v4 GCC and target sysroot for SCons release builds.

The pins match SERVER-136176's v8.0 backport. No target executables run here.
"""

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import tempfile
import time
import urllib.request
from pathlib import Path
from typing import Any

TOOLCHAIN_REVISION = "1bce2cbf33a4c08af2e73c3b2084e282ca76f3f5"
PLATFORMS = {
    "rhel8": {
        "archive_distro":
            "rhel82",
        "sha256":
            "e822329b902378abfe78540ec733bb665abf0e215c1d4be4e9e84b09240d97ee",
        "image":
            "public.ecr.aws/w3i8j1a8/devprod-build@sha256:f6d34394547327b065901cc3b93aa67ffc8ae7fea6fcaf9a756ee5c9e3a5f4ca",
    },
    "rhel9": {
        "archive_distro":
            "rhel90",
        "sha256":
            "b695593c98bed9867ea3a449f50e8f617149467bf461ca82efd7957589cb925f",
        "image":
            "public.ecr.aws/w3i8j1a8/devprod-build@sha256:d54ecd172102f33c18bb3e208d5f9d0de05a43283a2633ed36b8eb6a535f5cb3",
    },
}


def select_platform_image(image: str, manifest: dict[str, Any]) -> str:
    """Pull a child manifest so host and target images never share a cache key."""
    for entry in manifest.get("manifests", []):
        if entry.get("platform",
                     {}).get("architecture") == "s390x" and entry["platform"].get("os") == "linux":
            return image.split("@")[0] + "@" + entry["digest"]
    raise ValueError(f"{image} has no linux/s390x manifest")


def normalize_sysroot(root: Path) -> None:
    """Anchor absolute symlinks inside the extracted target filesystem."""
    for directory, directories, files in os.walk(root, followlinks=False):
        Path(directory).chmod(Path(directory).stat().st_mode | 0o700)
        for name in directories + files:
            link = Path(directory) / name
            if not link.is_symlink():
                continue
            target = os.readlink(link)
            if target.startswith("/"):
                target_path = root / target.lstrip("/")
                link.unlink()
                link.symlink_to(os.path.relpath(target_path, link.parent))
    # Do this after rewriting every link, including links to absolute directories.
    for directory, directories, files in os.walk(root, followlinks=False):
        for name in directories + files:
            link = Path(directory) / name
            if link.is_symlink() and (not link.exists()
                                      or not link.resolve().is_relative_to(root.resolve())):
                link.unlink()


def prepare_gold_runtime(root: Path) -> None:
    gcc = root / "stow/gcc-v4/lib/gcc/s390x-mongodb-linux/11.3.0"
    script = gcc / "libgcc_s.so"
    script.write_text(script.read_text().replace("=/usr/lib64/libgcc_s.so.1", "libgcc_s.so.1"))
    runtime = root / "sysroot/usr/lib64/libgcc_s.so.1"
    if not runtime.is_file():
        raise ValueError("Target sysroot is missing libgcc_s.so.1")
    link = gcc / "libgcc_s.so.1"
    link.unlink(missing_ok=True)
    link.symlink_to(os.path.relpath(runtime, gcc))


def scons_variables(root: Path, host_path: str) -> dict[str, Any]:
    """Use only target headers/libraries while leaving Python on the host."""
    toolchain = root / "stow/gcc-v4"
    bindir = toolchain / "bin"
    gcc = toolchain / "lib/gcc/s390x-mongodb-linux/11.3.0"
    target = toolchain / "s390x-mongodb-linux"
    sysroot = root / "sysroot"
    cxx = target / "include/c++/11.3.0"
    # The archive also contains native ARM64 binutils. GCC's subprocess search
    # must find the target assembler before the unprefixed native tools.
    bindirs = [target / "bin", gcc, toolchain / "libexec/gcc/s390x-mongodb-linux/11.3.0"]
    includes = [gcc / "include", gcc / "include-fixed", sysroot / "usr/include"]
    libraries = [gcc, target / "lib64", sysroot / "usr/lib64", sysroot / "lib64"]
    variables: dict[str, Any] = {
        "ENV": {"PATH": os.pathsep.join([str(target / "bin"),
                                         str(bindir), host_path])},
        "CCFLAGS": [f"--sysroot={sysroot}", "-nostdinc"] + [f"-B{path}/" for path in bindirs],
        "CFLAGS": [f"-isystem{path}" for path in includes],
        "CXXFLAGS": ["-nostdinc++"] + [
            f"-isystem{path}"
            for path in [cxx, cxx / "s390x-mongodb-linux", cxx / "backward"] + includes
        ],
        "LINKFLAGS": [f"--sysroot={sysroot}", f"-B{bindir}/"] +
                     [f"-Wl,-rpath-link,{path}" for path in libraries],
        "LIBPATH": [str(path) for path in libraries],
        "LINKFLAGS_COMPILER_EXEC_PREFIX":
            str(bindir),
        "DWARF_VERSION":
            5,
        "DWP":
            str(bindir / "dwp"),
    }
    for variable, tool in {
            "CC": "gcc", "CXX": "g++", "AR": "ar", "AS": "as", "RANLIB": "ranlib", "NM": "nm",
            "OBJCOPY": "objcopy", "OBJDUMP": "objdump", "READELF": "readelf"
    }.items():
        variables[variable] = str(bindir / f"s390x-mongodb-linux-{tool}")
    return variables


def download_toolchain(root: Path, config: dict[str, str]) -> None:
    url = f"https://s3.amazonaws.com/boxes.10gen.com/build/toolchain/bazel_v4_toolchain-{config['archive_distro']}-arm64-{TOOLCHAIN_REVISION}.tar.gz"
    archive = root / "toolchain.tar.gz"
    digest = hashlib.sha256()
    print(f"Downloading {url}", flush=True)
    with urllib.request.urlopen(url, timeout=120) as response, archive.open("wb") as output:
        while chunk := response.read(1024 * 1024):
            digest.update(chunk)
            output.write(chunk)
    if digest.hexdigest() != config["sha256"]:
        raise ValueError(f"SHA-256 mismatch for {url}")
    # Toolchain archives include absolute stow symlinks for the native toolchain.
    # Extract only the self-contained GCC cross installation we actually use.
    # GNU tar is already required for sysroot extraction. Python 3.10.4 in the
    # v4 toolchain does not support tarfile's extraction filters.
    subprocess.run(["tar", "xf", str(archive), "-C", str(root), "stow/gcc-v4"], check=True)
    archive.unlink()


def checked_output(command: list[str]) -> str:
    """Retry registry operations, which occasionally return rate-limit errors."""
    for attempt in range(5):
        try:
            return subprocess.check_output(command, text=True)
        except subprocess.CalledProcessError:
            if attempt == 4:
                raise
            time.sleep(5)
    raise AssertionError("unreachable")


def extract_sysroot(root: Path, image: str) -> None:
    runtime = shutil.which("docker") or shutil.which("podman")
    if not runtime:
        raise ValueError("Install docker or podman to extract the required s390x sysroot")
    print(f"Pulling target sysroot {image}", flush=True)
    if Path(runtime).name == "podman":
        # RHEL 8.2 release hosts have Podman 1.9, which lacks manifest inspect
        # and --platform. Newer Podman versions renamed --override-arch to
        # --arch. Select the supported flag, then use the returned image ID
        # so a cached ARM64 image cannot be selected instead.
        pull_help = subprocess.check_output([runtime, "pull", "--help"], text=True)
        arch_flag = "--arch" if "--arch " in pull_help else "--override-arch"
        image = checked_output([runtime, "pull", arch_flag, "s390x", image]).strip()
        create = [runtime, "create", image, "/bin/true"]
    else:
        manifest = json.loads(checked_output([runtime, "manifest", "inspect", image]))
        image = select_platform_image(image, manifest)
        checked_output([runtime, "pull", "--platform", "linux/s390x", image])
        create = [runtime, "create", "--platform", "linux/s390x", image, "/bin/true"]
    container = subprocess.check_output(create, text=True).strip()
    try:
        archive = root / "rootfs.tar"
        subprocess.run([runtime, "export", "--output", str(archive), container], check=True)
        sysroot = root / "sysroot"
        sysroot.mkdir()
        # GNU tar preserves absolute symlink text, which normalize_sysroot rewrites.
        subprocess.run([
            "tar", "xf",
            str(archive), "-C",
            str(sysroot), "usr/include", "usr/lib", "usr/lib64", "lib", "lib64"
        ], check=True)
        normalize_sysroot(sysroot)
        if not (sysroot / "usr/include/stdio.h").is_file():
            raise ValueError("Target sysroot is missing C headers")
        archive.unlink()
    finally:
        subprocess.run([runtime, "rm", "-f", container], check=True)


def setup(distro: str, root: Path) -> None:
    if platform.system() != "Linux" or platform.machine() not in ("aarch64", "arm64"):
        raise ValueError("s390x cross compilation requires a Linux ARM64 host")
    config = PLATFORMS[distro]
    os_release = platform.freedesktop_os_release()
    if os_release.get("ID") != "rhel" or os_release.get(
            "VERSION_ID", "").split(".")[0] != distro.removeprefix("rhel"):
        raise ValueError(f"{distro} s390x release builds require a matching RHEL ARM64 host")
    pin = json.dumps(config, sort_keys=True)
    marker = root / ".ready"
    if marker.is_file() and marker.read_text() == pin:
        return
    if root.exists():
        raise ValueError(
            f"Incomplete or outdated cross toolchain at {root}; choose a new toolchain directory")
    root.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="s390x-cross-", dir=root.parent) as temporary:
        staging = Path(temporary)
        download_toolchain(staging, config)
        extract_sysroot(staging, config["image"])
        prepare_gold_runtime(staging)
        for tool in ("s390x-mongodb-linux-gcc", "s390x-mongodb-linux-g++", "ld.gold",
                     "s390x-mongodb-linux-objcopy"):
            if not (staging / "stow/gcc-v4/bin" / tool).is_file():
                raise ValueError(f"Cross toolchain is missing {tool}")
        (staging / ".ready").write_text(pin)
        staging.rename(root)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--distro", choices=PLATFORMS, required=True)
    parser.add_argument("--root", type=Path, required=True)
    args = parser.parse_args()
    setup(args.distro, args.root.resolve())
