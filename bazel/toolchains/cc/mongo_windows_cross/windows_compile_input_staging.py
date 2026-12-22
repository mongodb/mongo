"""Stage declared Windows cross-build inputs on the WSL filesystem.

Windows packs inputs once per build. Each action gets a private Linux execroot
backed by the shared input cache and returns only its declared outputs.
"""

from __future__ import annotations

import hashlib
import itertools
import json
import ntpath
import os
import pathlib
import posixpath
import re
import shlex
import shutil
import sqlite3
import stat
import subprocess
import sys
import tarfile
import time
from collections.abc import Callable, Iterable, Iterator, Mapping, Sequence
from contextlib import closing
from typing import NamedTuple

_CACHE_ROOT = pathlib.Path("/tmp/mongo-windows-compile-inputs")
_PACK = "inputs.pack"
_MANIFEST = "inputs.json"
_BAZEL_MANIFEST = ".bazel-persistent-container-inputs.json"
_OUTPUTS = "outputs.tar"
_KEY = re.compile(r"[0-9a-f]{64}")
_DRIVE = re.compile(r"[A-Za-z]:[\\/]")
_WINDOWS_TOOLCHAIN_REPO = (
    "+setup_mongo_windows_cross_toolchain_extension+mongo_windows_cross_toolchain_files"
)
_WASI_SDK_REPO = "+setup_wasi_deps+wasi_sdk"
_SHARED_TOOLCHAIN_REPOS = (
    _WINDOWS_TOOLCHAIN_REPO,
    _WASI_SDK_REPO,
    "+setup_mongo_python_toolchains+py_host",
    "+setup_mongo_python_toolchains+py_linux_x86_64",
)
_WASI_JOINED_PATH_OPTION = re.compile(
    r"^-(?:include-pch|cxx-isystem|isystem|iquote|idirafter|isysroot|iprefix"
    r"|imacros|include|MF|[BILFo])(?=.)"
)
_IDL_SCRIPT = "buildscripts/idl/idlc.py"
_JOINED_PATH_OPTION = re.compile(
    r"^(?:/(?:external:I|imsvc|FI|Fo|Fd|Fa|Fe|Fi|Fp|Tc|Tp|I)"
    r"|-(?:idirafter|imsvc|iprefix|isysroot|isystem|iquote|iwithprefixbefore|iwithprefix|[ILF]))(?=.)"
)
_SEPARATE_PATH_OPTIONS = frozenset(
    (
        "-I",
        "/I",
        "-L",
        "-F",
        "-idirafter",
        "-internal-isystem",
        "-internal-externc-isystem",
        "-imsvc",
        "/imsvc",
        "-iprefix",
        "-isysroot",
        "-isystem",
        "-iquote",
        "-iwithprefixbefore",
        "-iwithprefix",
        "-include",
        "/FI",
        "-ivfsoverlay",
        "-resource-dir",
        "-MF",
        "-include-pch",
        "-fmodule-map-file",
        "-o",
        "/Fo",
    )
)
_DEBUG_PATH_OPTIONS = (
    "-fdebug-compilation-dir=",
    "-fdebug-prefix-map=",
    "-ffile-prefix-map=",
    "-fmacro-prefix-map=",
    "-object-file-name=",
)
_ENVIRONMENT_PATHS = (
    "INCLUDE",
    "CPATH",
    "C_INCLUDE_PATH",
    "CPLUS_INCLUDE_PATH",
    "OBJC_INCLUDE_PATH",
    "SDKROOT",
)
# Clang's clang-cl driver uses Windows response-file quoting on Linux too.
_RESPONSE_ARGUMENT = re.compile(r'(?:[^\s"]|"(?:[^"]|"")*")+')
# The Windows host validates the names before the container reads the pack.
_WINDOWS_RESERVED = getattr(ntpath, "isreserved", lambda _: False)


class UnsupportedSandbox(ValueError):
    """The mounted sandbox is needed to run this action as written."""


class BazelManifest(NamedTuple):
    inputs: dict[str, pathlib.Path | None]
    mnemonic: str
    output_files: frozenset[str]
    output_directories: frozenset[str]


class CompilePaths(NamedTuple):
    explicit_debug_cwd: bool
    object_file: pathlib.PurePosixPath | None
    driver_prefix: str = "/clang:"

    def debug_flags(self, original_cwd: pathlib.PurePosixPath) -> list[str]:
        flags = []
        if not self.explicit_debug_cwd:
            flags.append(f"{self.driver_prefix}-fdebug-compilation-dir={original_cwd}")
        if self.object_file is not None:
            # CodeView stores the absolute object path separately from the
            # compilation directory, even when GRecordCommandLine is off.
            flags.extend(["-Xclang", f"-object-file-name={original_cwd / self.object_file}"])
        return flags


class _InputFile(NamedTuple):
    key: str
    source: pathlib.Path
    size: int
    mtime_ns: int
    mode: int


class _PackedFile(NamedTuple):
    key: str
    offset: int
    size: int
    mtime_ns: int
    mode: int


def _relative(name: str) -> pathlib.PurePosixPath:
    # Do not let paths in the protocol escape, including NTFS streams and
    # Windows aliases for names ending in a dot or space.
    if any(
        not part
        or part in {".", ".."}
        or part.endswith((".", " "))
        or any(c in part for c in '<>:"\\|?*\0')
        or _WINDOWS_RESERVED(part)
        for part in name.split("/")
    ):
        raise ValueError(f"invalid relative action path: {name!r}")
    return pathlib.PurePosixPath(name)


def _inside_execroot(path: str) -> bool:
    if _DRIVE.search(path):
        return False
    path = posixpath.normpath(path.replace("\\", "/"))
    return not path.startswith(("/", "../")) and path != ".."


