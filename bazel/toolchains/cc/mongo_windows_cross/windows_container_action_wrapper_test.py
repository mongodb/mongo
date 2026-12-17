"""Unit tests for the Windows persistent-container action runner."""

from __future__ import annotations

import io
import json
import os
import pathlib
import shutil
import signal
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from threading import Barrier
from types import SimpleNamespace
from unittest import mock

from bazel.toolchains.cc.mongo_windows_cross import windows_container_action_wrapper as wrapper

shared = wrapper.shared


def _windows_unlink(unlink):
    """Emulate Windows refusing to delete read-only files on any test host."""

    def remove(path, *, dir_fd=None):
        if not os.stat(path, dir_fd=dir_fd).st_mode & stat.S_IWRITE:
            raise PermissionError("Windows cannot delete a read-only file")
        unlink(path, dir_fd=dir_fd)

    return remove


class FakeDocker:
    """Simulates the Docker CLI against the TCP-reached WSL engine.

    ``records`` maps the name of a shell script started through the detached exec channel
    (``windows-action-shim``, ``mount-probe``, ``diagnostics``) to the output and exit status
    the container should produce, or to a callable taking the container command and returning
    them. Output only becomes visible through ``docker cp`` once the command "ran".
    """

    def __init__(self, records=None, running=(), existing=(), busy=(), unmanaged=()):
        self.records = dict(records or {})
        self.running = set(running)
        self.existing = set(existing) | set(running)
        self.files: dict[str, str] = {}
        self.calls: list[list[str]] = []
        self.environments: list[str] = []
        self.uploaded_paths: list[str] = []
        self.env_file_unsupported = False
        self.busy = set(busy)
        self.unmanaged = set(unmanaged)

    def __call__(self, args, *, stdout=None, stderr=None, timeout=None, input=None, text=True):
        args = list(args)
        self.calls.append(args)

        def done(returncode=0, out="", err=""):
            return subprocess.CompletedProcess(args, returncode, stdout=out, stderr=err)

        command = args[1] if len(args) > 1 else ""
        if command == "info":
            return done(out="linux\n")
        if command == "inspect":
            name = args[-1]
            if "-f" in args:
                template = args[args.index("-f") + 1]
                if name.startswith("mongo_cross_helper_"):
                    return done(out="exited 0\n")
                if name not in self.existing:
                    return done(returncode=1, err=f"Error: No such object: {name}\n")
                if template == "{{.State.Running}}":
                    return done(out="true\n" if name in self.running else "false\n")
                if "com.mongodb.windows-container-actions.activity-version" in template:
                    return done(out="" if name in self.unmanaged else "1\n")
                if template == "{{.Id}}":
                    return done(out=f"id-{name}\n")
                if template == "{{.Id}} {{.State.Running}} {{.State.StartedAt}}":
                    return done(
                        out=f"id-{name} {'true' if name in self.running else 'false'} started\n"
                    )
                return done(out=f"running image=image {name}\n")
            return done() if name in self.existing else done(returncode=1)
        if command == "ps":
            return done(out="\n".join(sorted(self.existing)))
        if command == "top":
            rows = "PID PPID COMMAND\n10 1 docker-init\n11 10 bash\n12 11 sleep\n"
            if args[2] in self.busy:
                rows += "13 10 bash\n14 13 clang\n"
            return done(out=rows)
        if command == "run":
            name = args[args.index("--name") + 1]
            if "--privileged" in args:
                return done(out="helper-id\n")
            self.existing.add(name)
            self.running.add(name)
            return done(out="container-id\n")
        if command == "start":
            self.running.add(args[-1])
            return done()
        if command == "rm":
            if "-f" not in args and args[-1] in self.running:
                return done(returncode=1, err="Cannot remove a running container\n")
            self.existing.discard(args[-1])
            self.running.discard(args[-1])
            return done()
        if command == "logs":
            return done(out="/mnt/z drvfs\n")
        if command == "exec":
            if "--env-file" in args:
                self.environments.append(
                    pathlib.Path(args[args.index("--env-file") + 1]).read_text(encoding="utf-8")
                )
            if self.env_file_unsupported and "--env-file" in args:
                return done(returncode=125, err="unknown flag: --env-file\n")
            capture = shared.ACTION_OUTPUT_CAPTURE_SCRIPT
            if capture not in args:
                return done()
            container_command = args[args.index(capture) + 1 :]
            log_env = next(
                token for token in args if token.startswith(shared.ACTION_OUTPUT_LOG_ENV + "=")
            )
            log_path = log_env.split("=", 1)[1]
            key = (
                container_command[3]
                if container_command[:2] == ["/bin/sh", "-c"]
                else container_command[0]
            )
            record = self.records.get(key, ("", 0))
            output, status = record(container_command) if callable(record) else record
            self.files[log_path] = output
            self.files[f"{log_path}.exit"] = f"{status}\n"
            return done()
        if command == "cp":
            if not args[2].startswith(tuple(f"{name}:" for name in self.existing)):
                destination = args[3].split(":", 1)[1]
                if args[2] == "-":
                    with tarfile.open(fileobj=io.BytesIO(input)) as tar:
                        member = tar.getmembers()[0]
                        destination = str(pathlib.PurePosixPath(destination) / member.name)
                        self.files[destination] = tar.extractfile(member).read().decode()
                else:
                    self.files[destination] = pathlib.Path(args[2]).read_text(encoding="utf-8")
                self.uploaded_paths.append(destination)
                if destination.endswith(shared.ACTION_CANCEL_SUFFIX):
                    # A rejected pre-exec launch has no process to stop. A cancellation
                    # request acknowledges that state, just as a supervisor does after
                    # stopping a launched action.
                    log_path = destination.removesuffix(shared.ACTION_CANCEL_SUFFIX)
                    self.files[log_path + shared.ACTION_EXIT_FILE_SUFFIX] = "125\n"
                return done()
            source = args[2].split(":", 1)[1]
            if source not in self.files:
                return done(returncode=1, err="Could not find the file\n")
            archive = io.BytesIO()
            with tarfile.open(fileobj=archive, mode="w") as tar:
                data = self.files[source].encode("utf-8")
                member = tarfile.TarInfo(pathlib.PurePosixPath(source).name)
                member.size = len(data)
                tar.addfile(member, io.BytesIO(data))
            assert text is False
            return done(out=archive.getvalue())
        return done()

    def commands(self, name: str) -> list[list[str]]:
        return [call for call in self.calls if len(call) > 1 and call[1] == name]


def _fake_container_path(path, prefix="/mnt"):
    """Maps host test paths to ``/mnt/z/...`` so real files can stand in for Z:."""
    host_path: pathlib.PurePath = pathlib.PureWindowsPath(path)
    if not host_path.drive:
        host_path = pathlib.PurePosixPath(path)
    return pathlib.PurePosixPath(prefix, "z", *host_path.parts[1:])


