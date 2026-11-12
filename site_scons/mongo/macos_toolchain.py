"""Provision the pinned LLVM toolchain used by native macOS SCons builds."""

import hashlib
import json
import os
import platform
import posixpath
import re
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request
from pathlib import Path, PurePosixPath
from typing import Any, Callable, Dict, Optional, Tuple

LLVM_ARCHIVES = {
    "arm64": (
        "https://mdb-build-public.s3.us-east-1.amazonaws.com/toolchains/llvm-12.0.1-macos-arm64.tar.xz",
        "a9edb2135677c899811a290f7020cb3565ec485bce2cb721f84710b848e9a472",
        "llvm-12.0.1-macos-arm64",
    ),
    "x86_64": (
        "https://mdb-build-public.s3.us-east-1.amazonaws.com/toolchains/llvm-12.0.1-macos-x86_64.tar.xz",
        "0dbc51d507d97822cbfdbf1b614f33594b2d96496fbf973555d8f709ed8fd7cb",
        "llvm-12.0.1-macos-x86_64",
    ),
}
LLD_ARCHIVES = {
    "arm64": (
        "https://mdb-build-public.s3.us-east-1.amazonaws.com/toolchains/llvm-19.1.7-macos-arm64.tar.xz",
        "5cf56b2f90c5ec48196c653e9abb0589c894c86166caa5d7553cad040ee83f70",
        "llvm-19.1.7-macos-arm64",
    ),
    "x86_64": (
        "https://mdb-build-public.s3.us-east-1.amazonaws.com/toolchains/llvm-19.1.7-macos-x86_64.tar.xz",
        "77f8d6727c045342fe0b2381900c5b09cf644de1c273b483173612266fbe655e",
        "llvm-19.1.7-macos-x86_64",
    ),
}
_HOST_ARCHES = {"arm64": "arm64", "aarch64": "arm64", "x86_64": "x86_64", "amd64": "x86_64"}


def _download(url: str, destination: Path) -> None:
    with urllib.request.urlopen(url, timeout=120) as response, destination.open("wb") as output:
        shutil.copyfileobj(response, output)


def _extract(archive: Path, destination: Path, prefix: str) -> None:
    with tarfile.open(archive, "r:xz") as source:
        # macOS tar can include AppleDouble metadata alongside the LLVM tree.
        members = [
            member for member in source.getmembers()
            if not any(part.startswith("._") for part in PurePosixPath(member.name).parts)
        ]
        symlinks = {str(PurePosixPath(member.name)) for member in members if member.issym()}
        for member in members:
            path = PurePosixPath(member.name)
            if not (member.isfile() or member.isdir() or member.issym() or member.islnk()):
                raise RuntimeError("Unexpected entry in LLVM archive: " + member.name)
            if (path.is_absolute() or ".." in path.parts or not path.parts
                    or path.parts[0] != prefix
                    or any(str(parent) in symlinks for parent in path.parents)):
                raise RuntimeError("Unexpected path in LLVM archive: " + member.name)
            if member.issym() or member.islnk():
                target = member.linkname
                if member.issym():
                    target = posixpath.join(str(path.parent), target)
                target = PurePosixPath(posixpath.normpath(target))
                if target.is_absolute() or not target.parts or target.parts[0] != prefix:
                    raise RuntimeError("Unexpected link in LLVM archive: " + member.name)
        # Validation also covers Python versions predating tarfile's data filter.
        if hasattr(tarfile, "data_filter"):
            source.extractall(destination, members=members, filter="data")
        else:
            source.extractall(destination, members=members)


def _validate_binaries(llvm: Path, lld: Path) -> None:
    for binary in [llvm / "bin/clang", llvm / "bin/clang++", lld / "bin/ld64.lld"]:
        if not binary.is_file() or not os.access(binary, os.X_OK):
            raise RuntimeError("Missing executable in macOS LLVM toolchain: " + str(binary))


def _validate_installation(root: Path) -> None:
    _validate_binaries(root, root)
    for directory in [root / "include/c++/v1", root / "lib/clang/12.0.1/include"]:
        if not directory.is_dir():
            raise RuntimeError("Missing headers in macOS LLVM toolchain: " + str(directory))
    binary = root / "bin/ld64.lld.darwinnew"
    if not binary.is_file() or not os.access(binary, os.X_OK):
        raise RuntimeError("Missing executable in macOS LLVM toolchain: " + str(binary))
    for runtime in ["libclang_rt.osx.a", "libclang_rt.profile_osx.a"]:
        library = root / "lib/clang/12.0.1/lib/darwin" / runtime
        if not library.is_file():
            raise RuntimeError("Missing runtime in macOS LLVM toolchain: " + str(library))