def _path_argument_supported(argument: str, *, path_operand: bool = False) -> bool:
    if path_operand:
        return _inside_execroot(argument)
    if argument.startswith(("/D", "-D", *_DEBUG_PATH_OPTIONS)):
        return True  # Paths used only as strings do not need to exist.
    if _DRIVE.search(argument):
        return False
    if argument.startswith(("-working-directory", "--rsp-quoting", "--config", "-X", "-Wp,")):
        return False
    # Absolute Linux paths can also be attached to an option, for example
    # /I/mnt/z/include, -isystem/mnt/z/include, or -ivfsoverlay=/mnt/z/overlay.
    path_flag = _JOINED_PATH_OPTION.match(argument)
    if path_flag:
        argument = argument[path_flag.end() :]
    elif argument.startswith("/") and argument.count("/") == 1:
        return True  # A plain clang-cl switch such as /c.
    return _inside_execroot(re.split("[=:]", argument, maxsplit=1)[-1])


def _compiler_argument_groups(arguments: Iterable[str]) -> tuple[list[str], list[str], list[str]]:
    # clang-cl forwards /clang: arguments to the driver as a separate stream. The
    # driver strips -Xclang from each cc1 argument before passing that stream on.
    driver, clang, frontend = [], [], []
    for argument in arguments:
        if argument.startswith("/clang:"):
            clang.append(argument.removeprefix("/clang:"))
        else:
            driver.append(argument)

    def without_frontend(values: list[str]) -> list[str]:
        remaining = []
        tokens = iter(values)
        for value in tokens:
            if value == "-Xclang":
                operand = next(tokens, None)
                if not operand:
                    raise UnsupportedSandbox("missing -Xclang argument")
                frontend.append(operand)
            else:
                remaining.append(value)
        return remaining

    return without_frontend(driver), without_frontend(clang), frontend


def _check_compiler_environment(environment: Mapping[str, str]) -> None:
    for key in _ENVIRONMENT_PATHS:
        value = environment.get(key, "")
        if _DRIVE.search(value) or not all(
            _inside_execroot(path) for path in re.split("[;:]", value)
        ):
            raise UnsupportedSandbox(f"{key} contains an include path outside the execroot")
    if any(environment.get(key) for key in ("CL", "_CL_", "CCC_OVERRIDE_OPTIONS")):
        raise UnsupportedSandbox("the compiler environment injects additional arguments")


def _windows_response_words(data: str) -> list[str]:
    return [token.replace('"', "") for token in _RESPONSE_ARGUMENT.findall(data)]


def _response_arguments(
    args: Sequence[str],
    inputs: Mapping[str, pathlib.Path | None],
    tokenize: Callable[[str], Sequence[str]],
    seen: frozenset[str] = frozenset(),
    *,
    encoding: str | None = None,
) -> Iterator[str]:
    for argument in args:
        if not argument.startswith("@"):
            yield argument
            continue
        # Read only response files which Bazel placed in the sandbox.
        try:
            name = _relative(argument[1:].replace("\\", "/")).as_posix()
            if name in seen or len(seen) >= 16:
                raise ValueError("recursive response file")
            source = inputs[name]
            if source is None:
                raise ValueError("empty response file input")
            data = source.read_bytes()
            detected = "utf-16" if data.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
            tokens = tokenize(data.decode(encoding or detected))
        except (KeyError, ValueError, FileNotFoundError) as exc:
            raise UnsupportedSandbox(f"unsupported response file {argument!r}") from exc
        yield from _response_arguments(tokens, inputs, tokenize, seen | {name}, encoding=encoding)


def _check_arguments(
    inputs: Mapping[str, pathlib.Path | None],
    tool: str,
    args: Sequence[str],
    environment: Mapping[str, str],
) -> CompilePaths:
    """Reject out-of-tree arguments and identify paths stored in debug info."""
    if inputs.get(tool) is None:
        raise UnsupportedSandbox("the compiler is not an execroot-relative declared input")
    _check_compiler_environment(environment)

    explicit_debug_cwd = False
    explicit_object_file = False
    debug_info = False
    object_file: pathlib.PurePosixPath | None = None
    driver, clang, frontend = _compiler_argument_groups(
        _response_arguments(args, inputs, _windows_response_words)
    )
    for values, cc1 in ((driver, False), (clang, False), (frontend, True)):
        path_option = ""
        for flag in values:
            if (
                cc1
                and not path_option
                and not (
                    flag in _SEPARATE_PATH_OPTIONS
                    or flag.startswith(_DEBUG_PATH_OPTIONS)
                    or _JOINED_PATH_OPTION.match(flag)
                )
            ):
                raise UnsupportedSandbox(f"unsupported -Xclang argument {flag!r}")
            if not _path_argument_supported(flag, path_operand=bool(path_option)):
                raise UnsupportedSandbox(f"unsupported compiler argument {flag!r}")
            if path_option == "/Fo" or (
                not path_option and flag.startswith("/Fo") and flag != "/Fo"
            ):
                name = flag if path_option else flag[3:]
                name = name.replace("\\", "/")
                if name.endswith("/"):
                    raise UnsupportedSandbox("the compiler specifies an object directory")
                try:
                    object_file = _relative(posixpath.normpath(name))
                except ValueError as exc:
                    raise UnsupportedSandbox(f"unsupported object filename: {name!r}") from exc
            if path_option:
                path_option = ""
                continue
            path_option = flag if flag in _SEPARATE_PATH_OPTIONS else ""
            explicit_debug_cwd |= flag.startswith("-fdebug-compilation-dir=")
            explicit_object_file |= flag.startswith("-object-file-name=")
            debug_info |= flag in {"/Z7", "/Zi", "/ZI", "-g", "-gcodeview"}
        if path_option:
            raise UnsupportedSandbox(f"missing compiler argument for {path_option!r}")
    if debug_info and object_file is None and not explicit_object_file:
        raise UnsupportedSandbox("debug compile does not specify an object filename")
    return CompilePaths(explicit_debug_cwd, None if explicit_object_file else object_file)