class WindowsContainerActionWrapperTest(unittest.TestCase):
    def setUp(self) -> None:
        self.environ = mock.patch.dict(os.environ, {}, clear=True)
        self.environ.start()
        self.addCleanup(self.environ.stop)

    def test_fake_container_path_preserves_windows_and_posix_components(self):
        for path in (
            pathlib.PurePosixPath("/tmp/build with spaces/libstd.a"),
            pathlib.PureWindowsPath("C:/tmp/build with spaces/libstd.a"),
            r"C:\tmp\build with spaces\libstd.a",
        ):
            with self.subTest(path=path):
                self.assertEqual(
                    _fake_container_path(path).as_posix(),
                    "/mnt/z/tmp/build with spaces/libstd.a",
                )

    def test_fake_container_path_preserves_windows_path_components(self):
        self.assertEqual(
            _fake_container_path(pathlib.PureWindowsPath("C:/temp/pkg/build_zip.py")).as_posix(),
            "/mnt/z/temp/pkg/build_zip.py",
        )
        self.assertEqual(
            _fake_container_path(pathlib.PurePosixPath("/temp/pkg/build_zip.py")).as_posix(),
            "/mnt/z/temp/pkg/build_zip.py",
        )

    @staticmethod
    def _config(**overrides):
        config = {
            "image": "quay.io/mongodb/rbe@sha256:abc123",
            "docker_command": "C:/Program Files/Docker/docker.exe",
            "network": "host",
            "repo_root": "Z:\\data\\mci\\src",
            "sandbox_base": "Z:\\b\\b-mongo-action-sandbox",
            "shared_install_dir": "Z:\\b\\b-mongo-shared-install",
            "container_prefix": "mongo_windows_cross_action_amazon_linux_2023_x86_64_abc",
            "container_layout_version": "v1",
            "docker_host_mode": "wsl",
            "drive_mount_prefix": "/mnt",
            "mount_paths": ["C:\\llvm", "Z:\\data\\mci\\src\\.tmp\\sysroot"],
            "runner_environment": {"SYSTEMROOT": "C:\\Windows", "USERPROFILE": "C:\\Users\\agent"},
        }
        config.update(overrides)
        return config

    def test_container_path_translates_drive_paths_below_the_wsl_mount_prefix(self):
        self.assertEqual(
            wrapper._container_path("Z:\\b\\b\\execroot\\_main").as_posix(),
            "/mnt/z/b/b/execroot/_main",
        )
        self.assertEqual(
            wrapper._container_path("c:/llvm/bin/lld-link", "/drives").as_posix(),
            "/drives/c/llvm/bin/lld-link",
        )
        self.assertEqual(
            wrapper._container_path(pathlib.PureWindowsPath("Z:\\")).as_posix(), "/mnt/z"
        )
        with self.assertRaises(ValueError):
            wrapper._container_path("external/tools/lld-link")
        with self.assertRaises(ValueError):
            wrapper._container_path("/mnt/z/already/posix")

    def test_mount_paths_include_repository_junction_targets_without_unused_system_drive(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            output_base = root / "output"
            external = output_base / "external"
            external.mkdir(parents=True)
            cached_repository = root / "repository-cache" / "rules_python"
            cached_repository.mkdir(parents=True)
            (external / "rules_python+").symlink_to(cached_repository, target_is_directory=True)
            with (
                mock.patch.object(
                    wrapper, "os", SimpleNamespace(name="nt", environ={"SystemDrive": "E:"})
                ),
            ):
                paths = wrapper._mount_paths(self._config(mount_paths=[]), output_base)
            self.assertIn(str(cached_repository.resolve()), paths)
            self.assertNotIn("E:\\", paths)

    def test_container_mounts_expose_whole_drives_read_only_and_sandbox_writable(self):
        mounts = wrapper._container_mounts(self._config(), pathlib.PureWindowsPath("Z:\\b\\b"))

        self.assertEqual(
            mounts,
            [
                "-v",
                "/mnt/c:/mnt/c:ro",
                "-v",
                "/mnt/z:/mnt/z:ro",
                "-v",
                "/mnt/z/b/b-mongo-action-sandbox:/mnt/z/b/b-mongo-action-sandbox",
                "-v",
                "/mnt/z/b/b-mongo-shared-install:/mnt/z/b/b-mongo-shared-install",
            ],
        )

    def test_repository_scan_preserves_readable_targets_after_resolution_error(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            external = root / "external"
            external.mkdir()
            good = external / "good"
            good.mkdir()
            bad = external / "bad"
            bad.mkdir()
            resolve = pathlib.Path.resolve

            def resolve_repository(path, *args, **kwargs):
                if path == bad:
                    raise OSError("repository I/O failure")
                return resolve(path, *args, **kwargs)

            with (
                mock.patch.object(
                    wrapper,
                    "os",
                    SimpleNamespace(name="nt", environ={}, PathLike=os.PathLike, fspath=os.fspath),
                ),
                mock.patch.object(pathlib.Path, "resolve", resolve_repository),
                mock.patch("sys.stderr", new_callable=io.StringIO) as stderr,
            ):
                paths = wrapper._mount_paths(self._config(), root)
            self.assertIn(str(good.resolve()), paths)
            self.assertIn("repository I/O failure", stderr.getvalue())
            self.assertIn(str(bad), stderr.getvalue())

    def test_repository_enumeration_error_preserves_configured_mounts(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / "external").mkdir()
            with (
                mock.patch.object(
                    wrapper,
                    "os",
                    SimpleNamespace(name="nt", environ={}, PathLike=os.PathLike, fspath=os.fspath),
                ),
                mock.patch.object(pathlib.Path, "iterdir", side_effect=PermissionError("denied")),
                mock.patch("sys.stderr", new_callable=io.StringIO) as stderr,
            ):
                config = self._config()
                paths = wrapper._mount_paths(config, root)
                name = wrapper._container_name(config, root)
            self.assertTrue(set(config["mount_paths"]).issubset(paths))
            self.assertTrue(name)
            self.assertIn("denied", stderr.getvalue())

    def test_source_entrypoints_import_shared_module_in_runfiles_layout(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            repo_root = pathlib.Path(wrapper.__file__).resolve().parents[4]
            for relative in (
                "bazel/hermetic_container/container_paths.py",
                "bazel/toolchains/cc/container_action.py",
                "bazel/toolchains/cc/container_engine.py",
                "bazel/toolchains/cc/scripts/action_supervisor.sh",
                "bazel/toolchains/cc/scripts/input_probe_setup.sh",
                "bazel/toolchains/cc/scripts/input_probe.sh",
                "bazel/toolchains/cc/scripts/mount_windows_drives.sh",
                "bazel/toolchains/cc/mongo_windows_cross/windows_compile_input_staging.py",
                "bazel/toolchains/cc/mongo_windows_cross/windows_container_action_wrapper.py",
                "bazel/toolchains/cc/mongo_windows_cross/scripts/action.sh",
                "bazel/toolchains/cc/mongo_windows_cross/scripts/mount_probe.sh",
                "bazel/toolchains/cc/mongo_windows_cross/scripts/diagnostics.sh",
            ):
                destination = root / relative
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(repo_root / relative, destination)
            result = subprocess.run(
                [
                    sys.executable,
                    str(
                        root
                        / "bazel/toolchains/cc/mongo_windows_cross/windows_container_action_wrapper.py"
                    ),
                ],
                cwd=root,
                check=False,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn("usage:", result.stderr)
            self.assertNotIn("ImportError", result.stderr)

    def test_materialize_rust_stdlib_archives_rewrites_response_files(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            cwd = root / "execroot"
            scratch_root = root / "sandbox" / wrapper._RUNNER_SCRATCH_DIRNAME
            stdlib = (
                cwd
                / "external"
                / "rules_rust++rust+rw-863368150_tools"
                / "lib"
                / "rustlib"
                / "x86_64-pc-windows-msvc"
                / "lib"
                / "libstd-abc.rlib"
            )
            stdlib.parent.mkdir(parents=True)
            stdlib.write_bytes(b"rust archive")
            params = cwd / "bazel-out" / "x64_windows-opt" / "bin" / "link.params"
            params.parent.mkdir(parents=True)
            params.write_text(
                "bazel-out/x64_windows-opt/bin/external/"
                "rules_rust++rust+rw-863368150_tools/lib/rustlib/"
                "x86_64-pc-windows-msvc/lib/libstd-abc.a\n"
                "bazel-out/x64_windows-opt/bin/src/main.obj\n",
                encoding="utf-8",
            )

            with mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path):
                rewritten = wrapper._materialize_rust_stdlib_archives(
                    cwd,
                    root / "output-base",
                    scratch_root,
                    "/mnt",
                    [f"@{params.relative_to(cwd)}"],
                )

            self.assertEqual(len(rewritten), 1)
            self.assertTrue(rewritten[0].startswith("@/mnt/z/"))
            rewritten_params = next(scratch_root.glob("rust-link-params-*.params"))
            rewritten_text = rewritten_params.read_text(encoding="utf-8")
            self.assertIn("/mnt/z/", rewritten_text)
            self.assertNotIn("libstd-abc.a\n", rewritten_text)
            self.assertIn("src/main.obj", rewritten_text)
            archive = next((scratch_root / "rust-stdlib-archives").glob("*.a"))
            self.assertEqual(archive.read_bytes(), b"rust archive")
            self.assertFalse(archive.is_symlink())

    @staticmethod
    def _rust_stdlib_fixture(root: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path, str]:
        cwd = root / "execroot"
        archive = (
            "external/rules_rust++rust+rw-863368150_tools/lib/rustlib/"
            "x86_64-pc-windows-msvc/lib/libstd-abc.a"
        )
        source = (cwd / archive).with_suffix(".rlib")
        source.parent.mkdir(parents=True)
        source.write_bytes(b"rust archive")
        return cwd, source, archive

    def test_rust_archive_rewriting_preserves_linker_options(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            cwd, source, archive = self._rust_stdlib_fixture(root)
            scratch = root / "scratch"
            params = cwd / "link.params"
            windows_archive = archive.replace("/", "\\")
            tokens = [
                archive,
                f"/WHOLEARCHIVE:bazel-out/bin/{archive}",
                f'/wholearchive:"{archive}"',
                f'/DEFAULTLIB:"{archive}"',
                f'"C:\\build\\bazel-out\\bin\\{windows_archive}"',
                f"/WHOLEARCHIVE:{archive.replace('libstd-abc', 'libmissing')}",
                "main.obj",
            ]
            params.write_text("\n".join(tokens), encoding="utf-8")
            with mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path):
                wrapper._materialize_rust_stdlib_archives(
                    cwd, root / "output-base", scratch, "/mnt", ["@link.params"]
                )
            rewritten = next(scratch.glob("rust-link-params-*.params")).read_text().splitlines()
            destination = next((scratch / "rust-stdlib-archives").glob("*.a"))
            path = _fake_container_path(destination).as_posix()
            self.assertEqual(
                rewritten,
                [
                    path,
                    f"/WHOLEARCHIVE:{path}",
                    f'/wholearchive:"{path}"',
                    f'/DEFAULTLIB:"{path}"',
                    f'"{path}"',
                    *tokens[5:],
                ],
            )
            self.assertEqual(destination.read_bytes(), source.read_bytes())

    def test_rust_archive_rewriting_handles_spaces_in_paths(self) -> None:
        for scratch_name in ("scratch", "scratch with spaces"):
            with self.subTest(scratch=scratch_name), tempfile.TemporaryDirectory() as temp_dir:
                root = pathlib.Path(temp_dir)
                cwd, source, archive = self._rust_stdlib_fixture(root)
                scratch = root / scratch_name
                params = cwd / "link.params"
                windows_archive = archive.replace("/", "\\")
                tokens = [
                    archive,
                    f'"C:/build with spaces/bazel-out/bin/{archive}"',
                    f'/WHOLEARCHIVE:"C:/build with spaces/bazel-out/bin/{archive}"',
                    f'"/DEFAULTLIB:C:/build with spaces/bazel-out/bin/{archive}"',
                    f'"C:\\Users\\O\'Brien\\build with spaces\\{windows_archive}"',
                    f'/WHOLEARCHIVE:"{archive.replace("libstd-abc", "libmissing")}"',
                    '"object with spaces.obj"',
                ]
                params.write_text("\t".join(tokens) + "\n", encoding="utf-8")
                with mock.patch.object(
                    wrapper, "_container_path", side_effect=_fake_container_path
                ):
                    wrapper._materialize_rust_stdlib_archives(
                        cwd, root / "output-base", scratch, "/mnt", ["@link.params"]
                    )
                rewritten = next(scratch.glob("rust-link-params-*.params")).read_text()
                destination = next((scratch / "rust-stdlib-archives").glob("*.a"))
                path = _fake_container_path(destination).as_posix()
                bare_path = f'"{path}"' if " " in path else path
                expected = [
                    bare_path,
                    f'"{path}"',
                    f'/WHOLEARCHIVE:"{path}"',
                    f'/DEFAULTLIB:"{path}"',
                    f'"{path}"',
                    *tokens[5:],
                ]
                self.assertEqual(rewritten, "\t".join(expected) + "\n")
                self.assertEqual(destination.read_bytes(), source.read_bytes())

    def test_rust_stdlib_rejects_traversal_and_file_symlink_escape(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            cwd, source, archive = self._rust_stdlib_fixture(root)
            outside = root / "outside.rlib"
            outside.write_bytes(b"outside")
            (cwd / "outside.rlib").write_bytes(b"outside")
            for path in (
                "external/../outside.a",
                archive.replace("libstd-abc.a", "../../../../../../outside.a"),
            ):
                with self.subTest(path=path):
                    self.assertIsNone(wrapper._rust_stdlib_source_path(cwd, root, path))
            source.unlink()
            source.symlink_to(outside)
            self.assertIsNone(wrapper._rust_stdlib_source_path(cwd, root, archive))

    def test_rust_stdlib_supports_external_repository_symlinks_and_output_base(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            output_base, source, archive = self._rust_stdlib_fixture(root)
            repository = output_base / "external" / pathlib.PurePosixPath(archive).parts[1]
            relocated = root / "repository-cache"
            repository.rename(relocated)
            repository.symlink_to(relocated, target_is_directory=True)
            # The resolver canonicalizes host aliases such as macOS's /tmp -> /private/tmp.
            expected = (relocated / source.relative_to(repository)).resolve()
            self.assertEqual(
                wrapper._rust_stdlib_source_path(root / "sandbox", output_base, archive), expected
            )

    def test_parallel_rust_archive_materialization(self) -> None:
        for copy_fallback in (False, True):
            with (
                self.subTest(copy_fallback=copy_fallback),
                tempfile.TemporaryDirectory() as temp_dir,
            ):
                root = pathlib.Path(temp_dir)
                cwd, source, archive = self._rust_stdlib_fixture(root)
                scratch = root / "scratch"
                (cwd / "link.params").write_text(archive, encoding="utf-8")
                barrier = Barrier(8)

                def materialize(_: int) -> list[str]:
                    barrier.wait(timeout=10)
                    return wrapper._materialize_rust_stdlib_archives(
                        cwd, root / "output-base", scratch, "/mnt", ["@link.params"]
                    )

                copyfile = shutil.copyfile

                def copy(source_path: pathlib.Path, destination: pathlib.Path) -> None:
                    self.assertEqual(list((scratch / "rust-stdlib-archives").glob("*.a")), [])
                    copyfile(source_path, destination)

                with (
                    mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path),
                    mock.patch.object(
                        wrapper.os,
                        "link",
                        side_effect=OSError("different volumes") if copy_fallback else os.link,
                    ) as link,
                    mock.patch.object(wrapper.shutil, "copyfile", side_effect=copy) as copy_mock,
                    ThreadPoolExecutor(max_workers=8) as executor,
                ):
                    results = list(executor.map(materialize, range(8)))
                self.assertEqual(link.call_count, 1)
                self.assertEqual(copy_mock.call_count, int(copy_fallback))
                destination = next((scratch / "rust-stdlib-archives").glob("*.a"))
                self.assertEqual(destination.read_bytes(), source.read_bytes())
                for params in scratch.glob("rust-link-params-*.params"):
                    self.assertEqual(
                        params.read_text(), _fake_container_path(destination).as_posix()
                    )
                self.assertEqual(len({result[0] for result in results}), 8)

    def test_failed_rust_archive_copy_is_not_cached(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            cwd, source, archive = self._rust_stdlib_fixture(root)
            scratch = root / "scratch"
            (cwd / "link.params").write_text(archive, encoding="utf-8")

            def interrupted_copy(source_path: pathlib.Path, destination: pathlib.Path) -> None:
                destination.write_bytes(b"partial")
                raise OSError("copy interrupted")

            with (
                mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path),
                mock.patch.object(wrapper.os, "link", side_effect=OSError("different volumes")),
            ):
                with mock.patch.object(wrapper.shutil, "copyfile", side_effect=interrupted_copy):
                    with self.assertRaisesRegex(OSError, "copy interrupted"):
                        wrapper._materialize_rust_stdlib_archives(
                            cwd, root, scratch, "/mnt", ["@link.params"]
                        )
                self.assertEqual(list((scratch / "rust-stdlib-archives").glob("*.a")), [])
                self.assertEqual(list((scratch / "rust-stdlib-archives").glob("*.tmp")), [])
                wrapper._materialize_rust_stdlib_archives(
                    cwd, root, scratch, "/mnt", ["@link.params"]
                )
            self.assertEqual(
                next((scratch / "rust-stdlib-archives").glob("*.a")).read_bytes(),
                source.read_bytes(),
            )

    def test_materialize_rules_pkg_zip_source_copies_the_repository_package(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            output_base = root / "output-base"
            scratch_root = root / "sandbox" / "windows-container-runner"
            repository = root / "repository-cache" / "rules_pkg"
            source = repository / "pkg" / "private" / "zip" / "build_zip.py"
            source.parent.mkdir(parents=True)
            source.write_text("from pkg.private import manifest\n", encoding="utf-8")
            (repository / "pkg" / "private" / "manifest.py").write_text("{}\n", encoding="utf-8")
            (output_base / "external").mkdir(parents=True)
            os.symlink(
                repository, output_base / "external" / "rules_pkg+", target_is_directory=True
            )

            with mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path):
                container_source, pythonpath, staged = wrapper._materialize_rules_pkg_zip_source(
                    output_base,
                    scratch_root,
                    "/mnt",
                    "bazel-out/windows-opt/bin/external/rules_pkg+/pkg/private/zip/build_zip.exe",
                )

            self.assertIsNotNone(staged)
            self.assertTrue(container_source.endswith("/pkg/private/zip/build_zip.py"))
            self.assertTrue(pythonpath.endswith(staged.name))
            self.assertTrue((staged / "pkg" / "private" / "manifest.py").is_file())
            shutil.rmtree(staged)

    def test_container_tool_and_tool_command(self):
        self.assertEqual(
            wrapper._container_tool("external\\toolchain\\wrappers\\lld-link.cmd", "/mnt"),
            "external/toolchain/wrappers/lld-link.cmd",
        )
        self.assertEqual(
            wrapper._container_tool("C:\\python\\python.exe", "/mnt"), "/mnt/c/python/python.exe"
        )
        self.assertEqual(
            wrapper._tool_command("external/toolchain/wrappers/lld-link.cmd"),
            ["/bin/sh", "external/toolchain/wrappers/lld-link.cmd"],
        )
        self.assertEqual(
            wrapper._tool_command("external/toolchain/tools/lld-link"),
            ["external/toolchain/tools/lld-link"],
        )

    def test_action_environment_keeps_the_bazel_action_environment_only(self):
        os.environ.update(
            {
                "PATH": "external/toolchain/wrappers;external/toolchain/tools",
                "LIB": "external/toolchain/lib/clang/windows;external/toolchain/msvc/lib/x64",
                "MSYS": "winsymlinks:nativestrict",
                "SYSTEMROOT": "C:\\Windows",
                "SystemDrive": "C:",
                "DOCKER_HOST": "tcp://127.0.0.1:2375",
                "TMP": "Z:\\b",
                "TEMP": "Z:\\b",
                "PWD": "/proc/self/cwd",
                shared.ACTION_OUTPUT_LOG_ENV: "/tmp/mongo-cross-actions/old.log",
            }
        )

        environment = wrapper._action_environment(
            pathlib.PurePosixPath("/mnt/z/b/b-mongo-action-sandbox/7/execroot/_main")
        )

        self.assertEqual(
            environment,
            {
                "PATH": "external/toolchain/wrappers;external/toolchain/tools",
                "LIB": "external/toolchain/lib/clang/windows;external/toolchain/msvc/lib/x64",
                "MSYS": "winsymlinks:nativestrict",
                "PWD": "/mnt/z/b/b-mongo-action-sandbox/7/execroot/_main",
                "MONGO_LINUX_ACTION_CONTAINER": "1",
                shared.ACTION_PRIVATE_SCRATCH_ENV: "1",
            },
        )

    def test_write_env_file_lists_sorted_assignments(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            env_file = wrapper._write_env_file(
                {"LIB": "a;b", "PATH": "x;y", "INCLUDE": "c"}, pathlib.Path(temp_dir)
            )
            self.assertEqual(env_file.read_text(encoding="utf-8"), "INCLUDE=c\nLIB=a;b\nPATH=x;y\n")

    def test_apply_runner_environment_restores_docker_routing(self):
        wrapper._apply_runner_environment(self._config())

        self.assertEqual(os.environ["SYSTEMROOT"], "C:\\Windows")
        self.assertEqual(os.environ["USERPROFILE"], "C:\\Users\\agent")
        self.assertEqual(os.environ["DOCKER_HOST"], "tcp://127.0.0.1:2375")
        self.assertNotIn("DOCKER_CONTEXT", os.environ)

    def test_container_name_is_deterministic_and_honours_configured_name(self):
        output_base = pathlib.PureWindowsPath("Z:\\b\\b")
        first = wrapper._container_name(self._config(), output_base)
        second = wrapper._container_name(self._config(), output_base)
        other_image = wrapper._container_name(self._config(image="other@sha256:def"), output_base)
        named = wrapper._container_name(
            self._config(
                container_name="mongo_windows_cross_action_amazon_linux_2023_x86_64_abc_0123456789ab"
            ),
            output_base,
        )

        self.assertEqual(first, second)
        self.assertTrue(
            first.startswith("mongo_windows_cross_action_amazon_linux_2023_x86_64_abc_")
        )
        self.assertNotEqual(first, other_image)
        self.assertTrue(
            named.startswith(
                "mongo_windows_cross_action_amazon_linux_2023_x86_64_abc_0123456789ab_"
            )
        )

    def test_new_repository_cache_drive_starts_another_container_and_preserves_running_actions(
        self,
    ):
        with tempfile.TemporaryDirectory() as directory:
            config_path, config = self._write_config(pathlib.Path(directory))
            output_base = config_path.parent
            mount_paths = ["Z:/b/b", "C:/cache"]
            docker = FakeDocker()
            with (
                mock.patch.object(
                    wrapper, "_mount_paths", side_effect=lambda *_: list(mount_paths)
                ),
                mock.patch.object(wrapper, "_mount_host_drives"),
                mock.patch.object(wrapper, "_writable_paths", return_value=[]),
                mock.patch.object(shared, "run", side_effect=docker),
            ):
                original = wrapper._container_name(config, output_base)
                wrapper._start_container(["docker"], config, original, output_base)
                docker.busy.add(original)
                mount_paths.append("D:/repository-cache/rules_python")
                updated = wrapper._container_name(config, output_base)
                wrapper._start_container(["docker"], config, updated, output_base)

        self.assertNotEqual(original, updated)
        self.assertEqual(docker.running, {original, updated})
        launches = docker.commands("run")
        self.assertEqual(len(launches), 2)
        self.assertNotIn("/mnt/d:/mnt/d:ro", launches[0])
        self.assertIn("/mnt/d:/mnt/d:ro", launches[1])

    def test_stale_container_cleanup_removes_only_stopped_containers(self):
        docker = FakeDocker(running={"active", "keep"}, existing={"stopped"}, busy={"active"})
        with tempfile.TemporaryDirectory() as directory:
            with mock.patch.object(shared, "run", side_effect=docker):
                wrapper._remove_stale_containers(
                    ["docker"], "workspace", "keep", pathlib.Path(directory)
                )

        self.assertEqual(docker.existing, {"active", "keep"})
        self.assertEqual(docker.running, {"active", "keep"})
        self.assertFalse(any("-f" in call for call in docker.commands("rm")))

    def test_stale_container_cleanup_removes_idle_running_containers(self):
        docker = FakeDocker(running={"idle", "keep"})
        with tempfile.TemporaryDirectory() as directory:
            with mock.patch.object(shared, "run", side_effect=docker):
                wrapper._remove_stale_containers(
                    ["docker"], "workspace", "keep", pathlib.Path(directory)
                )
        self.assertEqual(docker.running, {"keep"})
        self.assertEqual(docker.existing, {"keep"})

    def test_stale_pack_cleanup_requires_a_docker_listing_and_no_owner(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            orphan = root / "missing-container"
            pack = orphan / "compile-inputs" / "inputs.pack"
            pack.parent.mkdir(parents=True)
            pack.write_bytes(b"staged SDK")
            with mock.patch.object(
                shared, "run", return_value=subprocess.CompletedProcess([], 1, "")
            ):
                wrapper._remove_stale_containers(["docker"], "workspace", "keep", root)
            self.assertTrue(pack.is_file())

            docker = FakeDocker(running={"keep"})
            with mock.patch.object(shared, "run", side_effect=docker):
                with shared.exclusive_file_lock(orphan / "owner.lock", required=True):
                    wrapper._remove_stale_containers(["docker"], "workspace", "keep", root)
                    self.assertTrue(pack.is_file())
                wrapper._remove_stale_containers(["docker"], "workspace", "keep", root)
            self.assertFalse(orphan.exists())
            self.assertFalse(docker.commands("rm"))

    def test_stale_container_cleanup_preserves_running_containers_from_older_runners(self):
        docker = FakeDocker(running={"legacy", "keep"}, unmanaged={"legacy"})
        with tempfile.TemporaryDirectory() as directory:
            with mock.patch.object(shared, "run", side_effect=docker):
                wrapper._remove_stale_containers(
                    ["docker"], "workspace", "keep", pathlib.Path(directory)
                )
        self.assertEqual(docker.running, {"legacy", "keep"})

    def test_retired_container_waits_for_all_host_owners_to_finish(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            config_path, config = self._write_config(root)
            mount_paths = ["Z:/b/b", "C:/cache"]
            docker = FakeDocker()
            with (
                mock.patch.object(
                    wrapper, "_mount_paths", side_effect=lambda *_: list(mount_paths)
                ),
                mock.patch.object(wrapper, "_mount_host_drives"),
                mock.patch.object(wrapper, "_container_mounts", return_value=[]),
                mock.patch.object(shared, "run", side_effect=docker),
            ):
                with wrapper._container_use(["docker"], config, config_path.parent) as original:
                    with wrapper._container_use(["docker"], config, config_path.parent) as same:
                        self.assertEqual(original, same)
                        mount_paths.append("D:/cache")
                        with wrapper._container_use(
                            ["docker"], config, config_path.parent
                        ) as updated:
                            self.assertNotEqual(original, updated)
                            self.assertEqual(docker.running, {original, updated})
                        self.assertIn(original, docker.running)
                    self.assertIn(original, docker.running)
                self.assertEqual(docker.running, {updated})

    def test_retirement_preserves_containers_when_processes_cannot_be_inspected(self):
        for response in (
            subprocess.CompletedProcess([], 1, "", "unavailable"),
            subprocess.CompletedProcess([], 0, "unexpected output", ""),
        ):
            with self.subTest(response=response), tempfile.TemporaryDirectory() as directory:
                docker = FakeDocker(running={"old", "keep"})

                def run(args, **kwargs):
                    return response if args[1] == "top" else docker(args, **kwargs)

                with mock.patch.object(shared, "run", side_effect=run):
                    wrapper._remove_stale_containers(
                        ["docker"], "workspace", "keep", pathlib.Path(directory)
                    )
                self.assertEqual(docker.running, {"old", "keep"})

    def test_retirement_waits_for_detached_cleanup_to_exit(self):
        with tempfile.TemporaryDirectory() as directory:
            activity = pathlib.Path(directory) / "idle"
            activity.mkdir()
            (activity / "retired").touch()
            docker = FakeDocker(running={"idle"})
            with (
                mock.patch.object(shared, "run", side_effect=docker),
                mock.patch.object(wrapper, "_container_idle", side_effect=[False, True]),
                mock.patch.object(wrapper.time, "sleep") as sleep,
            ):
                wrapper._retire_container(["docker"], "idle", activity, wait_seconds=5)
            sleep.assert_called_once()
            self.assertFalse(docker.running)
            self.assertFalse(activity.exists())

    def test_sandbox_root_change_preserves_old_action_until_output_is_consumed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            config_path, config = self._write_config(root)
            updated_config = {**config, "sandbox_base": str(root / "other-sandbox")}
            docker = FakeDocker()
            with (
                mock.patch.object(wrapper, "_container_mounts", return_value=[]),
                mock.patch.object(wrapper, "_mount_host_drives"),
                mock.patch.object(shared, "run", side_effect=docker),
            ):
                with wrapper._container_use(["docker"], config, config_path.parent) as original:
                    with wrapper._container_use(
                        ["docker"], updated_config, config_path.parent
                    ) as updated:
                        self.assertEqual(docker.running, {original, updated})
                    self.assertIn(original, docker.running)
                self.assertEqual(docker.running, {updated})

    def test_read_config_rejects_incomplete_configs(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            config_path = pathlib.Path(temp_dir) / "config.json"
            config_path.write_text(json.dumps({"image": "img"}), encoding="utf-8")
            with self.assertRaises(ValueError):
                wrapper._read_config(config_path)
            self.assertEqual(wrapper.main(["runner", str(config_path), "tool"]), 2)
            self.assertEqual(wrapper.main(["runner"]), 2)

    def _write_config(self, root: pathlib.Path, **overrides) -> tuple[pathlib.Path, dict]:
        output_base = root / "output-base"
        sandbox_base = root / "sandbox"
        output_base.mkdir()
        sandbox_base.mkdir()
        values = {
            # Any existing executable: the fake intercepts every Docker CLI invocation.
            "docker_command": wrapper.shlex.join([sys.executable]),
            # Routing is tested separately; these fixtures use the fake engine on every host.
            "engine_selected": True,
            "sandbox_base": str(sandbox_base),
            "shared_install_dir": str(root / "shared-install"),
            "repo_root": str(root / "repo"),
            "mount_paths": [],
        }
        values.update(overrides)
        config = self._config(**values)
        (root / "repo").mkdir()
        config_path = output_base / "mongo_linux_container_actions.json"
        config_path.write_text(json.dumps(config), encoding="utf-8")
        return config_path, config

    def test_run_in_container_runs_the_tool_detached_in_the_sandbox_execroot(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            config_path, config = self._write_config(root)
            docker = FakeDocker(
                records={"windows-action-shim": ("lld-link: error: undefined symbol: foo\n", 1)},
                running={wrapper._container_name(config, config_path.parent)},
            )
            os.environ.update(
                {"PATH": "external/toolchain/wrappers;external/toolchain/tools", "LIB": "a;b"}
            )
            sandbox_execroot = pathlib.PureWindowsPath(
                "Z:\\b\\b-mongo-action-sandbox\\bazel-sandbox.1\\persistent-container\\7\\execroot\\_main"
            )

            with (
                mock.patch.object(shared, "run", side_effect=docker),
                mock.patch.object(pathlib.Path, "cwd", return_value=sandbox_execroot),
                mock.patch("sys.stderr") as stderr,
            ):
                exit_code = wrapper._run_in_container(
                    config,
                    config_path,
                    "external\\toolchain\\wrappers\\lld-link.cmd",
                    ["@bazel-out/x64_windows-opt/bin/mongod.exe-2.params"],
                )

            self.assertEqual(exit_code, 1)
            written = "".join(call.args[0] for call in stderr.write.call_args_list)
            self.assertIn("lld-link: error: undefined symbol: foo", written)
            self.assertNotIn("diagnostics", written)

            launch = next(call for call in docker.commands("exec") if "-d" in call)
            self.assertEqual(launch[0], sys.executable)
            self.assertEqual(
                launch[1:5],
                [
                    "exec",
                    "-d",
                    "-w",
                    "/mnt/z/b/b-mongo-action-sandbox/bazel-sandbox.1/persistent-container/7/execroot/_main",
                ],
            )
            self.assertEqual(launch[5], "--env-file")
            self.assertEqual(
                launch[launch.index("windows-action-shim") :],
                [
                    "windows-action-shim",
                    "/bin/sh",
                    "external/toolchain/wrappers/lld-link.cmd",
                    "@bazel-out/x64_windows-opt/bin/mongod.exe-2.params",
                ],
            )
            self.assertIn(wrapper._ACTION_SHIM, launch)
            self.assertIn(f"{shared.ACTION_PRIVATE_SCRATCH_ENV}=1\n", docker.environments[0])
            # The environment file is removed once the action has finished.
            env_files = list(
                (root / "sandbox" / wrapper._RUNNER_SCRATCH_DIRNAME).glob("action-env-*")
            )
            self.assertEqual(env_files, [])
            self.assertFalse(docker.commands("run"))

    def test_wsl_supervision_uses_the_mounted_sandbox_and_passes_action_environment(self):
        cwd = pathlib.PurePosixPath("/mnt/z/sandbox/execroot/_main")
        config = {
            "docker_host_mode": "wsl",
            "sandbox_base": "Z:/sandbox",
            "wsl_docker_supervision": True,
        }
        with (
            mock.patch.dict(
                os.environ,
                {"DOCKER_HOST": "tcp://127.0.0.1:2375", "INCLUDE": "one;two"},
                clear=True,
            ),
            mock.patch.object(wrapper, "_scratch_root"),
            mock.patch.object(wrapper, "_write_env_file") as write_env_file,
            mock.patch.object(shared, "run_container_command", return_value=(0, "", [])) as run,
        ):
            self.assertEqual(
                wrapper._run_owned_container(
                    config,
                    ["docker.exe"],
                    "container",
                    pathlib.Path("output"),
                    cwd,
                    "tools/clang-cl.cmd",
                    ["@compile.params"],
                ),
                0,
            )
        write_env_file.assert_not_called()
        self.assertEqual(run.call_args.args[2:4], (cwd, []))
        self.assertEqual(run.call_args.kwargs["action_engine_address"], ("127.0.0.1", 2375))
        self.assertEqual(run.call_args.kwargs["action_environment"]["INCLUDE"], "one;two")

    def test_wsl_supervision_leaves_other_docker_routes_on_the_cli(self):
        enabled = {"docker_host_mode": "wsl", "wsl_docker_supervision": True}
        default_env = {"DOCKER_HOST": "tcp://127.0.0.1:2375"}
        for config, command, environment in (
            ({"docker_host_mode": "wsl"}, ["docker.exe"], default_env),
            (enabled, ["docker.exe"], {"DOCKER_HOST": "tcp://engine.example:2375"}),
            (enabled, ["docker.exe"], {"DOCKER_HOST": "tcp://localhost:2375"}),
            (enabled, ["docker.exe"], {**default_env, "DOCKER_TLS": "1"}),
            (enabled, ["docker.exe"], {**default_env, "DOCKER_TLS_VERIFY": "1"}),
            (enabled, ["docker.exe"], {**default_env, "DOCKER_CONTEXT": "custom"}),
            (enabled, ["wsl.exe", "docker"], default_env),
        ):
            with self.subTest(config=config, command=command, environment=environment):
                with mock.patch.dict(os.environ, environment, clear=True):
                    self.assertIsNone(wrapper._wsl_action_engine_address(config, command))

    @unittest.skipIf(os.name == "nt", "Exercises the Linux helper and POSIX sandbox links")
    def test_manifested_action_stages_inputs_or_restores_mount_links(self):
        for executable, mnemonic, stage_id, args, should_stage in (
            ("clang-cl.cmd", "CppCompile", "a" * 32, [], True),
            ("clang-cl.cmd", "CppCompile", None, [], False),
            ("clang-cl.cmd", "CppCompile", "a" * 32, ["/clang:-idirafter../sdk"], False),
            ("gcc", "CppCompile", "a" * 32, [], False),
            ("llvm-lib.cmd", "CppArchive", "a" * 32, ["/OUT:out/result.obj", "input"], True),
        ):
            with (
                self.subTest(executable=executable, stage_id=stage_id, args=args),
                tempfile.TemporaryDirectory() as temp_dir,
            ):
                root = pathlib.Path(temp_dir).resolve()
                config_path, config = self._write_config(root, docker_host_mode="wsl")
                if stage_id is not None:
                    config["compile_input_stage_id"] = stage_id
                sandbox = root / "sandbox/persistent-container/1/execroot/_main"
                sandbox.mkdir(parents=True)
                tool = f"external/toolchain/{executable}"
                source = root / "tool"
                source.write_text("cat input > out/result.obj\n", encoding="utf-8")
                input_file = root / "source"
                input_file.write_text("declared input", encoding="utf-8")
                staging = wrapper.compile_staging
                (sandbox.parent.parent / staging._BAZEL_MANIFEST).write_text(
                    json.dumps(
                        {
                            "version": 2,
                            "mnemonic": mnemonic,
                            "files": {tool: str(source), "input": str(input_file)},
                            "output_files": ["out/result.obj"],
                            "output_directories": [],
                        }
                    ),
                    encoding="utf-8",
                )
                mounted_cwd = pathlib.PurePosixPath(sandbox.as_posix())
                scratch = root / "linux-scratch"
                scratch.mkdir()

                def run(_docker, _name, cwd, _env, command):
                    if not should_stage:
                        self.assertEqual(cwd, mounted_cwd)
                        self.assertEqual(command[-1 - len(args) :], [tool, *args])
                        self.assertTrue((sandbox / "input").samefile(input_file))
                        return 0, "", []
                    self.assertEqual(cwd, pathlib.PurePosixPath("/tmp"))
                    self.assertTrue(command[1].endswith("/windows_compile_input_staging.py"))
                    self.assertFalse((sandbox / "input").exists())
                    if mnemonic == "CppArchive":
                        self.assertEqual(command[7:], [tool, *args])
                    return staging._run_staged(command[2:]), "", []

                with (
                    mock.patch.object(pathlib.Path, "cwd", return_value=sandbox),
                    mock.patch.object(
                        wrapper,
                        "_container_path",
                        side_effect=lambda path, _prefix: pathlib.PurePosixPath(path),
                    ),
                    mock.patch.object(staging, "_CACHE_ROOT", root / "linux-cache"),
                    mock.patch.dict(os.environ, {"TMPDIR": str(scratch)}, clear=True),
                    mock.patch.object(shared, "run_container_command", side_effect=run),
                ):
                    self.assertEqual(
                        wrapper._run_owned_container(
                            config, ["docker"], "test", config_path.parent, mounted_cwd, tool, args
                        ),
                        0,
                    )
                if should_stage:
                    self.assertEqual(
                        (sandbox / "out/result.obj").read_text(encoding="utf-8"), "declared input"
                    )
                self.assertFalse(list(wrapper._scratch_root(config).glob("compile-stage-*")))

    def test_zip_source_is_cleaned_when_environment_file_creation_fails(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            config_path, config = self._write_config(root)
            staged = root / "staged-zip-source"
            staged.mkdir()
            source = staged / "build_zip.py"
            source.write_text("", encoding="utf-8")
            source.chmod(stat.S_IREAD)
            sandbox_execroot = pathlib.PureWindowsPath("Z:/sandbox/execroot/_main")
            with (
                mock.patch.object(shared, "container_running", return_value=True),
                mock.patch.object(pathlib.Path, "cwd", return_value=sandbox_execroot),
                mock.patch.object(
                    wrapper,
                    "_materialize_rules_pkg_zip_source",
                    return_value=("/scratch/build_zip.py", "/scratch", staged),
                ),
                mock.patch.object(wrapper, "_write_env_file", side_effect=OSError("disk full")),
                mock.patch.object(os, "unlink", side_effect=_windows_unlink(os.unlink)),
            ):
                with self.assertRaisesRegex(OSError, "disk full"):
                    wrapper._run_in_container(
                        config,
                        config_path,
                        "external/rules_pkg+/pkg/private/zip/build_zip.exe",
                        [],
                    )
            self.assertFalse(staged.exists())

    def test_readonly_zip_source_is_cleaned_after_success_and_tool_failure(self):
        for status in (0, 1):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as temp_dir:
                root = pathlib.Path(temp_dir).resolve()
                config_path, config = self._write_config(root)
                staged = root / "staged-zip-source"
                staged.mkdir()
                source = staged / "build_zip.py"
                source.write_text("", encoding="utf-8")
                source.chmod(stat.S_IREAD)
                with (
                    mock.patch.object(shared, "container_running", return_value=True),
                    mock.patch.object(
                        pathlib.Path,
                        "cwd",
                        return_value=pathlib.PureWindowsPath("Z:/sandbox/execroot/_main"),
                    ),
                    mock.patch.object(
                        wrapper,
                        "_materialize_rules_pkg_zip_source",
                        return_value=("/scratch/build_zip.py", "/scratch", staged),
                    ),
                    mock.patch.object(
                        shared, "run_container_command", return_value=(status, "", [])
                    ),
                    mock.patch.object(os, "unlink", side_effect=_windows_unlink(os.unlink)),
                ):
                    self.assertEqual(
                        wrapper._run_in_container(
                            config,
                            config_path,
                            "external/rules_pkg+/pkg/private/zip/build_zip.exe",
                            [],
                        ),
                        status,
                    )
                self.assertFalse(staged.exists())

    def test_readonly_partial_zip_source_is_cleaned_after_copy_failure(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            source = root / "output-base/external/rules_pkg+/pkg/private/zip/build_zip.py"
            source.parent.mkdir(parents=True)
            source.write_text("", encoding="utf-8")
            scratch = root / "scratch"

            def fail_copy(src, dst, **kwargs):
                pathlib.Path(dst).mkdir(parents=True)
                partial = pathlib.Path(dst) / "build_zip.py"
                partial.write_text("", encoding="utf-8")
                partial.chmod(stat.S_IREAD)
                raise OSError("disk full")

            with (
                mock.patch.object(shutil, "copytree", side_effect=fail_copy),
                mock.patch.object(os, "unlink", side_effect=_windows_unlink(os.unlink)),
            ):
                _, _, staged = wrapper._materialize_rules_pkg_zip_source(
                    root / "output-base",
                    scratch,
                    "/mnt",
                    "external/rules_pkg+/pkg/private/zip/build_zip.exe",
                )
            self.assertIsNone(staged)
            self.assertEqual(list(scratch.glob("rules-pkg-source-*")), [])

    @unittest.skipIf(os.name == "nt", "Process-backed supervision needs POSIX shells")
    def test_supervisor_cleans_action_scratch_after_completion_cancellation_and_lease_expiry(self):
        for outcome in ("success", "failure", "cancel", "lease-expiry", "supervisor-term"):
            with self.subTest(outcome=outcome), tempfile.TemporaryDirectory() as temp_dir:
                root = pathlib.Path(temp_dir)
                log = root / "action.log"
                ready = root / "ready"
                finish = root / "finish"
                command = [
                    "/bin/sh",
                    "-c",
                    wrapper._ACTION_SHIM,
                    "windows-action-shim",
                    "/bin/sh",
                    "-c",
                    # Ignore TERM to require the supervisor's KILL escalation. Publish
                    # the scratch path after writing data, then wait for the test.
                    'trap "" TERM; printf scratch >"$TMPDIR/link-scratch"; '
                    'printf "%s\\n%s\\n" "$TMPDIR" "$HOME" >"$1"; '
                    'while [ ! -f "$2" ]; do /bin/sleep 0.05; done; exit "$3"',
                    "linker",
                    str(ready),
                    str(finish),
                    "7" if outcome == "failure" else "0",
                ]
                _, capture = shared._action_output_capture(pathlib.PurePosixPath(log), command)
                if outcome == "lease-expiry":
                    capture[2] = capture[2].replace(
                        f"lease_seconds={shared.ACTION_LEASE_SECONDS}",
                        "lease_seconds=1",
                    )
                environment = dict(
                    os.environ,
                    MONGO_CROSS_ACTION_OUTPUT_LOG=str(log),
                    MONGO_CROSS_ACTION_PRIVATE_SCRATCH="1",
                    PATH="external/toolchain/tools;C:\\Windows",
                )
                process = subprocess.Popen(
                    capture,
                    env=environment,
                    start_new_session=True,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                action_tmp = None
                try:
                    deadline = time.monotonic() + 5
                    while not ready.exists():
                        self.assertIsNone(process.poll(), "action exited before writing scratch")
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(0.01)
                    action_tmp, home = map(pathlib.Path, ready.read_text().splitlines())
                    self.assertEqual(home, action_tmp / "home")
                    self.assertEqual((action_tmp / "link-scratch").read_text(), "scratch")
                    self.assertTrue(home.is_dir())
                    if outcome in {"success", "failure"}:
                        finish.touch()
                    elif outcome == "cancel":
                        pathlib.Path(str(log) + shared.ACTION_CANCEL_SUFFIX).touch()
                    elif outcome == "supervisor-term":
                        process.terminate()
                    _, stderr = process.communicate(timeout=5)
                    status = {"success": 0, "failure": 7}.get(outcome, 125)
                    self.assertEqual(process.returncode, status, stderr)
                    reported = pathlib.Path(str(log) + shared.ACTION_EXIT_FILE_SUFFIX).read_text()
                    self.assertEqual(int(reported), status)
                    self.assertFalse(action_tmp.exists(), "action scratch survived completion")
                finally:
                    if process.poll() is None:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.communicate()
                    if action_tmp is not None:
                        shutil.rmtree(action_tmp, ignore_errors=True)

    def test_run_in_container_falls_back_to_inline_environment_when_env_file_is_unsupported(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            config_path, config = self._write_config(root)
            docker = FakeDocker(
                records={"windows-action-shim": ("", 0)},
                running={wrapper._container_name(config, config_path.parent)},
            )
            docker.env_file_unsupported = True
            os.environ.update({"PATH": "external/toolchain/tools", "SYSTEMROOT": "C:\\Windows"})

            with (
                mock.patch.object(shared, "run", side_effect=docker),
                mock.patch.object(
                    pathlib.Path,
                    "cwd",
                    return_value=pathlib.PureWindowsPath("Z:\\sandbox\\execroot\\_main"),
                ),
                mock.patch("sys.stderr"),
            ):
                exit_code = wrapper._run_in_container(
                    config, config_path, "external/toolchain/tools/lld-link", ["@params"]
                )

            self.assertEqual(exit_code, 0)
            launches = [call for call in docker.commands("exec") if "-d" in call and "-w" in call]
            self.assertEqual(len(launches), 2)
            self.assertIn("--env-file", launches[0])
            self.assertNotIn("--env-file", launches[1])
            self.assertIn("PATH=external/toolchain/tools", launches[1])
            self.assertIn("PWD=/mnt/z/sandbox/execroot/_main", launches[1])
            self.assertNotIn("SYSTEMROOT=C:\\Windows", launches[1])
            cancellations = [
                path for path in docker.uploaded_paths if path.endswith(shared.ACTION_CANCEL_SUFFIX)
            ]
            self.assertEqual(len(cancellations), 1)

    def test_run_in_container_restarts_a_missing_container_and_reports_exec_failures(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            # A toolchain on a Windows drive: the runner must make sure the WSL engine's
            # distribution has that drive mounted before it creates the container.
            config_path, config = self._write_config(root, mount_paths=["Z:\\llvm"])
            docker = FakeDocker(
                records={
                    "windows-action-shim": (
                        "sh: external/toolchain/tools/lld-link: not found\n",
                        127,
                    ),
                    "diagnostics": ("working directory: /mnt/z/sandbox\nls: cannot access\n", 0),
                }
            )
            os.environ["DOCKER_HOST"] = "tcp://127.0.0.1:2375"

            with (
                mock.patch.object(shared, "run", side_effect=docker),
                mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path),
                mock.patch.object(
                    pathlib.Path,
                    "cwd",
                    return_value=pathlib.PurePosixPath("/sandbox/execroot/_main"),
                ),
                mock.patch("sys.stderr") as stderr,
            ):
                exit_code = wrapper._run_in_container(
                    config, config_path, "external/toolchain/tools/lld-link", ["@params"]
                )

            self.assertEqual(exit_code, 127)
            written = "".join(str(call.args[0]) for call in stderr.write.call_args_list)
            self.assertIn("not found", written)
            self.assertIn("Windows container action diagnostics", written)
            self.assertIn("working directory: /mnt/z/sandbox", written)
            runs = docker.commands("run")
            helper_runs = [call for call in runs if "--privileged" in call]
            container_runs = [call for call in runs if "--privileged" not in call]
            # The WSL engine is reached over TCP, so the drives are mounted in its
            # distribution before the container is created.
            self.assertEqual(len(helper_runs), 1)
            self.assertIn("nsenter", helper_runs[0])
            self.assertIn("--privileged", helper_runs[0])
            self.assertEqual(len(container_runs), 1)
            run = container_runs[0]
            self.assertIn("--init", run)
            self.assertIn("/mnt/z:/mnt/z:ro", run)
            self.assertEqual(run[run.index("-w") + 1], "/")
            self.assertIn("-v", run)
            sandbox_mount = (
                f"{_fake_container_path(root / 'sandbox')}:{_fake_container_path(root / 'sandbox')}"
            )
            self.assertIn(sandbox_mount, run)
            shared_mount = (
                f"{_fake_container_path(root / 'shared-install')}:"
                f"{_fake_container_path(root / 'shared-install')}"
            )
            self.assertIn(shared_mount, run)
            self.assertTrue((root / "shared-install").is_dir())
            self.assertEqual(
                run[-3:],
                ["/bin/bash", "-c", "trap 'exit 0' TERM INT; while true; do sleep 3600; done"],
            )
            self.assertEqual(run[run.index("--network") + 1], "host")

    def test_ensure_preflight_container_probes_mounts_and_symlinks(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            config_path, config = self._write_config(root, docker_host_mode="wsl-local")
            probe_commands: list[list[str]] = []

            def probe(command):
                probe_commands.append(command)
                return "present: all\nsymlink resolves\n", 0

            docker = FakeDocker(records={"mount-probe": probe})

            with (
                mock.patch.object(shared, "run", side_effect=docker),
                mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path),
                mock.patch("sys.stderr"),
            ):
                wrapper.main(["runner", "--ensure-container", str(config_path)])

            self.assertEqual(len(probe_commands), 1)
            probe_args = probe_commands[0][4:]
            output_probe, repo_probe, sandbox_probe, link_probe, expected_target = probe_args
            self.assertTrue(
                output_probe.startswith(_fake_container_path(config_path.parent).as_posix() + "/")
            )
            self.assertTrue(
                repo_probe.startswith(_fake_container_path(root / "repo").as_posix() + "/")
            )
            self.assertTrue(
                sandbox_probe.startswith(_fake_container_path(root / "sandbox").as_posix() + "/")
            )
            self.assertEqual(link_probe, sandbox_probe + ".link")
            self.assertEqual(expected_target, output_probe)
            # No drive-mount helper without the TCP-reached WSL engine.
            self.assertFalse([call for call in docker.commands("run") if "--privileged" in call])
            # Probe files are cleaned up again.
            self.assertEqual(
                sorted(path.name for path in config_path.parent.iterdir()),
                ["mongo_linux_container_actions.json", wrapper._RUNNER_SCRATCH_DIRNAME],
            )
            self.assertEqual(
                sorted(path.name for path in (root / "sandbox").iterdir()),
                [wrapper._RUNNER_SCRATCH_DIRNAME],
            )

    def test_ensure_preflight_container_recreates_once_then_fails_closed(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            # TCP drive-mount recovery is exercised separately from preflight retries.
            config_path, config = self._write_config(root, docker_host_mode="wsl-local")
            docker = FakeDocker(
                records={
                    "mount-probe": ("MISSING: /mnt/z/output-base/probe\nread-only: /mnt/z\n", 1)
                }
            )

            with (
                mock.patch.object(shared, "run", side_effect=docker),
                mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path),
                mock.patch("sys.stderr") as stderr,
            ):
                with self.assertRaises(SystemExit) as raised:
                    wrapper.main(["runner", "--ensure-container", str(config_path)])

            self.assertEqual(raised.exception.code, 1)
            written = "".join(str(call.args[0]) for call in stderr.write.call_args_list)
            self.assertIn("recreating it once", written)
            self.assertIn("does not expose the Bazel paths", written)
            self.assertIn("MISSING: /mnt/z/output-base/probe", written)
            self.assertEqual(len([c for c in docker.commands("run") if "--privileged" not in c]), 2)
            self.assertEqual(len(docker.commands("rm")), 1)

    def test_resolve_docker_command_uses_the_recorded_host_path(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            host_bin = pathlib.Path(temp_dir) / "Program Files" / "Docker"
            host_bin.mkdir(parents=True)
            docker = host_bin / ("docker.EXE" if os.name == "nt" else "docker")
            docker.write_text("#!/bin/sh\n", encoding="utf-8")
            docker.chmod(0o755)

            resolved = wrapper._resolve_docker_command(
                self._config(docker_command="docker", host_path=str(host_bin))
            )
            # Windows which() may use PATHEXT's uppercase .EXE spelling.
            self.assertEqual(
                [os.path.normcase(path) for path in resolved or []],
                [os.path.normcase(str(docker))],
            )
            # The resolved command survives a round trip through the config's shlex quoting.
            self.assertEqual(
                wrapper._docker_command({"docker_command": wrapper.shlex.join(resolved)}),
                resolved,
            )
            self.assertEqual(
                wrapper._resolve_docker_command(
                    self._config(
                        docker_command=str(docker)
                        if " " not in str(docker)
                        else wrapper.shlex.quote(str(docker))
                    )
                ),
                [str(docker)],
            )
            # A bare command name that exists nowhere (the recorded host path is empty of
            # it, and no system-wide install can provide this name) resolves to None.
            self.assertIsNone(
                wrapper._resolve_docker_command(
                    self._config(docker_command="definitely_missing_docker_cli", host_path=temp_dir)
                )
            )
            self.assertIsNone(
                wrapper._resolve_docker_command(
                    self._config(docker_command=str(host_bin / "missing.exe"))
                )
            )

    @unittest.skipIf(
        not hasattr(os, "geteuid") or os.geteuid() == 0 or not pathlib.Path("/bin/sh").exists(),
        "needs a POSIX shell and a user whom directory permissions can stop from writing",
    )
    def test_mount_probe_script_survives_the_read_only_check(self):
        """A failed redirection must not abort the probe before the writable/symlink checks."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            read_only_dir = root / "output-base"
            repo_dir = root / "repo"
            writable_dir = root / "sandbox"
            for directory in (read_only_dir, repo_dir, writable_dir):
                directory.mkdir()
            output_probe = read_only_dir / "probe"
            repo_probe = repo_dir / "probe"
            sandbox_probe = writable_dir / "probe"
            link_probe = writable_dir / "probe.link"
            for probe in (output_probe, repo_probe, sandbox_probe):
                probe.write_text("probe\n", encoding="utf-8")
            os.symlink(output_probe, link_probe)
            read_only_dir.chmod(0o555)
            try:
                result = subprocess.run(
                    [
                        "/bin/sh",
                        "-c",
                        wrapper._MOUNT_PROBE_SCRIPT,
                        "mount-probe",
                        str(output_probe),
                        str(repo_probe),
                        str(sandbox_probe),
                        str(link_probe),
                        str(output_probe),
                    ],
                    check=False,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                )
            finally:
                read_only_dir.chmod(0o755)

            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertIn(f"read-only: {read_only_dir}", result.stdout)
            self.assertIn(f"writable: {writable_dir}", result.stdout)
            self.assertIn(f"symlink resolves: {link_probe}", result.stdout)
            self.assertNotIn("Read-only file system", result.stdout)
            self.assertFalse((writable_dir / "probe.container-write").exists())

            # A missing sandbox probe and a dangling symlink are reported and fail the probe.
            sandbox_probe.unlink()
            os.remove(link_probe)
            os.symlink(root / "does-not-exist", link_probe)
            result = subprocess.run(
                [
                    "/bin/sh",
                    "-c",
                    wrapper._MOUNT_PROBE_SCRIPT,
                    "mount-probe",
                    str(output_probe),
                    str(repo_probe),
                    str(sandbox_probe),
                    str(link_probe),
                    str(output_probe),
                ],
                check=False,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertIn(f"MISSING: {sandbox_probe}", result.stdout)
            self.assertIn("SYMLINK DOES NOT RESOLVE", result.stdout)

    def test_invalid_mount_prefix_is_rejected_before_privileged_commands(self):
        for prefix in ("/mnt;touch", "/mnt/../host", "/mnt/./host", "/"):
            with self.subTest(prefix=prefix), self.assertRaises(ValueError):
                wrapper._drive_mount_prefix(self._config(drive_mount_prefix=prefix))

    def test_docker_desktop_uses_native_drive_sources(self):
        mounts = wrapper._container_mounts(
            self._config(docker_host_mode="docker-desktop"),
            pathlib.PureWindowsPath("Z:/b/b"),
        )
        self.assertIn("C:\\:/mnt/c:ro", mounts)
        self.assertIn("Z:\\:/mnt/z:ro", mounts)
        self.assertIn("Z:\\b\\b-mongo-action-sandbox:/mnt/z/b/b-mongo-action-sandbox", mounts)

    def test_engine_selection_uses_shared_routing_and_records_selected_command(self):
        config = self._config(docker_command="docker", docker_host_mode="wsl-local")
        with mock.patch.object(
            wrapper.engine,
            "select_linux_docker_command",
            return_value=["wsl.exe", "--exec", "docker"],
        ) as select:
            selected = wrapper._select_engine(config, ["docker"])
        select.assert_called_once_with(["docker"])
        self.assertEqual(selected["docker_command"], "wsl.exe --exec docker")
        self.assertEqual(os.environ[wrapper.engine.DOCKER_HOST_MODE_ENV], "wsl-local")

    def test_wsl_cli_translates_only_client_file_paths(self):
        docker = ["wsl.exe", "--distribution", "Ubuntu", "--exec", "docker"]
        self.assertEqual(
            wrapper._wsl_client_file_args(["cp", "test:/tmp/log", "Z:/output/logs"]),
            ["cp", "test:/tmp/log", "/mnt/z/output/logs"],
        )
        self.assertEqual(
            wrapper._wsl_client_file_args(["cp", "C:/scratch/input", "test:/tmp/input"]),
            ["cp", "/mnt/c/scratch/input", "test:/tmp/input"],
        )
        self.assertEqual(
            wrapper._wsl_client_file_args(
                ["exec", "--env-file", "C:/scratch/action.env", "test", "tool", "Z:/input"]
            ),
            ["exec", "--env-file", "/mnt/c/scratch/action.env", "test", "tool", "Z:/input"],
        )
        command = wrapper._docker_command(self._config(docker_command=" ".join(docker)))
        self.assertIn("--docker-cli", command)
        self.assertEqual(json.loads(command[-2]), docker)
        self.assertEqual(command[-1], "/mnt")

    def test_wsl_cli_uses_configured_drive_mount_prefix(self):
        docker = ["wsl.exe", "--exec", "docker"]
        command = wrapper._docker_command(
            self._config(docker_command=" ".join(docker), drive_mount_prefix="/drives")
        )
        self.assertEqual(command[-1], "/drives")
        with mock.patch.object(
            subprocess, "run", return_value=subprocess.CompletedProcess([], 0)
        ) as run:
            wrapper.main([*command[1:], "cp", "test:/tmp/log", "Z:/output/logs"])
        run.assert_called_once_with(
            [*docker, "cp", "test:/tmp/log", "/drives/z/output/logs"], check=False
        )
        self.assertEqual(
            wrapper._wsl_client_file_args(
                ["exec", "--env-file", "C:/scratch/action.env", "test", "tool"], "/drives"
            ),
            ["exec", "--env-file", "/drives/c/scratch/action.env", "test", "tool"],
        )

    def test_preselected_tcp_engine_is_preserved_for_actions(self):
        config = self._config(
            docker_command="docker",
            engine_selected=True,
            runner_environment={"DOCKER_HOST": "tcp://127.0.0.1:2375"},
        )
        with (
            mock.patch.object(wrapper, "_resolve_docker_command", return_value=["docker"]),
            mock.patch.object(wrapper.engine, "select_linux_docker_command") as select,
        ):
            selected = wrapper.prepare_runner_config(config)
        select.assert_not_called()
        self.assertEqual(selected["docker_command"], "docker")
        self.assertEqual(os.environ["DOCKER_HOST"], "tcp://127.0.0.1:2375")

    def test_preselected_wsl_engine_restores_recovery_mode(self):
        config = self._config(
            docker_command="docker", engine_selected=True, docker_host_mode="wsl-local"
        )
        with (
            mock.patch.object(wrapper, "_resolve_docker_command", return_value=["docker"]),
            mock.patch.object(wrapper.engine.platform, "system", return_value="Windows"),
            mock.patch.object(
                wrapper.engine, "restart_wsl_local_docker_engine", return_value=(True, "")
            ) as restart,
        ):
            wrapper.prepare_runner_config(config)
            start = mock.Mock(side_effect=[SystemExit(125), None])
            self.assertTrue(wrapper.engine.start_container_with_recovery(["docker"], start))
        restart.assert_called_once_with(["docker"])
        self.assertEqual(start.call_count, 2)

    def test_failed_symlink_creation_fails_mount_preflight(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            config_path, config = self._write_config(root, docker_host_mode="wsl")
            docker = FakeDocker(records={"mount-probe": ("present: all\n", 0)}, existing={"test"})
            with (
                mock.patch.object(shared, "run", side_effect=docker),
                mock.patch.object(wrapper, "_container_path", side_effect=_fake_container_path),
                mock.patch.object(os, "symlink", side_effect=OSError("symlinks disabled")),
                mock.patch("sys.stderr"),
            ):
                problems = wrapper._mount_problems(["docker"], config, "test", config_path.parent)
            self.assertIn("symlinks disabled", problems)


if __name__ == "__main__":
    unittest.main()