def _validate_lld(root: Path) -> None:
    for name in ["lld", "ld64.lld", "ld64.lld.darwinnew"]:
        binary = root / "bin" / name
        if not binary.is_file() or not os.access(binary, os.X_OK):
            raise RuntimeError("Missing executable in macOS LLD toolchain: " + str(binary))


def _ensure_archive(arch: str, archives: Dict[str, Tuple[str, str, str]],
                    validate: Callable[[Path], None], cache_dir: Path, label: str,
                    prepare: Optional[Callable[[Path], None]] = None) -> Path:
    """Install a complete, checksum-verified compiler or linker archive."""
    import fcntl

    url, digest, prefix = archives[arch]
    cache_dir = Path(cache_dir)
    cache_dir.mkdir(parents=True, exist_ok=True)
    root = cache_dir / (prefix + "-" + digest[:12])
    with (cache_dir / ".install.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if root.is_symlink():
            raise RuntimeError("Unexpected symlink in LLVM cache: " + str(root))
        try:
            if (root / ".archive-sha256").read_text() == digest:
                validate(root)
                return root
        except (OSError, RuntimeError):
            pass

        print("Downloading " + label + " for macOS " + arch)
        # Download, verify, and extract before exposing the installation to another build.
        with tempfile.TemporaryDirectory(prefix="download-", dir=cache_dir) as temporary:
            staging = Path(temporary)
            archive = staging / "llvm.tar.xz"
            _download(url, archive)
            checksum = hashlib.sha256()
            with archive.open("rb") as downloaded:
                for block in iter(lambda: downloaded.read(1024 * 1024), b""):
                    checksum.update(block)
            if checksum.hexdigest() != digest:
                raise RuntimeError("SHA-256 mismatch for macOS LLVM archive: " + url)
            _extract(archive, staging, prefix)
            installation = staging / prefix
            if prepare:
                prepare(installation)
            validate(installation)
            (installation / ".archive-sha256").write_text(digest)
            if root.exists():
                shutil.rmtree(root)
            installation.rename(root)
        return root


def ensure_llvm(arch: str, cache_dir: Path = Path("build/llvm-macos")) -> Path:
    """Return the pinned Clang 12.0.1 installation for the host architecture."""
    return _ensure_archive(arch, LLVM_ARCHIVES, _validate_installation, cache_dir, "LLVM 12.0.1")


def _prepare_lld(root: Path) -> None:
    # Clang 12 uses this name for modern Mach-O arguments. LLD 19 recognizes
    # ld64.lld, so create the compatibility wrapper alongside the installed linker.
    wrapper = root / "bin/ld64.lld.darwinnew"
    wrapper.write_text('#!/bin/sh\nexec "$(dirname "$0")/ld64.lld" "$@"\n')
    wrapper.chmod(0o755)


def ensure_lld(arch: str, cache_dir: Path = Path("build/llvm-macos")) -> Path:
    """Reuse the pinned LLVM 19.1.7 archive for its native Mach-O linker."""
    return _ensure_archive(arch, LLD_ARCHIVES, _validate_lld, cache_dir, "LLD 19.1.7", _prepare_lld)


def get_toolchain() -> Tuple[Path, Path]:
    """Resolve LLVM_PATH/LLD_PATH overrides or install the pinned host toolchain."""
    arch = _HOST_ARCHES.get(platform.machine().lower())
    llvm_path = os.environ.get("LLVM_PATH")
    if llvm_path:
        llvm = Path(llvm_path)
    else:
        if not arch:
            raise RuntimeError(
                "No macOS LLVM archive for this host; set LLVM_PATH to a local LLVM installation")
        llvm = ensure_llvm(arch)
    lld_path = os.environ.get("LLD_PATH")
    if lld_path:
        lld = Path(lld_path)
    elif arch:
        lld = ensure_lld(arch)
    else:
        raise RuntimeError(
            "No macOS LLD archive for this host; set LLD_PATH to a local LLD installation")
    _validate_binaries(llvm, lld)
    return llvm, lld


def sdk_math_overlay(sdk: Path, cache_dir: Path = Path("build/llvm-macos")) -> Optional[Path]:
    """Guard SDK half-precision declarations when the compiler lacks that type."""
    import fcntl

    header = sdk / "usr/include/math.h"
    if not header.is_file():
        return None
    contents = header.read_text()
    # SDK 15 exposes these declarations unconditionally. Clang 12 supports
    # _Float16 on ARM, but not Intel. Keep the real types when supported and
    # leave every other SDK declaration intact, including its include order.
    guarded = re.sub(
        r"(?m)^(extern _Float16 __[a-z]+f16\(_Float16(?:, _Float16)*\) "
        r"__API_AVAILABLE\([^\n]+\);)$", r"#ifdef __FLT16_MANT_DIG__\n\1\n#endif", contents)
    if guarded == contents:
        return None
    digest = hashlib.sha256((str(header.absolute()) + guarded).encode()).hexdigest()
    cache_dir.mkdir(parents=True, exist_ok=True)
    root = cache_dir / ("sdk-math-" + digest[:16])
    with (cache_dir / ".install.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        root.mkdir(exist_ok=True)
        overlay = root / "overlay.json"
        mapping = json.dumps({
            "version":
                0,
            "use-external-names":
                False,
            "roots": [{
                "type": "file", "name": str(header.absolute()), "external-contents": str(
                    (root / "math.h").absolute())
            }],
        })
        # Publish each file atomically; another SCons process may be compiling
        # through a previously installed overlay while this cache is repaired.
        for name, text in [("math.h", guarded), ("overlay.json", mapping)]:
            destination = root / name
            if destination.is_file() and destination.read_text() == text:
                continue
            with tempfile.TemporaryDirectory(dir=root) as temporary:
                staged = Path(temporary) / name
                staged.write_text(text)
                staged.replace(destination)
    return overlay


def configure_toolchain(target_arch: str) -> Dict[str, Any]:
    """Configure LLVM while using Xcode's SDK and Apple-specific utilities."""
    from SCons.Subst import Literal

    class CompilerPath(Literal):
        # SCons also passes compiler paths directly to subprocess and os.path.
        def __fspath__(self) -> str:
            return str(self)

    targets = {"x86_64": ("10.14", "darwin18.0.0"), "arm64": ("11.0", "darwin20.0.0")}
    minimum, target = targets[target_arch]
    llvm, lld = get_toolchain()

    def xcrun(*args: str) -> str:
        return subprocess.check_output(["xcrun", "--sdk", "macosx"] + list(args)).decode().strip()

    sdk = xcrun("--show-sdk-path")
    target_flags = ["-mmacosx-version-min=" + minimum, "--target=" + target, "-arch", target_arch]
    compatibility_header = os.path.relpath(Path(__file__).with_name("macos_llvm_compat.h"))
    compile_flags = [
        "-no-canonical-prefixes", "-isysroot",
        Literal(sdk), "-include",
        Literal(compatibility_header)
    ] + target_flags
    if target_arch == "x86_64":
        overlay = sdk_math_overlay(Path(sdk))
        if overlay:
            compile_flags += ["-ivfsoverlay", Literal(str(overlay))]
    linker_flavor = "lld.darwinnew" if (lld / "bin/ld64.lld.darwinnew").is_file() else "lld"
    # Clang 12 loses the linker flavor with --ld-path. The installed darwinnew
    # wrapper selects its new Mach-O arguments and dispatches to LLD 19.
    # Remove empty code sections before LLD builds compact-unwind info. Otherwise
    # a zero encoding can shadow the following function's real unwind entry and
    # prevent exceptions from reaching catch handlers (LLVM issue #216154).
    linker_flags = [Literal("-B" + str(lld / "bin")), "-Wl,-dead_strip"]
    # Keep downloaded compiler paths relative to the checkout. Canonicalizing them
    # would reintroduce absolute builtin-header dependencies into cached compilations.
    return {
        "CC":
            CompilerPath(str(llvm / "bin/clang")),
        "CXX":
            CompilerPath(str(llvm / "bin/clang++")),
        "CCFLAGS":
            compile_flags,
        "CXXFLAGS": ["-stdlib=libc++"],
        "ASFLAGS":
            compile_flags,
        "LINKFLAGS":
            ["-no-canonical-prefixes", "-stdlib=libc++",
             Literal("-Wl,-syslibroot," + sdk)] + linker_flags + target_flags,
        "MACOS_LLVM_LINKER":
            linker_flavor,
        "DSYMUTIL":
            xcrun("-f", "dsymutil"),
        "STRIP":
            xcrun("-f", "strip"),
        "TAPI":
            xcrun("-f", "tapi"),
    }