def _file_key(path: pathlib.Path, info: os.stat_result, mode: int) -> str:
    # Identical bytes in two different files must not share an inode (#pragma
    # once), and aliases of the same file must. The index lives for one Bazel
    # invocation, whose input files are expected to be stable.
    identity = (info.st_dev, info.st_ino) if info.st_ino else os.path.normcase(path.resolve())
    return hashlib.sha256(
        repr((identity, info.st_size, info.st_mtime_ns, info.st_ctime_ns, mode)).encode("utf-8")
    ).hexdigest()


def _unique_paths(names: Iterable[str]) -> frozenset[str]:
    paths = [_relative(name).as_posix() for name in names]
    if len({name.casefold() for name in paths}) != len(paths):
        raise ValueError("duplicate path in action manifest")
    return frozenset(paths)


def read_bazel_manifest(cwd: pathlib.Path) -> BazelManifest | None:
    """Read the manifest next to execroot/, outside the action's inputs."""
    try:
        raw = (cwd.parent.parent / _BAZEL_MANIFEST).read_text(encoding="utf-8")
    except FileNotFoundError:
        return None
    manifest = json.loads(raw)
    if (
        not isinstance(manifest, dict)
        or manifest.get("version") != 2
        or not isinstance(manifest.get("mnemonic"), str)
        or not isinstance(manifest.get("files"), dict)
    ):
        raise ValueError("invalid Bazel action manifest")

    files: dict[str, pathlib.Path | None] = {}
    _unique_paths(manifest["files"])
    for name, value in manifest["files"].items():
        if value is None:
            files[name] = None
        elif isinstance(value, str) and pathlib.Path(value).is_absolute():
            files[name] = pathlib.Path(value)
        else:
            raise ValueError(f"action input source is not absolute: {value!r}")

    def output_paths(key: str) -> frozenset[str]:
        values = manifest.get(key)
        if not isinstance(values, list) or not all(isinstance(name, str) for name in values):
            raise ValueError(f"invalid declared {key} in Bazel action manifest")
        return _unique_paths(values)

    return BazelManifest(
        files,
        manifest["mnemonic"],
        output_paths("output_files"),
        output_paths("output_directories"),
    )


def link_bazel_inputs(cwd: pathlib.Path, files: Mapping[str, pathlib.Path | None]) -> None:
    """Restore the mounted sandbox for actions that cannot use a Linux execroot."""
    for name, source in files.items():
        path = cwd / _relative(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        if source is None:
            path.touch(exist_ok=False)
        else:
            path.symlink_to(source, target_is_directory=source.is_dir())


def _parent_directories(paths: Iterable[str]) -> list[str]:
    directories = set()
    for name in paths:
        parent = name.rpartition("/")[0]
        while parent and parent not in directories:
            directories.add(parent)
            parent = parent.rpartition("/")[0]
    return sorted(directories, key=lambda name: (name.count("/"), name))


def _describe_input(name: str, path: pathlib.Path) -> _InputFile:
    try:
        # DirEntry.stat on Windows does not supply file identity.
        info = path.stat()
    except FileNotFoundError as exc:
        raise UnsupportedSandbox(f"unresolved input: {name}") from exc
    if stat.S_ISDIR(info.st_mode):
        # An opaque directory link may denote a tree input. Do not recurse.
        raise UnsupportedSandbox(f"directory input is a link: {name}")
    if not stat.S_ISREG(info.st_mode):
        raise UnsupportedSandbox(f"input is not a regular file: {name}")
    # Windows reports execute bits only for recognized suffixes, but DrvFS
    # also exposes the ELF compiler and its companion tools as executable.
    mode = 0o555 if os.name == "nt" or info.st_mode & stat.S_IXUSR else 0o444
    return _InputFile(_file_key(path, info, mode), path, info.st_size, info.st_mtime_ns, mode)


def _shared_toolchain_input(name: str) -> bool:
    parts = name.split("/", 2)
    return len(parts) == 3 and parts[0] == "external" and parts[1].endswith(_SHARED_TOOLCHAIN_REPOS)


def _known_toolchain(
    index: sqlite3.Connection, declared: Mapping[str, pathlib.Path]
) -> dict[str, _PackedFile]:
    # Match only files that Bazel actually populated in this sandbox. Within
    # one invocation, a path in the generated toolchain repository denotes
    # the same artifact in each action. Reuse its observed identity/timestamp
    # without following thousands of links on the Windows host every time.
    known = {}
    for group in itertools.batched(declared, 500):
        params = ",".join("?" for _ in group)
        known.update(
            (name, _PackedFile(*record))
            for name, *record in index.execute(
                f"SELECT * FROM toolchain WHERE name IN ({params})", group
            )
        )
    return known


def _offsets(index: sqlite3.Connection, keys: Sequence[str]) -> dict[str, int]:
    offsets: dict[str, int] = {}
    for group in itertools.batched(keys, 500):
        params = ",".join("?" for _ in group)
        offsets.update(
            index.execute(f"SELECT key, offset FROM offsets WHERE key IN ({params})", group)
        )
    return offsets


def _append_inputs(
    index: sqlite3.Connection,
    pack_root: pathlib.Path,
    inputs: Mapping[str, _InputFile],
    offsets: dict[str, int],
) -> None:
    with (pack_root / _PACK).open("ab") as pack:
        for entry in inputs.values():
            if entry.key in offsets:
                continue
            offset = pack.tell()
            with entry.source.open("rb") as source:
                shutil.copyfileobj(source, pack, length=256 * 1024)
            if pack.tell() - offset != entry.size or entry.key != _file_key(
                entry.source, entry.source.stat(), entry.mode
            ):
                raise OSError(f"compile input changed while packing: {entry.source}")
            offsets[entry.key] = offset
            index.execute("INSERT INTO offsets VALUES (?, ?)", (entry.key, offset))


def _pack_inputs(
    pack_root: pathlib.Path, files: Mapping[str, pathlib.Path]
) -> dict[str, _PackedFile]:
    """Write each new input once, even when many compiles start concurrently."""
    toolchain = {name: path for name, path in files.items() if _shared_toolchain_input(name)}
    inputs = {
        name: _describe_input(name, path) for name, path in files.items() if name not in toolchain
    }
    pack_root.mkdir(parents=True, exist_ok=True)
    with closing(sqlite3.connect(pack_root / "offsets.sqlite", timeout=120)) as index:
        index.execute("CREATE TABLE IF NOT EXISTS offsets (key TEXT PRIMARY KEY, offset INTEGER)")
        index.execute(
            "CREATE TABLE IF NOT EXISTS toolchain "
            "(name TEXT PRIMARY KEY, key TEXT, offset INTEGER, size INTEGER, mtime INTEGER, mode INTEGER)"
        )
        known = _known_toolchain(index, toolchain) if toolchain else {}
        keys = list({entry.key for entry in inputs.values()})
        offsets = _offsets(index, keys)
        if len(offsets) != len(keys) or len(known) != len(toolchain):
            with index:
                # Only one runner snapshots a cold SDK. No Linux process
                # takes this lock, and rows are published after appending.
                index.execute("BEGIN IMMEDIATE")
                if len(known) != len(toolchain):
                    known = _known_toolchain(index, toolchain)
                added = {
                    name: _describe_input(name, path)
                    for name, path in toolchain.items()
                    if name not in known
                }
                inputs.update(added)
                missing_keys = {entry.key for entry in inputs.values()} - offsets.keys()
                offsets.update(_offsets(index, list(missing_keys)))
                if missing_keys - offsets.keys():
                    _append_inputs(index, pack_root, inputs, offsets)
                index.executemany(
                    "INSERT INTO toolchain VALUES (?, ?, ?, ?, ?, ?)",
                    (
                        (
                            name,
                            entry.key,
                            offsets[entry.key],
                            entry.size,
                            entry.mtime_ns,
                            entry.mode,
                        )
                        for name, entry in added.items()
                    ),
                )
    return {
        **known,
        **{
            name: _PackedFile(entry.key, offsets[entry.key], entry.size, entry.mtime_ns, entry.mode)
            for name, entry in inputs.items()
        },
    }


def _is_clang_cl(tool: str) -> bool:
    return pathlib.PurePosixPath(tool).name.lower() in {"clang-cl", "clang-cl.cmd"}


def _is_wasi_clang(tool: str) -> bool:
    parts = pathlib.PurePosixPath(tool).parts
    return (
        len(parts) == 4
        and parts[0] == "external"
        and parts[1].endswith(_WASI_SDK_REPO)
        and parts[2] == "bin"
        and parts[3] in {"mongo-wasm32-wasip2-clang", "mongo-wasm32-wasip2-clang++"}
    )


def _is_msvc_archiver(tool: str) -> bool:
    return pathlib.PurePosixPath(tool).name.lower() in {"llvm-lib", "llvm-lib.cmd"}


def _is_rustc(tool: str) -> bool:
    return tool.endswith("/rust_toolchain/bin/rustc")


def _is_rust_wrapper(tool: str) -> bool:
    return tool.endswith(
        (
            "/util/process_wrapper/process_wrapper",
            "/util/process_wrapper/bootstrap_process_wrapper.sh",
        )
    )


def should_stage(tool: str, manifest: BazelManifest, args: Sequence[str] = ()) -> bool:
    if manifest.output_directories and manifest.mnemonic not in {
        "WheelInstall",
        "CargoBuildScriptRun",
    }:
        return False
    name = pathlib.PurePosixPath(tool).name
    match manifest.mnemonic:
        case "CppCompile":
            return _is_clang_cl(tool) or _is_wasi_clang(tool)
        case "CppArchive":
            return _is_msvc_archiver(tool) or name in {"ar", "llvm-ar", "mongo-llvm-ar"}
        case "IdlcGenerator":
            return bool(
                args and args[0] == _IDL_SCRIPT and re.fullmatch(r"python3(?:\.\d+)?", name)
            )
        case "WheelInstall":
            return tool.endswith("/pycross/private/tools/wheel_installer")
        case "Rustc" | "RustcMetadata":
            return _is_rustc(tool) or _is_rust_wrapper(tool)
        case "CargoBuildScriptRun":
            return tool.endswith("/cargo/private/cargo_build_script_runner/runner")
        case _:
            return False


def _check_helper_paths(args: Sequence[str], environment: Mapping[str, str]) -> None:
    for flag in args:
        value = flag.partition("=")[2] if flag.startswith("-") and "=" in flag else flag
        if not _inside_execroot(value.removeprefix("@")):
            raise UnsupportedSandbox(f"unsupported staged tool argument {flag!r}")
    for key in ("PYTHONPATH", "RUNFILES_DIR", "RUNFILES_MANIFEST_FILE"):
        value = environment.get(key, "")
        if _DRIVE.search(value) or not all(_inside_execroot(path) for path in value.split(":")):
            raise UnsupportedSandbox(f"{key} contains a path outside the execroot")


def _check_wasi_arguments(args: Sequence[str], environment: Mapping[str, str]) -> CompilePaths:
    _check_compiler_environment(environment)
    explicit_debug_cwd = False
    for flag in args:
        # Clang concatenates -iprefix and -iwithprefix[before] operands.
        # Checking them separately does not constrain the resulting path.
        if flag.startswith("-iwithprefix"):
            raise UnsupportedSandbox(f"unsupported WASI compiler argument {flag!r}")
        if flag.startswith(
            ("@", "--driver-mode", "--config", "-working-directory", "-X", "-Wp,", "-Wa,")
        ):
            raise UnsupportedSandbox(f"unsupported WASI compiler argument {flag!r}")
        if flag.startswith(_DEBUG_PATH_OPTIONS):
            explicit_debug_cwd |= flag.startswith("-fdebug-compilation-dir=")
            continue
        if flag.startswith("-D"):
            continue  # Macro values are strings, not compiler input paths.
        option = _WASI_JOINED_PATH_OPTION.match(flag)
        value = flag.split("=", 1)[-1] if flag.startswith("-") else flag
        if option:
            value = flag[option.end() :].removeprefix("=")
        elif flag.startswith("-fmodule-file="):
            # Clang accepts either a path or a module name followed by "=" and a path.
            value = value.split("=", 1)[-1]
        if not _inside_execroot(value):
            raise UnsupportedSandbox(f"unsupported WASI compiler argument {flag!r}")
    return CompilePaths(explicit_debug_cwd, None, driver_prefix="")


def _check_archive_arguments(tool: str, args: Sequence[str], manifest: BazelManifest) -> None:
    msvc = _is_msvc_archiver(tool)
    words = list(
        _response_arguments(args, manifest.inputs, _windows_response_words if msvc else shlex.split)
    )
    output = None
    if not msvc:
        # Thin archives can refer to member paths after leaving the private execroot.
        if len(words) < 2 or not re.fullmatch(r"-?[qr][csDSUv]*", words[0]):
            raise UnsupportedSandbox("unsupported archive operation")
        _, output, *words = words
    for argument in words:
        if msvc and argument.startswith(("/", "-")):
            option, separator, value = argument[1:].lower().partition(":")
            if option in {"nologo", "brepro", "wx"} and not separator:
                continue
            if option in {"machine", "ignore"} and value:
                continue
            if option == "out" and separator and output is None:
                output = argument.partition(":")[2]
                continue
        name = posixpath.normpath(argument.replace("\\", "/"))
        if argument.startswith("-") or not _inside_execroot(name) or name not in manifest.inputs:
            raise UnsupportedSandbox(f"unsupported archive argument {argument!r}")
    if output is None or posixpath.normpath(output.replace("\\", "/")) not in manifest.output_files:
        raise UnsupportedSandbox("archive output is not a declared file")


def _rust_input(name: str, manifest: BazelManifest) -> pathlib.Path:
    source = manifest.inputs.get(name)
    if source is None:
        raise UnsupportedSandbox(f"Rust or Cargo input {name!r} is not a declared file")
    return source


def _rust_lines(data: str) -> list[str]:
    # Rust's str::lines splits LF and CRLF, without treating other whitespace as separators.
    return [line.removesuffix("\r") for line in data.removesuffix("\n").split("\n")] if data else []


def _rust_input_lines(name: str, manifest: BazelManifest) -> list[str]:
    source = _rust_input(name, manifest)
    try:
        return _rust_lines(source.read_bytes().decode("utf-8"))
    except (UnicodeError, FileNotFoundError) as exc:
        raise UnsupportedSandbox(f"unreadable Rust or Cargo input {name!r}") from exc


def _check_rust_environment(environment: Mapping[str, str]) -> None:
    _check_helper_paths((), environment)
    for key in (
        "CARGO_MANIFEST_DIR",
        "CARGO",
        "RUSTC",
        "RUSTDOC",
        "AR",
        "CC",
        "CXX",
        "LD",
        "OUT_DIR",
        "LD_LIBRARY_PATH",
    ):
        value = environment.get(key, "")
        paths = value.split(":") if key == "LD_LIBRARY_PATH" else [value]
        if _DRIVE.search(value) or not all(
            _inside_execroot(path.removeprefix("${pwd}/")) for path in paths
        ):
            raise UnsupportedSandbox(f"{key} contains a path outside the execroot")


def _check_rust_arguments(
    tool: str, args: Sequence[str], environment: Mapping[str, str], manifest: BazelManifest
) -> None:
    child_environment = dict(environment)
    compiler_args = list(args)
    extra_args = []
    if _is_rust_wrapper(tool):
        wrapper = iter(args)
        for option in wrapper:
            if option == "--":
                break
            value = next(wrapper, "")
            if not value or value.startswith("--"):
                raise UnsupportedSandbox(f"missing Rust wrapper argument for {option!r}")
            if option in {"--env-file", "--arg-file"}:
                lines = _rust_input_lines(value, manifest)
                if option == "--arg-file":
                    extra_args.extend(lines)
                else:
                    for line in lines:
                        key, separator, val = line.partition("=")
                        if not separator:
                            raise UnsupportedSandbox(f"invalid Rust environment file {value!r}")
                        child_environment[key] = val
            elif option in {"--stable-status-file", "--volatile-status-file"}:
                # Stamp expansion can change environment paths. Keep it on the mounted layout.
                raise UnsupportedSandbox("stamped Rust actions use the mounted execroot")
            elif option == "--copy-output":
                if not _inside_execroot(value) or next(wrapper, "") not in manifest.output_files:
                    raise UnsupportedSandbox("unsupported Rust wrapper copy output")
            elif option in {"--touch-file", "--stdout-file", "--stderr-file", "--output-file"}:
                if value not in manifest.output_files:
                    raise UnsupportedSandbox(f"undeclared Rust wrapper output {value!r}")
            elif option not in {
                "--rustc-quit-on-rmeta",
                "--rustc-output-format",
                "--require-explicit-unstable-features",
            } and (option, value) != ("--subst", "pwd=${pwd}"):
                raise UnsupportedSandbox(f"unsupported Rust wrapper option {option!r}")
        compiler = next(wrapper, "")
        if not _is_rustc(compiler):
            raise UnsupportedSandbox("Rust wrapper has no supported compiler command")
        _rust_input(compiler, manifest)
        compiler_args = list(wrapper)

    _check_rust_environment(child_environment)
    for arg in _response_arguments(
        [*compiler_args, *extra_args], manifest.inputs, _rust_lines, encoding="utf-8"
    ):
        if re.match(r"^(?:--codegen=|-C=?)?link-args(?:=|$)", arg):
            # rustc splits this value into multiple linker operands. Keep this
            # form on the mounted layout rather than treating it as one path.
            raise UnsupportedSandbox("Rust link-args requires the mounted execroot")
        if arg.startswith(("--remap-path-prefix=", "--codegen=link-arg=-ffile-prefix-map=")):
            continue  # These paths are only strings in the resulting debug information.
        # Path operands also appear in --extern=name=path, -Lnative=path and linker flags.
        if _DRIVE.search(arg):
            raise UnsupportedSandbox(f"unsupported Rust argument {arg!r}")
        for part in re.split(r"[=,]", arg):
            if arg.startswith(("--codegen=link-arg=", "-Clink-arg=")):
                # lld-link uses slash switches, including switches with path operands.
                if re.fullmatch(r"/[A-Z][A-Z0-9_-]*", part):
                    continue
                part = re.sub(r"^/[A-Za-z][A-Za-z0-9_-]*:", "", part)
            part = re.sub(r"^-[BFLIT]", "", part)
            if part.startswith("@") or not _inside_execroot(part.removeprefix("${pwd}/")):
                raise UnsupportedSandbox(f"unsupported Rust argument {arg!r}")


def _check_cargo_compiler_environment(environment: Mapping[str, str]) -> None:
    # Cargo expands ${pwd} to its working execroot before invoking the script.
    def relative(value: str) -> str:
        return value.replace("${pwd}/", "")

    _check_compiler_environment({key: relative(value) for key, value in environment.items()})
    separate = _SEPARATE_PATH_OPTIONS | {
        "-B",
        "-imacros",
        "-cxx-isystem",
        "--sysroot",
        "-fmodules-cache-path",
    }
    for key, value in environment.items():
        # cc-rs also accepts HOST_, TARGET_, and target-triple variants.
        if not value or not re.fullmatch(r"(?:(?:HOST|TARGET)_)?(?:CFLAGS|CXXFLAGS)(?:_.+)?", key):
            continue
        if "\\" in value:
            raise UnsupportedSandbox(f"unsupported quoting or path in {key}")
        try:
            driver, clang, frontend = _compiler_argument_groups(shlex.split(value))
        except ValueError as exc:
            raise UnsupportedSandbox(f"unsupported flags in {key}") from exc
        for arguments, cc1 in ((driver, False), (clang, False), (frontend, True)):
            path_option = ""
            for flag in arguments:
                if path_option:
                    if not flag.startswith(("-", "@")) and _inside_execroot(relative(flag)):
                        path_option = ""
                        continue
                elif flag in separate and not flag.startswith("-iwithprefix"):
                    path_option = flag
                    continue
                elif not flag.startswith(("@", "-iwithprefix", "-Wl,")):
                    # Some Cargo scripts use clang's Unix-style joined options,
                    # which are not all recognized by the clang-cl path checker.
                    match = _WASI_JOINED_PATH_OPTION.match(flag)
                    if match:
                        if _inside_execroot(relative(flag[match.end() :].removeprefix("="))):
                            continue
                    elif (
                        not cc1 or flag.startswith(_DEBUG_PATH_OPTIONS)
                    ) and _path_argument_supported(relative(flag)):
                        continue
                raise UnsupportedSandbox(f"unsupported compiler flag in {key}: {flag!r}")
            if path_option:
                raise UnsupportedSandbox(f"missing compiler operand for {path_option!r} in {key}")


def _check_cargo_arguments(
    args: Sequence[str], environment: Mapping[str, str], manifest: BazelManifest
) -> None:
    _check_rust_environment(environment)
    _check_cargo_compiler_environment(environment)
    _rust_input(environment.get("RUSTC", ""), manifest)
    for argument in args:
        option, separator, value = argument.partition("=")
        if not separator:
            raise UnsupportedSandbox(f"unsupported Cargo runner argument {argument!r}")
        if option in {"--script", "--input_dep_env_path"}:
            _rust_input(value, manifest)
        elif option == "--cargo_manifest_args" and value.startswith("@"):
            if environment.get("RULES_RUST_CARGO_MANIFEST_COPY") != "1":
                raise UnsupportedSandbox("Cargo manifest trees must copy their runfiles")
            lines = _rust_input_lines(value[1:], manifest)
            if len(lines) < 3 or lines[0] not in manifest.output_directories:
                raise UnsupportedSandbox("Cargo manifest tree is not a declared output")
            for line in lines[2:]:
                source, _, destination = line.strip("'").partition("=")
                _rust_input(source, manifest)
                try:
                    _relative(destination)
                except ValueError as exc:
                    raise UnsupportedSandbox(f"unsupported Cargo runfile {destination!r}") from exc
        elif option == "--out_dir" and value in manifest.output_directories:
            continue
        elif (
            option
            in {
                "--env_out",
                "--flags_out",
                "--link_flags",
                "--link_search_paths",
                "--dep_env_out",
                "--stdout",
                "--stderr",
            }
            and value in manifest.output_files
        ):
            continue
        elif option == "--links" or (option == "--rundir" and _inside_execroot(value)):
            continue
        else:
            raise UnsupportedSandbox(f"unsupported Cargo runner argument {argument!r}")


def prepare(
    action_dir: pathlib.Path,
    pack_root: pathlib.Path,
    tool: str,
    args: Sequence[str],
    environment: Mapping[str, str],
    manifest: BazelManifest,
) -> CompilePaths | None:
    """Pack an action before starting its Linux execroot; return any debug flags."""
    files = manifest.inputs
    outputs = manifest.output_files
    trees = manifest.output_directories
    output_roots = outputs | trees
    occupied = {name.casefold() for name in itertools.chain(files, _parent_directories(files))}
    if any(name.casefold() in occupied for name in output_roots):
        raise UnsupportedSandbox("a declared output overlaps a staged input")
    directories = _parent_directories(itertools.chain(files, output_roots))
    root_names = {name.casefold() for name in itertools.chain(files, output_roots)}
    if outputs & trees or any(directory.casefold() in root_names for directory in directories):
        raise UnsupportedSandbox("a declared input or output root is also a parent directory")
    if len(root_names) != len(files) + len(output_roots):
        raise UnsupportedSandbox("declared inputs or outputs have conflicting names")

    if files.get(tool) is None:
        raise UnsupportedSandbox("the executable is not an execroot-relative declared input")
    paths = None
    if manifest.mnemonic == "CppCompile":
        paths = (
            _check_wasi_arguments(args, environment)
            if _is_wasi_clang(tool)
            else _check_arguments(files, tool, args, environment)
        )
    elif manifest.mnemonic == "CppArchive":
        _check_archive_arguments(tool, args, manifest)
    elif manifest.mnemonic in {"Rustc", "RustcMetadata"}:
        _check_rust_arguments(tool, args, environment, manifest)
    elif manifest.mnemonic == "CargoBuildScriptRun":
        _check_cargo_arguments(args, environment, manifest)
    else:
        if manifest.mnemonic == "IdlcGenerator" and files.get(_IDL_SCRIPT) is None:
            raise UnsupportedSandbox("the IDL generator script is not a declared input")
        _check_helper_paths(args, environment)
    try:
        packed = _pack_inputs(
            pack_root, {name: path for name, path in files.items() if path is not None}
        )
    except sqlite3.Error as exc:
        raise OSError(f"could not update the action input pack index: {exc}") from exc
    (action_dir / _MANIFEST).write_text(
        json.dumps(
            {
                "directories": directories,
                "files": packed,
                "empty_files": [name for name, path in files.items() if path is None],
                "output_files": sorted(outputs),
                "output_directories": sorted(trees),
                "mnemonic": manifest.mnemonic,
            },
            separators=(",", ":"),
        ),
        encoding="utf-8",
    )
    return paths


def _import_inputs(
    pack_root: pathlib.Path,
    cache: pathlib.Path,
    scratch: pathlib.Path,
    files: Mapping[str, _PackedFile],
) -> None:
    import fcntl

    cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    by_key = {entry.key: entry for entry in files.values()}
    missing = [entry for entry in by_key.values() if not (cache / entry.key).is_file()]
    if not missing:
        return
    with (cache / ".import.lock").open("ab") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        missing = [entry for entry in missing if not (cache / entry.key).is_file()]
        if not missing:
            return
        # One file on the Windows mount, read in offset order. Linux keeps
        # its own copies; the pack can also refill a replacement container.
        temporary = scratch / "importing"
        with (pack_root / _PACK).open("rb") as pack:
            for entry in sorted(missing, key=lambda item: item.offset):
                pack.seek(entry.offset)
                with temporary.open("wb") as output:
                    remaining = entry.size
                    while remaining:
                        chunk = pack.read(min(remaining, 1024 * 1024))
                        if not chunk:
                            raise OSError("truncated Windows compile input pack")
                        output.write(chunk)
                        remaining -= len(chunk)
                os.chmod(temporary, entry.mode)
                os.utime(temporary, ns=(entry.mtime_ns, entry.mtime_ns))
                temporary.replace(cache / entry.key)


def _materialize(
    action_dir: pathlib.Path,
    pack_root: pathlib.Path,
    cache: pathlib.Path,
    workspace: pathlib.Path,
    *,
    instructions: dict | None = None,
) -> None:
    if instructions is None:
        instructions = json.loads((action_dir / _MANIFEST).read_text(encoding="utf-8"))
    directories = [_relative(name) for name in instructions["directories"]]
    empty_files = [_relative(name) for name in instructions.get("empty_files", [])]
    files: dict[str, _PackedFile] = {}
    for name, item in instructions["files"].items():
        _relative(name)
        entry = _PackedFile(*item)
        if (
            not _KEY.fullmatch(entry.key)
            or min(entry.offset, entry.size) < 0
            or entry.mode
            not in {
                0o444,
                0o555,
            }
        ):
            raise ValueError(f"invalid packed input record for {name!r}")
        files[name] = entry
    _import_inputs(pack_root, cache, workspace.parent, files)
    workspace.mkdir()
    # The Windows directory walk records each parent before its children.
    for path in directories:
        (workspace / path).mkdir()
    for name, entry in files.items():
        os.link(cache / entry.key, workspace / name)
    for name in empty_files:
        empty = workspace / name
        empty.touch(exist_ok=False)
        empty.chmod(0o444)


def _resolve_cargo_output_link(path: pathlib.Path, tree: pathlib.Path) -> pathlib.Path:
    # Check each hop, including symlinks used as intermediate path components.
    # A checked directory is the starting point for the next component.
    current = path.parent
    pending = [path.name]
    remaining_links = 40
    try:
        while pending:
            part = pending.pop()
            if part == "..":
                if current == tree:
                    raise ValueError(f"Cargo output symlink escapes its tree: {path}")
                current = current.parent
                continue
            candidate = current / part
            mode = candidate.lstat().st_mode
            if stat.S_ISLNK(mode):
                target = candidate.readlink()
                if target.is_absolute() or not remaining_links:
                    raise ValueError(f"invalid Cargo output symlink: {path}")
                remaining_links -= 1
                pending.extend(reversed(target.parts))
            else:
                if pending and not stat.S_ISDIR(mode):
                    raise ValueError(f"invalid Cargo output symlink target: {path}")
                current = candidate
    except OSError as exc:
        raise ValueError(f"could not resolve Cargo output symlink: {path}") from exc
    return current


def _archive_outputs(
    workspace: pathlib.Path,
    files: Iterable[str],
    trees: Iterable[str],
    archive: pathlib.Path,
    *,
    copy_tree_symlinks: bool = False,
) -> None:
    with tarfile.open(archive, "w", dereference=True, copybufsize=1024 * 1024) as bundle:

        def add(
            path: pathlib.Path,
            relative: pathlib.PurePosixPath,
            *,
            directory: bool | None = None,
            missing_ok: bool = False,
            tree: pathlib.Path | None = None,
            ancestors: frozenset[pathlib.Path] = frozenset(),
        ) -> None:
            try:
                mode = path.lstat().st_mode
            except FileNotFoundError:
                if missing_ok:
                    return
                raise
            if stat.S_ISLNK(mode) and tree is not None and path != tree:
                # Return ordinary files and directories so Windows can restore them.
                path = _resolve_cargo_output_link(path, tree)
                mode = path.lstat().st_mode
                if path in ancestors:
                    raise ValueError(f"Cargo output symlink creates a directory cycle: {relative}")
            is_directory = stat.S_ISDIR(mode)
            if (directory is not None and directory != is_directory) or not (
                is_directory or stat.S_ISREG(mode)
            ):
                raise ValueError(f"action produced an invalid output: {relative}")
            bundle.add(path, arcname=relative.as_posix(), recursive=False)
            if is_directory:
                if tree is not None:
                    ancestors = ancestors | {path}
                with os.scandir(path) as entries:
                    for entry in entries:
                        add(
                            pathlib.Path(entry.path),
                            relative / _relative(entry.name),
                            tree=tree,
                            ancestors=ancestors,
                        )

        def add_root(name: str, *, directory: bool) -> None:
            relative = _relative(name)
            current = workspace
            try:
                for part in relative.parts[:-1]:
                    current /= part
                    if not stat.S_ISDIR(current.lstat().st_mode):
                        raise ValueError(f"action output parent is not a directory: {name}")
            except FileNotFoundError:
                # Bazel applies its normal policy for a missing declared output.
                return
            path = workspace / relative
            add(
                path,
                relative,
                directory=directory,
                missing_ok=True,
                tree=path if directory and copy_tree_symlinks else None,
            )

        for name in sorted(files):
            add_root(name, directory=False)
        for name in sorted(trees):
            add_root(name, directory=True)


def restore_outputs(cwd: pathlib.Path, action_dir: pathlib.Path, manifest: BazelManifest) -> None:
    """Return only declared files and trees without following links or overwriting inputs."""
    with tarfile.open(action_dir / _OUTPUTS, "r:") as bundle:
        paths = [(_relative(member.name), member) for member in bundle.getmembers()]
        inputs = {name.casefold() for name in manifest.inputs}
        seen = {}
        spellings = {}
        for relative, member in paths:
            name = relative.as_posix()
            key = name.casefold()
            if key in inputs or key in seen:
                raise ValueError(f"duplicate output or attempt to replace an input: {name}")
            in_tree = any(
                parent.as_posix() in manifest.output_directories for parent in relative.parents
            )
            allowed = (
                name in manifest.output_directories or in_tree
                if member.isdir()
                else member.isfile() and (name in manifest.output_files or in_tree)
            )
            if not allowed:
                raise ValueError(f"invalid or undeclared action output: {name}")
            seen[key] = member
            for path in (relative, *relative.parents):
                spelling = path.as_posix()
                if spellings.setdefault(spelling.casefold(), spelling) != spelling:
                    raise ValueError(f"conflicting output paths: {name}")
        for relative, _ in paths:
            for parent in relative.parents:
                key = parent.as_posix().casefold()
                if key in inputs or (key in seen and not seen[key].isdir()):
                    raise ValueError(f"action output parent is not a directory: {parent}")
        prepared = {cwd}
        for relative, member in paths:
            parent = cwd
            for part in relative.parts if member.isdir() else relative.parts[:-1]:
                parent /= part
                if parent not in prepared:
                    parent.mkdir(exist_ok=True)
                    if parent.is_symlink() or parent.is_junction() or not parent.is_dir():
                        raise ValueError(
                            f"action output parent is not a sandbox directory: {parent}"
                        )
                    prepared.add(parent)
            if member.isdir():
                continue
            source = bundle.extractfile(member)
            if source is None:
                raise ValueError(f"action output is missing from the archive: {relative}")
            with source, (cwd / relative).open("xb") as output:
                shutil.copyfileobj(source, output)


def _run_staged(argv: Sequence[str]) -> int:
    action_path, pack_path, session, original_cwd, trace, tool, *args = argv
    try:
        if not re.fullmatch(r"[0-9a-f]{32}", session):
            raise ValueError("invalid action staging session")
        action = pathlib.Path(action_path)
        workspace = pathlib.Path(os.environ["TMPDIR"]) / pathlib.PurePosixPath(original_cwd).name
        start = time.monotonic()
        instructions = json.loads((action / _MANIFEST).read_text(encoding="utf-8"))
        _materialize(
            action,
            pathlib.Path(pack_path),
            _CACHE_ROOT / session,
            workspace,
            instructions=instructions,
        )
        ready = time.monotonic()
        command = ["/bin/sh", tool] if tool.lower().endswith(".cmd") else [tool]
        result = subprocess.run(
            [*command, *args],
            cwd=workspace,
            env={**os.environ, "PWD": str(workspace)},
            check=False,
        )
        compiled = time.monotonic()
        if result.returncode == 0:
            archive = workspace.parent / _OUTPUTS
            _archive_outputs(
                workspace,
                instructions["output_files"],
                instructions["output_directories"],
                archive,
                copy_tree_symlinks=instructions["mnemonic"] == "CargoBuildScriptRun",
            )
            shutil.copyfile(archive, action / _OUTPUTS)
        if trace == "1":
            name = (
                "clang-cl"
                if _is_clang_cl(tool)
                else ("WASI clang" if _is_wasi_clang(tool) else instructions["mnemonic"])
            )
            phase = "compiler" if instructions["mnemonic"] == "CppCompile" else "tool"
            print(
                f"{name} staging: Linux inputs {ready - start:.3f}s, "
                f"{phase} {compiled - ready:.3f}s, "
                f"output archive {time.monotonic() - compiled:.3f}s",
                file=sys.stderr,
            )
        return result.returncode if result.returncode >= 0 else 128 - result.returncode
    except (OSError, ValueError, tarfile.TarError) as exc:
        print(f"ERROR: could not run staged Windows action: {exc}", file=sys.stderr)
        return 125


if __name__ == "__main__":
    sys.exit(_run_staged(sys.argv[1:]))
