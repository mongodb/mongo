import ast
import json
import logging
import os
import shlex
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import types
import unittest
import zipfile
from concurrent import futures
from pathlib import Path
from unittest import mock

from buildscripts import generate_bazel_spawn_pb2
from buildscripts.package_test import package_test_provenance as under_test
from buildscripts.package_test.package_test_container import ContainerError, ContainerTestRuntime


def release_local_suffix() -> str:
    return under_test.RELEASE_LOCAL_SAFETY_FLAGS


def workspace_file_path(relative_path: str) -> Path:
    test_srcdir = os.environ.get("TEST_SRCDIR")
    test_workspace = os.environ.get("TEST_WORKSPACE")
    if test_srcdir and test_workspace:
        candidate = Path(test_srcdir) / test_workspace / relative_path
        if candidate.exists():
            return candidate

    return Path(__file__).resolve().parents[2] / relative_path


def encode_varint(value: int) -> bytes:
    encoded = bytearray()
    while value > 0x7F:
        encoded.append((value & 0x7F) | 0x80)
        value >>= 7
    encoded.append(value)
    return bytes(encoded)


def protobuf_varint(field_number: int, value: int) -> bytes:
    return encode_varint((field_number << 3) | 0) + encode_varint(value)


def protobuf_string(field_number: int, value: str) -> bytes:
    encoded = value.encode("utf-8")
    return encode_varint((field_number << 3) | 2) + encode_varint(len(encoded)) + encoded


def protobuf_message(field_number: int, value: bytes) -> bytes:
    return encode_varint((field_number << 3) | 2) + encode_varint(len(value)) + value


def delimited_message(value: bytes) -> bytes:
    return encode_varint(len(value)) + value


def compact_log_with_spawns(*spawns: tuple[str, bool]) -> bytes:
    invocation_entry = protobuf_message(2, protobuf_string(1, "SHA-256"))
    entries = [delimited_message(invocation_entry)]
    for index, (runner, cache_hit) in enumerate(spawns):
        spawn = (
            protobuf_string(7, f"//src:mongod_{index}")
            + protobuf_string(8, "CppLink")
            + protobuf_string(11, runner)
            + protobuf_varint(12, int(cache_hit))
        )
        entries.append(delimited_message(protobuf_message(7, spawn)))
    return b"".join(entries)


class PackageTestProvenanceTest(unittest.TestCase):
    def _timeout_runner(self, run_test):
        source = workspace_file_path("buildscripts/package_test/package_test.py").read_text()
        runner = next(
            node
            for node in ast.parse(source).body
            if isinstance(node, ast.FunctionDef) and node.name == "run_test_with_timeout"
        )
        namespace = {
            "Test": object,
            "ContainerRuntime": object,
            "ContainerTestRuntime": ContainerTestRuntime,
            "ContainerError": ContainerError,
            "Result": dict,
            "time": time,
            "logging": mock.Mock(),
            "futures": futures,
            "threading": threading,
            "run_test": run_test,
        }
        exec(
            compile(ast.Module(body=[runner], type_ignores=[]), "package_test.py", "exec"),
            namespace,
        )
        return namespace["run_test_with_timeout"]

    def test_timeout_removes_container_without_joining_hung_worker(self):
        released = threading.Event()
        started = threading.Event()
        returned = threading.Event()
        results = []
        errors = []
        runtime = mock.Mock()

        def run_test(test, test_runtime):
            container = test_runtime.run("image", ["sleep", "1000"], [], {})
            started.set()
            try:
                if not released.wait(5):
                    raise AssertionError("Test did not release hung worker")
            finally:
                container.remove()

        runner = self._timeout_runner(run_test)

        def run_timeout():
            try:
                results.append(runner(types.SimpleNamespace(name=lambda: "hung"), runtime, 0.05))
            except Exception as exc:
                errors.append(exc)
            finally:
                returned.set()

        worker = threading.Thread(target=run_timeout)
        worker.start()
        try:
            self.assertTrue(started.wait(5))
            self.assertTrue(returned.wait(2), "Timeout wrapper joined the hung test")
            self.assertEqual([], errors)
            self.assertEqual("test timed out", results[0]["log_raw"])
            self.assertEqual("fail", results[0]["status"])
            runtime.run.return_value.remove.assert_called_once()
        finally:
            released.set()
            worker.join(5)

    def test_unexpected_worker_failure_still_removes_container(self):
        runtime = mock.Mock()

        def run_test(test, test_runtime):
            test_runtime.run("image", ["sleep", "1000"], [], {})
            raise ValueError("unexpected error")

        runner = self._timeout_runner(run_test)
        with self.assertRaisesRegex(ValueError, "unexpected error"):
            runner(types.SimpleNamespace(name=lambda: "failed"), runtime, 5)
        runtime.run.return_value.remove.assert_called_once()

    def test_timed_out_worker_does_not_block_interpreter_shutdown(self):
        source = workspace_file_path("buildscripts/package_test/package_test.py").read_text()
        runner = next(
            node
            for node in ast.parse(source).body
            if isinstance(node, ast.FunctionDef) and node.name == "run_test_with_timeout"
        )
        child_source = (
            """
import logging
import threading
import time
from concurrent import futures
from types import SimpleNamespace
from unittest.mock import Mock
from buildscripts.package_test.package_test_container import ContainerError, ContainerTestRuntime
Test = ContainerRuntime = object
Result = dict
def run_test(test, runtime):
    threading.Event().wait()
"""
            + ast.unparse(runner)
            + """
result = run_test_with_timeout(SimpleNamespace(name=lambda: 'hung'), Mock(), 0.05)
assert result['status'] == 'fail'
"""
        )
        subprocess.run(
            [sys.executable, "-c", child_source],
            env={
                **os.environ,
                "PYTHONPATH": str(
                    workspace_file_path("buildscripts/package_test/package_test.py").parents[2]
                ),
            },
            check=True,
            timeout=5,
        )

    def test_branch_defaults_validate_the_package_binaries_and_preserve_overrides(self):
        source = workspace_file_path("buildscripts/package_test/package_test.py").read_text()
        selection = next(
            node.value
            for node in ast.walk(ast.parse(source))
            if isinstance(node, ast.Assign)
            and any(
                isinstance(target, ast.Name) and target.id == "release_binary_names"
                for target in node.targets
            )
        )
        for package_kind, override, names in (
            ("server", None, ("mongod", "mongos")),
            ("crypt_v1", None, ("mongo_crypt_v1.so",)),
            ("server", ["mongod"], ("mongod",)),
            ("crypt_v1", ["CustomCrypt.so"], ("CustomCrypt.so",)),
        ):
            with (
                self.subTest(package_kind=package_kind, override=override),
                tempfile.TemporaryDirectory() as temp_dir,
            ):
                selected_names = eval(
                    compile(ast.Expression(selection), "package_test.py", "eval"),
                    {
                        "args": types.SimpleNamespace(
                            package_kind=package_kind, release_binary_name=override
                        ),
                        "RELEASE_BINARY_NAMES": under_test.RELEASE_BINARY_NAMES,
                        "CRYPT_RELEASE_BINARY_NAMES": under_test.CRYPT_RELEASE_BINARY_NAMES,
                    },
                )
                root = Path(temp_dir)
                archive = root / "release.tgz"
                binaries = {}
                with tarfile.open(archive, "w:gz") as output:
                    for name in names:
                        binary = root / name
                        binary.write_bytes((name + " release binary").encode())
                        output.add(binary, arcname="release/" + name)
                        binaries[name] = {"sha256": under_test.hash_file(binary)}
                provenance = {
                    "distro_id": "release-build-host",
                    "build_command": f"bazel build archive-dist-stripped {release_local_suffix()}",
                    "binaries": binaries,
                }
                hashes = under_test.validate_release_binary_provenance_against_archive(
                    json.dumps(provenance), archive, binary_names=selected_names
                )
                self.assertEqual({name: binaries[name]["sha256"] for name in names}, hashes)
                for name in names:
                    with self.subTest(missing_provenance_binary=name):
                        incomplete = {
                            **provenance,
                            "binaries": {
                                key: value for key, value in binaries.items() if key != name
                            },
                        }
                        with self.assertRaisesRegex(ValueError, "missing binary: " + name):
                            under_test.validate_release_binary_provenance_against_archive(
                                json.dumps(incomplete), archive, binary_names=selected_names
                            )

    def test_archive_validation_returns_verified_hashes_for_installed_packages(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            archive = root / "release.tgz"
            binaries = {}
            with tarfile.open(archive, "w:gz") as output:
                for name in under_test.RELEASE_BINARY_NAMES:
                    binary = root / name
                    binary.write_bytes((name + " release binary").encode())
                    output.add(binary, arcname="release/bin/" + name)
                    binaries[name] = {"sha256": under_test.hash_file(binary)}
            provenance = json.dumps(
                {
                    "distro_id": "release-build-host",
                    "build_id": "build_id",
                    "build_command": f"bazel build archive-dist-stripped {release_local_suffix()}",
                    "binaries": binaries,
                }
            )
            self.assertEqual(
                {name: binary["sha256"] for name, binary in binaries.items()},
                under_test.validate_release_binary_provenance_against_archive(
                    provenance, archive, "build_id"
                ),
            )
            binaries["mongos"]["sha256"] = "0" * 64
            with self.assertRaisesRegex(ValueError, "hash mismatch for mongos"):
                under_test.validate_release_binary_provenance_against_archive(
                    json.dumps({**json.loads(provenance), "binaries": binaries}),
                    archive,
                    "build_id",
                )

    def _package_container_runner(self):
        # Import the container runner without the script's network requests and argument parsing.
        source = workspace_file_path("buildscripts/package_test/package_test.py").read_text()
        runner = next(
            node
            for node in ast.parse(source).body
            if isinstance(node, ast.FunctionDef) and node.name == "run_test"
        )
        namespace = {
            "__file__": str(workspace_file_path("buildscripts/package_test/package_test.py")),
            "os": os,
            "Path": Path,
            "json": json,
            "shlex": shlex,
            "time": mock.Mock(time=mock.Mock(return_value=0)),
            "uuid": mock.Mock(uuid4=mock.Mock(return_value=types.SimpleNamespace(hex="test"))),
            "logging": mock.Mock(),
            "traceback": mock.Mock(),
            "Test": object,
            "ContainerRuntime": object,
            "ContainerError": RuntimeError,
            "Result": dict,
            "urlparse": mock.Mock(),
            "RHEL7_OS_NAMES": (),
            "build_os_setup_commands": mock.Mock(return_value=[]),
            "build_python_setup_commands": mock.Mock(return_value=[]),
            "build_package_test_internal_args": mock.Mock(return_value=[]),
            "join_commands": mock.Mock(return_value=""),
            "args": types.SimpleNamespace(skip_system_library_check=False),
            "get_image": mock.Mock(return_value="image"),
        }
        exec(
            compile(ast.Module(body=[runner], type_ignores=[]), "package_test.py", "exec"),
            namespace,
        )
        return namespace["run_test"]

    def test_package_container_receives_release_hashes_only_when_provenance_was_validated(self):
        run_test = self._package_container_runner()
        client = mock.Mock()
        client.run.return_value.logs.return_value = []
        client.run.return_value.wait.return_value = 1
        test = types.SimpleNamespace(
            name=lambda: "provenance",
            version="9.1",
            os_name="ubuntu2204",
            edition="org",
            package_manager="apt",
            update_command="update",
            install_command="install {}",
            base_packages=[],
            python_command="python3",
            packages_urls=[],
            package_kind="server",
        )
        for package_kind, hashes in (
            ("server", None),
            ("server", {"mongod": "0" * 64, "mongos": "1" * 64}),
            ("crypt_v1", None),
            ("crypt_v1", {"mongo_crypt_v1.so": "2" * 64}),
        ):
            with (
                self.subTest(package_kind=package_kind, hashes=hashes),
                mock.patch.dict(os.environ, {}, clear=True),
                mock.patch("os.makedirs"),
            ):
                test.release_binary_hashes = hashes
                test.package_kind = package_kind
                run_test(test, client)
                expected = (
                    {} if hashes is None else {"MONGO_RELEASE_BINARY_HASHES": json.dumps(hashes)}
                )
                self.assertEqual(expected, client.run.call_args.kwargs["environment"])
                client.run.return_value.remove.assert_called()

    def test_package_container_is_removed_after_runtime_failures(self):
        run_test = self._package_container_runner()
        test = types.SimpleNamespace(
            name=lambda: "cleanup",
            version="9.1",
            os_name="ubuntu2204",
            edition="org",
            package_manager="apt",
            update_command="update",
            install_command="install {}",
            base_packages=[],
            python_command="python3",
            packages_urls=[],
            package_kind="server",
            release_binary_hashes=None,
        )
        for failed_operation in ("logs", "wait", "remove"):
            with (
                self.subTest(operation=failed_operation),
                mock.patch.dict(os.environ, {}, clear=True),
                mock.patch("os.makedirs"),
            ):
                runtime = mock.Mock()
                container = runtime.run.return_value
                container.logs.return_value = []
                container.wait.return_value = 0
                getattr(container, failed_operation).side_effect = RuntimeError("container error")
                result = run_test(test, runtime)
                self.assertEqual("fail", result["status"])
                self.assertEqual(1, result["exit_code"])
                self.assertIn("container error", result["log_raw"])
                container.remove.assert_called_once()

    def test_branch_package_tests_keep_verified_crypt_hashes(self):
        source = workspace_file_path("buildscripts/package_test/package_test.py").read_text()
        construction = next(
            node
            for node in ast.walk(ast.parse(source))
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Name)
            and node.func.id == "Test"
            and any(keyword.arg == "release_binary_hashes" for keyword in node.keywords)
        )
        hashes = {"mongo_crypt_v1.so": "2" * 64}
        namespace = {
            "Test": types.SimpleNamespace,
            "args": types.SimpleNamespace(
                edition="enterprise", server_version="9.1", package_kind="crypt_v1"
            ),
            "test_os": "ubuntu2204",
            "urls": ["crypt.pkg"],
            "release_binary_hashes": hashes,
        }
        test = eval(compile(ast.Expression(construction), "package_test.py", "eval"), namespace)
        self.assertEqual(hashes, test.release_binary_hashes)

    def test_toolchain_provenance_checks_recorded_versions(self) -> None:
        toolchain = {
            "target_os": "linux",
            "target_arch": "aarch64",
            "toolchain_mode": "cross",
            "production_release": True,
            "compiler": "clang",
            "compiler_version": "19.1.7",
            "linker": "lld",
            "linker_version": "19.1.7",
        }
        under_test.validate_release_toolchain_provenance(json.dumps({"toolchain": toolchain}), True)
        for key in ("compiler", "compiler_version", "linker", "linker_version"):
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, key):
                under_test.validate_release_toolchain_provenance(
                    json.dumps({"toolchain": toolchain | {key: "unknown"}})
                )
        dev = toolchain | {"production_release": False, "compiler_version": "22.1.1"}
        under_test.validate_release_toolchain_provenance(json.dumps({"toolchain": dev}))
        with self.assertRaisesRegex(ValueError, "missing production"):
            under_test.validate_release_toolchain_provenance(json.dumps({"toolchain": dev}), True)
        for provenance in ({}, {"toolchain": None}, {"toolchain": {"production_release": "true"}}):
            with self.assertRaises(ValueError):
                under_test.validate_release_toolchain_provenance(json.dumps(provenance), True)
        under_test.validate_release_toolchain_provenance(
            json.dumps(
                {"distro_id": "release-windows-vsCurrent-large", "task_id": "windows-build"}
            ),
            True,
            build_task=types.SimpleNamespace(
                distro_id="release-windows-vsCurrent-large", task_id="windows-build"
            ),
        )

    def test_windows_exclusion_requires_independent_build_context(self) -> None:
        provenance = {"distro_id": "release-windows-vsCurrent-large", "task_id": "build"}
        with self.assertRaisesRegex(ValueError, "missing a toolchain"):
            under_test.validate_release_toolchain_provenance(json.dumps(provenance), True)
        linux_task = types.SimpleNamespace(distro_id="release-rhel93-arm64", task_id="build")
        with self.assertRaisesRegex(ValueError, "distro_id does not match"):
            under_test.validate_release_toolchain_provenance(
                json.dumps(provenance), True, build_task=linux_task
            )
        windows_task = types.SimpleNamespace(
            distro_id=provenance["distro_id"], task_id="other-build"
        )
        with self.assertRaisesRegex(ValueError, "task_id does not match"):
            under_test.validate_release_toolchain_provenance(
                json.dumps(provenance), True, build_task=windows_task
            )

    def test_patch_validation_uses_build_command_and_task_context(self) -> None:
        task = types.SimpleNamespace(task_id="build", distro_id="release-rhel93-arm64")
        artifacts = {
            "Build Command": "bazel build --config=public-release-local archive-dist-stripped",
            "Toolchain Provenance": json.dumps({"production_release": False}),
        }
        refetch = mock.Mock()
        with mock.patch.object(
            under_test,
            "fetch_task_artifact_text",
            side_effect=lambda task, name, retry: artifacts[name],
        ) as fetch:
            with self.assertRaisesRegex(ValueError, "missing production"):
                under_test.validate_task_toolchain_provenance(task, refetch)
            fetch.assert_has_calls(
                [
                    mock.call(task, "Build Command", refetch),
                    mock.call(task, "Toolchain Provenance", refetch),
                ]
            )
            artifacts["Build Command"] = "bazel build --config=opt archive-dist-stripped"
            under_test.validate_task_toolchain_provenance(task, refetch)
            with self.assertRaisesRegex(ValueError, "missing production"):
                under_test.validate_task_toolchain_provenance(
                    task, refetch, require_production=True
                )

    def test_windows_patch_does_not_fetch_missing_capture(self) -> None:
        for distro in (
            "windows-vsCurrent-large",
            "ubuntu2404-xlarge",
            "release-ubuntu2404-arm64-m8g-4xlarge",
        ):
            with (
                self.subTest(distro=distro),
                mock.patch.object(under_test, "fetch_task_artifact_text") as fetch,
            ):
                task = types.SimpleNamespace(
                    task_id="build", distro_id=distro, build_variant="enterprise-windows"
                )
                under_test.validate_task_toolchain_provenance(
                    task, mock.Mock(), require_production=True
                )
                fetch.assert_not_called()

    def test_cross_build_toolchain_exemption_uses_evergreen_task_variant(self) -> None:
        provenance = {
            "distro_id": "release-ubuntu2404-arm64-m8g-4xlarge",
            "task_id": "build",
            "build_variant": "enterprise-windows",
        }
        task = types.SimpleNamespace(
            distro_id=provenance["distro_id"], task_id="build", build_variant="enterprise-windows"
        )
        under_test.validate_release_toolchain_provenance(
            json.dumps(provenance), True, build_task=task
        )
        task.build_variant = "enterprise-ubuntu2404"
        with self.assertRaisesRegex(ValueError, "missing a toolchain"):
            under_test.validate_release_toolchain_provenance(
                json.dumps(provenance), True, build_task=task
            )

    def test_windows_cross_release_still_records_binary_hashes(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            command = root / "invocation"
            command.write_text(
                f"bazel build --config=public-release-local --config=windows-cross-x86_64 "
                f"archive-dist-stripped {release_local_suffix()}"
            )
            distro = "release-ubuntu2404-arm64-m8g-4xlarge"
            Path(f"{command}.distro_id").write_text(f"{distro}\n")
            archive_path = root / "binaries.zip"
            with zipfile.ZipFile(archive_path, "w") as archive:
                for name in under_test.RELEASE_BINARY_NAMES:
                    archive.writestr(f"bin/{name}.exe", f"{name} bytes")
            for variant in ("windows", "enterprise-windows"):
                with (
                    self.subTest(variant=variant),
                    mock.patch.dict(os.environ, {"build_variant": variant}),
                ):
                    provenance = under_test.make_release_binary_provenance(
                        command, archive_path, toolchain_provenance_file=root / "not-captured.json"
                    )
                    self.assertEqual(distro, provenance["distro_id"])
                    self.assertNotIn("toolchain", provenance)
                    under_test.validate_release_binary_provenance_against_archive(
                        json.dumps(provenance), archive_path
                    )

    def test_windows_binary_suffix_does_not_bypass_linux_toolchain_check(self) -> None:
        provenance = {
            "distro_id": "release-rhel93-arm64",
            "binaries": {"mongod": {"path": "bin/mongod.exe"}},
        }
        with self.assertRaisesRegex(ValueError, "missing a toolchain"):
            under_test.validate_release_toolchain_provenance(json.dumps(provenance), True)

    def test_production_build_command_requires_production_capture_without_test_flags(self) -> None:
        provenance = {
            "build_command": "bazel build --config=public-release-local archive-dist-stripped",
            "toolchain": {"production_release": False},
        }
        with self.assertRaisesRegex(ValueError, "missing production"):
            under_test.validate_release_toolchain_provenance(json.dumps(provenance))

    def test_text_artifact_fetch_retries_secondary_lag(self) -> None:
        task = types.SimpleNamespace(task_id="compile", display_name="package", artifacts=[])
        refreshed = types.SimpleNamespace(
            artifacts=[
                types.SimpleNamespace(name="Toolchain Provenance", url="https://example.com/tools")
            ]
        )
        refetch = mock.Mock(return_value=refreshed)
        response = mock.Mock(text='{"compiler_version":"19.1.7"}')
        with (
            mock.patch.object(under_test.time, "sleep"),
            mock.patch.object(under_test.requests, "get", return_value=response) as get,
        ):
            text = under_test.fetch_task_artifact_text(task, "Toolchain Provenance", refetch)
        self.assertEqual(response.text, text)
        refetch.assert_called_once_with()
        get.assert_called_once_with("https://example.com/tools", timeout=300)

    def test_release_provenance_includes_capture_and_rejects_stale_versions(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            command = root / "command"
            command.write_text(f"bazel build archive-dist-stripped {release_local_suffix()}")
            Path(f"{command}.distro_id").write_text("release-build-host")
            toolchain_file = root / "tools.json"
            captured = {"production_release": False, "compiler_version": "22.1.1"}
            toolchain_file.write_text(json.dumps(captured))
            with mock.patch.object(
                under_test,
                "hash_release_binaries_in_archive",
                return_value={"mongod": {"path": "bin/mongod"}},
            ):
                provenance = under_test.make_release_binary_provenance(
                    command, Path("unused"), toolchain_provenance_file=toolchain_file
                )
                self.assertEqual(captured, provenance["toolchain"])
                toolchain_file.write_text(
                    json.dumps(
                        captured
                        | {
                            "production_release": True,
                            "target_os": "linux",
                            "target_arch": "aarch64",
                        }
                    )
                )
                with self.assertRaises(RuntimeError):
                    under_test.make_release_binary_provenance(
                        command, Path("unused"), toolchain_provenance_file=toolchain_file
                    )
                toolchain_file.unlink()
                with self.assertRaises(FileNotFoundError):
                    under_test.make_release_binary_provenance(
                        command, Path("unused"), toolchain_provenance_file=toolchain_file
                    )

    def test_preserved_provenance_validates_its_original_execution_distro(self):
        from evergreen.task import Task

        api = mock.Mock()
        original = Task(
            {
                "task_id": "producer",
                "display_name": "package",
                "build_id": "build",
                "build_variant": "variant",
                "version_id": "version",
                "execution": 0,
                "distro_id": "release-original",
            },
            api,
        )
        latest = Task({**original.json, "execution": 1, "distro_id": "release-retry"}, api)
        api.task_by_id.return_value = original
        provenance = {
            "task_id": "producer",
            "task_name": "package",
            "build_id": "build",
            "build_variant": "variant",
            "version_id": "version",
            "execution": "0",
            "distro_id": "release-original",
        }
        under_test.validate_release_binary_provenance_identity(provenance, latest)
        api.task_by_id.assert_called_once_with("producer", execution=0)
        for distro_id in (None, "", "regular-build-host"):
            retry = Task({**latest.json, "distro_id": distro_id}, api)
            with self.subTest(distro_id=distro_id), self.assertRaisesRegex(ValueError, "distro"):
                under_test.validate_release_binary_provenance_identity(provenance, retry)
        for execution in (None, "", "invalid", "2", "-1", True):
            with self.subTest(execution=execution), self.assertRaisesRegex(ValueError, "execution"):
                under_test.validate_release_binary_provenance_identity(
                    {**provenance, "execution": execution}, latest
                )

    def test_provenance_identity_must_match_the_chain_producer(self):
        task = types.SimpleNamespace(
            task_id="producer",
            display_name="package",
            build_id="build",
            build_variant="variant",
            version_id="version",
            distro_id="release-host",
            execution=0,
        )
        provenance = {
            "task_id": task.task_id,
            "task_name": task.display_name,
            "build_id": task.build_id,
            "build_variant": task.build_variant,
            "version_id": task.version_id,
            "distro_id": task.distro_id,
            "execution": "0",
        }
        under_test.validate_release_binary_provenance_identity(provenance, task)
        for field in ("task_id", "task_name", "build_id", "build_variant", "version_id"):
            for value in (None, "", "wrong"):
                with (
                    self.subTest(field=field, value=value),
                    self.assertRaisesRegex(ValueError, field),
                ):
                    under_test.validate_release_binary_provenance_identity(
                        {**provenance, field: value}, task
                    )

    def test_task_chain_uses_dependency_ids_and_rejects_unrelated_same_name(self):
        producer = types.SimpleNamespace(
            task_id="producer",
            display_name="archive_dist_test",
            depends_on=[],
            build_id="build",
            build_variant="variant",
            version_id="version",
        )
        package = types.SimpleNamespace(
            task_id="package",
            display_name="package",
            depends_on=[{"id": "producer"}],
            build_id="build",
            build_variant="variant",
            version_id="version",
        )
        test_task = types.SimpleNamespace(
            task_id="test",
            display_name="test_packages",
            depends_on=[{"id": "package"}],
            build_id="build",
            build_variant="variant",
            version_id="version",
        )
        tasks = {task.task_id: task for task in (producer, package, test_task)}
        api = mock.Mock()
        api.task_by_id.side_effect = tasks.__getitem__
        chain = under_test.package_test_task_chain(api, "test", "build")
        self.assertIs(producer, under_test.find_build_task(chain, "archive_dist_test"))
        package.depends_on = []
        chain = under_test.package_test_task_chain(api, "test", "build")
        with self.assertRaisesRegex(RuntimeError, "Could not find"):
            under_test.find_build_task(chain, "archive_dist_test")
        for field in ("build_id", "build_variant", "version_id"):
            with self.subTest(field=field):
                original = getattr(package, field)
                setattr(package, field, "wrong")
                with self.assertRaisesRegex(ValueError, field):
                    under_test.package_test_task_chain(api, "test", "build")
                setattr(package, field, original)

    def test_toolchain_checks_select_the_actual_package_dependency(self):
        source = ast.parse(
            workspace_file_path("buildscripts/package_test/package_test.py").read_text()
        )
        helper = next(
            node
            for node in source.body
            if isinstance(node, ast.FunctionDef) and node.name == "_package_test_tasks"
        )
        selection = next(
            node
            for node in ast.walk(source)
            if isinstance(node, ast.If)
            and any(
                isinstance(statement, ast.Assign)
                and any(
                    isinstance(target, ast.Name) and target.id == "build_task_name"
                    for target in statement.targets
                )
                for statement in node.body
            )
        )
        identity = {"build_id": "build", "build_variant": "variant", "version_id": "version"}
        archive = types.SimpleNamespace(
            **identity, task_id="archive", display_name="archive_dist_test", depends_on=[]
        )
        package = types.SimpleNamespace(
            **identity, task_id="package", display_name="package", depends_on=[{"id": "archive"}]
        )
        test_task = types.SimpleNamespace(
            **identity, task_id="test", display_name="test_packages", depends_on=[{"id": "package"}]
        )
        api = mock.Mock()
        api.task_by_id.side_effect = {
            t.task_id: t for t in (test_task, package, archive)
        }.__getitem__
        api.tasks_by_build.return_value = [
            package,
            archive,
            types.SimpleNamespace(**vars(package) | {"task_id": "unrelated-package"}),
            types.SimpleNamespace(**vars(archive) | {"task_id": "unrelated-archive"}),
        ]
        for validate_release, expected in ((False, package), (True, archive)):
            with (
                self.subTest(validate_release=validate_release),
                mock.patch.dict(
                    os.environ, {"task_id": "test", "project": "mongodb-mongo-master-nightly"}
                ),
            ):
                namespace = {
                    "Any": under_test.Any,
                    "os": os,
                    "args": types.SimpleNamespace(
                        evg_build_id="build",
                        skip_release_binary_provenance_check=False,
                        evg_binary_provenance_task_name="package",
                        binary_provenance_file=None,
                    ),
                    "should_validate_provenance": validate_release,
                    "evergreen_conn": types.SimpleNamespace(get_evergreen_api=lambda: api),
                    "is_server_release_project": under_test.is_server_release_project,
                    "find_build_task": under_test.find_build_task,
                    "package_test_task_chain": under_test.package_test_task_chain,
                }
                exec(
                    compile(ast.Module([helper, selection], []), "package_test.py", "exec"),
                    namespace,
                )
                self.assertIs(expected, namespace["build_task"])
        api.tasks_by_build.assert_not_called()

    def test_task_chain_skips_shared_version_generation_and_handles_cycles(self):
        root = types.SimpleNamespace(
            task_id="test",
            display_name="test_packages",
            build_id="build",
            build_variant="variant",
            version_id="version",
            depends_on=[{"id": "package"}, {"id": "generator"}],
        )
        package = types.SimpleNamespace(
            task_id="package",
            display_name="package",
            build_id="build",
            build_variant="variant",
            version_id="version",
            depends_on=[{"id": "test"}],
        )
        generator = types.SimpleNamespace(
            task_id="generator",
            display_name="version_gen",
            build_id="shared-build",
            build_variant="generate-tasks-for-version",
            version_id="version",
            depends_on=[{"id": "unrelated"}],
        )
        api = mock.Mock()
        api.task_by_id.side_effect = {t.task_id: t for t in (root, package, generator)}.__getitem__
        self.assertEqual([root, package], under_test.package_test_task_chain(api, "test", "build"))
        for version_id in (None, "", "unrelated-version"):
            with self.subTest(version_id=version_id):
                generator.version_id = version_id
                with self.assertRaisesRegex(ValueError, "version_id"):
                    under_test.package_test_task_chain(api, "test", "build")
        with self.assertRaisesRegex(ValueError, "build_id"):
            under_test.package_test_task_chain(api, "test", "wrong")

    def test_missing_provenance_build_id_is_rejected_when_expected(self):
        for value in (None, ""):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "build_id"):
                under_test.validate_release_binary_provenance_hashes(
                    json.dumps({"build_id": value}), {}, expected_build_id="build"
                )

    def test_archive_fallback_checks_captured_distro_against_task(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            command = root / under_test.ARCHIVE_DIST_TEST_PROVENANCE_BUILD_COMMAND_PATH
            command.write_text(f"bazel build archive-dist-stripped {release_local_suffix()}")
            distro = Path(f"{command}.distro_id")
            distro.write_text("release-build-host\n")
            toolchain = root / under_test.TOOLCHAIN_PROVENANCE_PATH
            toolchain.write_text(
                json.dumps({"production_release": False, "compiler_version": "22.1.1"})
            )
            artifacts_path = root / "artifacts.tgz"
            with tarfile.open(artifacts_path, "w:gz") as artifacts:
                artifacts.add(command, f"src/{command.name}")
                artifacts.add(distro, f"src/{distro.name}")
                artifacts.add(toolchain, f"src/{toolchain.name}")
            task = types.SimpleNamespace(
                display_name="archive_dist_test",
                task_id="archive_task",
                distro_id="release-build-host",
            )
            with (
                mock.patch.object(
                    under_test, "fetch_task_artifact_to_file", return_value=artifacts_path
                ),
                mock.patch.object(under_test, "hash_release_binaries_in_archive", return_value={}),
            ):
                provenance = json.loads(
                    under_test.create_release_binary_provenance_from_archive_dist_test(
                        [task], "build", root
                    )
                )
                self.assertEqual(task.distro_id, provenance["distro_id"])
                self.assertEqual(task.task_id, provenance["task_id"])
                self.assertEqual("22.1.1", provenance["toolchain"]["compiler_version"])
                task.distro_id = "release-other"
                with self.assertRaisesRegex(ValueError, "distro_id does not match"):
                    under_test.create_release_binary_provenance_from_archive_dist_test(
                        [task], "build", root
                    )

    def test_provenance_distro_must_be_release_and_match_build_task(self) -> None:
        task = types.SimpleNamespace(task_id="build_task", distro_id="release-rhel93-arm64")
        provenance = {"task_id": task.task_id, "distro_id": task.distro_id}
        under_test.validate_release_binary_provenance_distro(provenance, task)
        for distro in (None, "", "rhel93-arm64", "release-other"):
            with self.subTest(distro=distro), self.assertRaises(ValueError):
                under_test.validate_release_binary_provenance_distro(
                    {**provenance, "distro_id": distro}, task
                )
        with self.assertRaisesRegex(ValueError, "task_id does not match"):
            under_test.validate_release_binary_provenance_distro(
                {**provenance, "task_id": "different_task"}, task
            )
        for distro in (None, "", "regular"):
            task.distro_id = distro
            with self.assertRaises(ValueError):
                under_test.validate_release_binary_provenance_distro(provenance, task)

    def test_provenance_uses_captured_build_distro(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            command = Path(temp_dir) / "invocation"
            command.write_text(f"bazel build archive-dist-stripped {release_local_suffix()}")
            Path(f"{command}.distro_id").write_text("release-build-host\n")
            with (
                mock.patch.dict(
                    os.environ, {"distro_id": "release-later-host", "version_id": "version"}
                ),
                mock.patch.object(under_test, "hash_release_binaries_in_archive", return_value={}),
            ):
                provenance = under_test.make_release_binary_provenance(command, Path("unused"))
            self.assertEqual("release-build-host", provenance["distro_id"])

    def test_macos_release_provenance_matches_linux_compile_dependency(self) -> None:
        identity = {"build_id": "build", "version_id": "version", "build_variant": "macos"}
        api = mock.Mock()
        producer = types.SimpleNamespace(
            **identity,
            task_id="linux-compile",
            display_name="build_macos_release_archives",
            distro_id="release-ubuntu2404-arm64-m8g-4xlarge",
            execution=1,
            depends_on=[],
        )
        archive = types.SimpleNamespace(
            **identity,
            task_id="mac-archive",
            display_name="archive_dist_test",
            distro_id="release-macos-15",
            depends_on=[{"id": producer.task_id}],
        )
        publisher = types.SimpleNamespace(
            **identity,
            task_id="mac-package",
            display_name="package",
            distro_id=archive.distro_id,
            depends_on=[{"id": archive.task_id}],
            _api=api,
        )
        tasks = {task.task_id: task for task in (producer, archive, publisher)}
        api.task_by_id.side_effect = lambda task_id: tasks[task_id]
        provenance = {
            "task_id": publisher.task_id,
            "distro_id": producer.distro_id,
            "compile_task": {"task_id": producer.task_id, "execution": 1},
        }
        under_test.validate_release_binary_provenance_distro(provenance, publisher)
        with self.assertRaisesRegex(ValueError, "does not match the publisher's dependency"):
            under_test.validate_release_binary_provenance_distro(
                {**provenance, "compile_task": {"task_id": "unrelated", "execution": 1}}, publisher
            )
        with self.assertRaisesRegex(ValueError, "does not match the publisher's dependency"):
            under_test.validate_release_binary_provenance_distro(
                {**provenance, "compile_task": {"task_id": producer.task_id, "execution": 2}},
                publisher,
            )
        producer.distro_id = "release-ubuntu2404-xlarge"
        with self.assertRaisesRegex(ValueError, "requires a Linux ARM64 release host"):
            under_test.validate_release_binary_provenance_distro(provenance, publisher)
            self.assertEqual("version", provenance["version_id"])

    def test_provenance_creation_rejects_missing_or_regular_captured_distro(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            command = Path(temp_dir) / "invocation"
            command.write_text(f"bazel build archive-dist-stripped {release_local_suffix()}")
            with self.assertRaisesRegex(ValueError, "distro"):
                under_test.make_release_binary_provenance(command, Path("unused"))
            Path(f"{command}.distro_id").write_text("regular-host\n")
            with self.assertRaisesRegex(ValueError, "distro"):
                under_test.make_release_binary_provenance(command, Path("unused"))

    def test_archive_provenance_extracts_dedicated_invocation(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            archive_path = temp_path / "artifacts.tgz"
            normal_invocation = temp_path / ".bazel_build_invocation"
            provenance_invocation = temp_path / ".bazel_provenance_build_invocation"
            normal_invocation.write_text("normal invocation")
            provenance_invocation.write_text("provenance invocation")

            with tarfile.open(archive_path, "w:gz") as archive:
                archive.add(normal_invocation, "src/.bazel_build_invocation")
                archive.add(
                    provenance_invocation,
                    "src/.bazel_provenance_build_invocation",
                )

            extracted = under_test.extract_file_from_tar_by_basename(
                archive_path,
                under_test.ARCHIVE_DIST_TEST_PROVENANCE_BUILD_COMMAND_PATH,
                temp_path,
            )

            self.assertEqual("provenance invocation", extracted.read_text())

    def test_release_branch_projects_are_detected(self) -> None:
        for project in (
            "mongodb-mongo-v9.0",
            "mongodb-mongo-v9.0-staging",
            "mongodb-mongo-v10.12",
            "mongodb-mongo-v10.12-staging",
        ):
            with self.subTest(project=project):
                self.assertTrue(under_test.is_release_branch_project(project))

    def test_non_release_branch_projects_are_not_detected(self) -> None:
        for project in (
            None,
            "",
            "mongodb-mongo-master",
            "mongodb-mongo-master-nightly",
            "mongodb-mongo-v9.0-staging-extra",
        ):
            with self.subTest(project=project):
                self.assertFalse(under_test.is_release_branch_project(project))

    def test_generator_bazel_version_matches_workspace_bazelversion(self):
        bazel_version = workspace_file_path(".bazelversion").read_text().strip()
        self.assertEqual(generate_bazel_spawn_pb2.MONGODB_BAZEL_VERSION, bazel_version)

    def test_valid_command_with_final_suffix_passes(self):
        under_test.validate_release_build_command(
            f"bazel build --config=evg archive-dist-stripped {release_local_suffix()}"
        )

    def test_valid_command_with_separate_config_value_passes(self):
        under_test.validate_release_build_command(
            f"bazel build --config public-release archive-dist-stripped {release_local_suffix()}"
        )

    def test_missing_suffix_fails(self):
        with self.assertRaisesRegex(ValueError, "required release-local safety suffix"):
            under_test.validate_release_build_command(
                "bazel build --config=evg archive-dist-stripped"
            )

    def test_same_flags_present_earlier_but_not_final_fails(self):
        with self.assertRaisesRegex(ValueError, "required release-local safety suffix"):
            under_test.validate_release_build_command(
                f"bazel build {release_local_suffix()} --keep_going archive-dist-stripped"
            )

    def test_target_before_suffix_passes(self):
        under_test.validate_release_build_command(
            f"bazel build archive-dist-stripped {release_local_suffix()}"
        )

    def test_later_remote_executor_override_fails(self):
        with self.assertRaisesRegex(ValueError, "required release-local safety suffix"):
            under_test.validate_release_build_command(
                f"bazel build {release_local_suffix()} "
                "--remote_executor=grpcs://example.invalid archive-dist-stripped"
            )

    def test_earlier_no_cache_removal_followed_by_final_no_cache_addition_passes(self):
        under_test.validate_release_build_command(
            "bazel build --modify_execution_info=.*=-no-cache "
            f"archive-dist-stripped {release_local_suffix()}"
        )

    def test_fetch_release_binary_provenance_selects_provenance_artifact(self):
        task = types.SimpleNamespace(
            display_name="package",
            task_id="task_id",
            build_id="build",
            build_variant="variant",
            version_id="version",
            artifacts=[
                types.SimpleNamespace(name="Binaries", url="https://example.invalid/binaries.tgz"),
                types.SimpleNamespace(
                    name="Release Binary Provenance",
                    url="https://example.invalid/provenance.json",
                ),
            ],
        )
        response = mock.Mock()
        task.distro_id = "release-build-host"
        task.execution = 0
        response.text = json.dumps(
            {
                "task_id": task.task_id,
                "task_name": task.display_name,
                "build_id": task.build_id,
                "build_variant": task.build_variant,
                "version_id": task.version_id,
                "distro_id": task.distro_id,
                "execution": "0",
            }
        )
        response.raise_for_status = mock.Mock()

        with mock.patch.object(under_test.requests, "get", return_value=response) as get_mock:
            provenance = under_test.fetch_release_binary_provenance_from_tasks([task], "package")

        self.assertEqual(response.text, provenance)
        get_mock.assert_called_once_with("https://example.invalid/provenance.json", timeout=300)
        response.raise_for_status.assert_called_once()

    def test_fetch_release_execution_log_selects_execution_log_artifact(self):
        task = types.SimpleNamespace(
            display_name="package",
            task_id="task_id",
            artifacts=[
                types.SimpleNamespace(
                    name="Release Execution Log",
                    url="https://example.invalid/release_execution_log.binpb.zst",
                ),
            ],
        )
        response = mock.Mock()
        response.iter_content.return_value = [b"log bytes"]
        response.raise_for_status = mock.Mock()

        with tempfile.TemporaryDirectory() as temp_dir:
            output_path = Path(temp_dir) / "release_execution_log.binpb.zst"
            with mock.patch.object(under_test.requests, "get", return_value=response) as get_mock:
                actual_path = under_test.fetch_release_execution_log_from_tasks(
                    [task], "package", output_path
                )

            self.assertEqual(output_path, actual_path)
            self.assertEqual(b"log bytes", output_path.read_bytes())

        get_mock.assert_called_once_with(
            "https://example.invalid/release_execution_log.binpb.zst", stream=True, timeout=300
        )
        response.raise_for_status.assert_called_once()

    def test_find_task_artifact_url_with_retry_returns_url_when_present(self) -> None:
        task = types.SimpleNamespace(
            display_name="package",
            task_id="task_id",
            artifacts=[
                types.SimpleNamespace(name="Packages", url="https://example.invalid/packages.tgz")
            ],
        )

        url = under_test.find_task_artifact_url_with_retry(
            task, "Packages", refetch_task=mock.Mock()
        )

        self.assertEqual("https://example.invalid/packages.tgz", url)

    def test_find_task_artifact_url_with_retry_refetches_until_artifact_appears(self) -> None:
        missing_task = types.SimpleNamespace(
            display_name="package", task_id="task_id", artifacts=[]
        )
        present_task = types.SimpleNamespace(
            display_name="package",
            task_id="task_id",
            artifacts=[
                types.SimpleNamespace(name="Packages", url="https://example.invalid/packages.tgz")
            ],
        )

        refetch_task = mock.Mock(side_effect=[present_task])
        with mock.patch.object(under_test.time, "sleep") as sleep_mock:
            url = under_test.find_task_artifact_url_with_retry(
                missing_task, "Packages", refetch_task=refetch_task
            )

        self.assertEqual("https://example.invalid/packages.tgz", url)
        refetch_task.assert_called_once_with()
        sleep_mock.assert_called_once()

    def test_find_task_artifact_url_with_retry_raises_after_exhausting_retries(self) -> None:
        missing_task = types.SimpleNamespace(
            display_name="package", task_id="task_id", artifacts=[]
        )
        refetch_task = mock.Mock(return_value=missing_task)

        with mock.patch.object(under_test.time, "sleep"):
            with self.assertRaisesRegex(RuntimeError, "Could not find 'Packages' artifact"):
                under_test.find_task_artifact_url_with_retry(
                    missing_task, "Packages", refetch_task=refetch_task
                )

        # The initial task is used for the first attempt, then refetched once
        # before each subsequent attempt except the last.
        self.assertEqual(under_test.NUM_ARTIFACT_URL_RETRIES - 1, refetch_task.call_count)

    def test_find_task_artifact_url_with_retry_raises_immediately_for_duplicate_artifacts(
        self,
    ) -> None:
        task = types.SimpleNamespace(
            display_name="package",
            task_id="task_id",
            artifacts=[
                types.SimpleNamespace(name="Packages", url="https://example.invalid/packages1.tgz"),
                types.SimpleNamespace(name="Packages", url="https://example.invalid/packages2.tgz"),
            ],
        )
        refetch_task = mock.Mock()

        with mock.patch.object(under_test.time, "sleep"):
            with self.assertRaisesRegex(RuntimeError, "Found multiple 'Packages' artifacts"):
                under_test.find_task_artifact_url_with_retry(
                    task, "Packages", refetch_task=refetch_task
                )

        # A duplicate artifact is a configuration error, not secondary lag, so
        # it must fail fast without retrying or refetching.
        refetch_task.assert_not_called()

    def test_compact_execution_log_with_local_runner_passes(self):
        summary = under_test.validate_compact_execution_log_bytes(
            compact_log_with_spawns(("linux-sandbox", False))
        )

        self.assertEqual(1, summary.spawn_count)
        self.assertEqual({"linux-sandbox": 1}, summary.runner_counts)

    def test_compact_execution_log_rejects_remote_runner(self):
        with self.assertRaisesRegex(ValueError, "remote execution/cache"):
            under_test.validate_compact_execution_log_bytes(
                compact_log_with_spawns(("remote", False))
            )

    def test_compact_execution_log_rejects_remote_cache_hit_runner(self):
        with self.assertRaisesRegex(ValueError, "remote execution/cache"):
            under_test.validate_compact_execution_log_bytes(
                compact_log_with_spawns(("remote cache hit", True))
            )

    def test_compact_execution_log_allows_disk_cache_hit_runner(self):
        summary = under_test.validate_compact_execution_log_bytes(
            compact_log_with_spawns(("disk cache hit", True))
        )

        self.assertEqual(1, summary.cache_hit_count)
        self.assertEqual({"disk cache hit": 1}, summary.runner_counts)

    def test_compact_execution_log_rejects_log_with_no_spawns(self):
        with self.assertRaisesRegex(ValueError, "contains no spawn entries"):
            under_test.validate_compact_execution_log_bytes(compact_log_with_spawns())

    def test_compact_execution_log_allows_empty_log_when_requested(self):
        summary = under_test.validate_compact_execution_log_bytes(
            compact_log_with_spawns(), allow_empty=True
        )

        self.assertEqual(0, summary.spawn_count)
        self.assertEqual({}, summary.runner_counts)

    def test_combined_execution_log_summaries_require_non_empty_total(self):
        empty_summary = under_test.validate_compact_execution_log_bytes(
            compact_log_with_spawns(), allow_empty=True
        )

        with self.assertRaisesRegex(ValueError, "contain no spawn entries"):
            under_test.combine_execution_log_validation_summaries([empty_summary])

    def test_combined_execution_log_summaries_add_counts(self):
        empty_summary = under_test.validate_compact_execution_log_bytes(
            compact_log_with_spawns(), allow_empty=True
        )
        local_summary = under_test.validate_compact_execution_log_bytes(
            compact_log_with_spawns(("linux-sandbox", False), ("disk cache hit", True))
        )

        summary = under_test.combine_execution_log_validation_summaries(
            [empty_summary, local_summary]
        )

        self.assertEqual(2, summary.spawn_count)
        self.assertEqual(1, summary.cache_hit_count)
        self.assertEqual({"disk cache hit": 1, "linux-sandbox": 1}, summary.runner_counts)

    def test_release_binary_provenance_validates_hashes_and_build_id(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            bin_dir = temp_path / "bin"
            bin_dir.mkdir()
            (bin_dir / "mongod").write_text("mongod bytes")
            (bin_dir / "mongos").write_text("mongos bytes")

            provenance = {
                "distro_id": "release-build-host",
                "build_id": "build_id",
                "build_command": f"bazel build archive-dist-stripped {release_local_suffix()}",
                "binaries": under_test.hash_release_binaries_in_directory(bin_dir),
            }

            under_test.validate_release_binary_provenance(
                json.dumps(provenance), bin_dir, expected_build_id="build_id"
            )

    def test_release_binary_provenance_accepts_windows_exe_binaries(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            bin_dir = temp_path / "bin"
            bin_dir.mkdir()
            (bin_dir / "mongod.exe").write_text("mongod bytes")
            (bin_dir / "mongos.exe").write_text("mongos bytes")

            provenance = {
                "distro_id": "release-build-host",
                "build_id": "build_id",
                "build_command": f"bazel build archive-dist-stripped {release_local_suffix()}",
                "binaries": under_test.hash_release_binaries_in_directory(bin_dir),
            }

            under_test.validate_release_binary_provenance(
                json.dumps(provenance), bin_dir, expected_build_id="build_id"
            )
            self.assertEqual("mongod.exe", Path(provenance["binaries"]["mongod"]["path"]).name)
            self.assertEqual("mongos.exe", Path(provenance["binaries"]["mongos"]["path"]).name)

    def test_release_binary_name_accepts_crypt_shared_library(self):
        for filename in (
            "mongodb/lib/mongo_crypt_v1.so",
            "mongodb/lib/mongo_crypt_v1.dylib",
            "mongodb/lib/mongo_crypt_v1.dll",
        ):
            with self.subTest(filename=filename):
                self.assertEqual(
                    "mongo_crypt_v1.so",
                    under_test.release_binary_name_from_path(
                        filename, under_test.CRYPT_RELEASE_BINARY_NAMES
                    ),
                )

    def test_release_binary_provenance_rejects_hash_mismatch(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            bin_dir = temp_path / "bin"
            bin_dir.mkdir()
            (bin_dir / "mongod").write_text("mongod bytes")
            (bin_dir / "mongos").write_text("mongos bytes")

            provenance = {
                "distro_id": "release-build-host",
                "build_command": f"bazel build archive-dist-stripped {release_local_suffix()}",
                "binaries": under_test.hash_release_binaries_in_directory(bin_dir),
            }
            (bin_dir / "mongod").write_text("different mongod bytes")

            with self.assertRaisesRegex(ValueError, "Release binary hash mismatch for mongod"):
                under_test.validate_release_binary_provenance(json.dumps(provenance), bin_dir)

    def test_release_binary_provenance_rejects_build_id_mismatch(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            bin_dir = temp_path / "bin"
            bin_dir.mkdir()
            (bin_dir / "mongod").write_text("mongod bytes")
            (bin_dir / "mongos").write_text("mongos bytes")

            provenance = {
                "distro_id": "release-build-host",
                "build_id": "other_build_id",
                "build_command": f"bazel build archive-dist-stripped {release_local_suffix()}",
                "binaries": under_test.hash_release_binaries_in_directory(bin_dir),
            }

            with self.assertRaisesRegex(ValueError, "build_id does not match"):
                under_test.validate_release_binary_provenance(
                    json.dumps(provenance), bin_dir, expected_build_id="build_id"
                )

    def test_make_release_binary_provenance_hashes_archive_binaries(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                f"bazel build archive-dist-stripped {release_local_suffix()}"
            )
            archive_path = temp_path / "dist.tgz"
            mongod = temp_path / "mongod"
            mongos = temp_path / "mongos"
            mongod.write_text("mongod bytes")
            mongos.write_text("mongos bytes")
            with tarfile.open(archive_path, "w:gz") as archive:
                archive.add(mongod, arcname="mongodb/bin/mongod")
                archive.add(mongos, arcname="mongodb/bin/mongos")

            provenance = under_test.make_release_binary_provenance(build_command_file, archive_path)

            self.assertEqual(
                under_test.hash_file(mongod), provenance["binaries"]["mongod"]["sha256"]
            )
            self.assertEqual(
                under_test.hash_file(mongos), provenance["binaries"]["mongos"]["sha256"]
            )

    def test_make_release_binary_provenance_hashes_zip_exe_binaries(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                f"bazel build archive-dist-stripped {release_local_suffix()}"
            )
            archive_path = temp_path / "dist.zip"
            mongod = temp_path / "mongod.exe"
            mongos = temp_path / "mongos.exe"
            mongod.write_text("mongod bytes")
            mongos.write_text("mongos bytes")
            with zipfile.ZipFile(archive_path, "w") as archive:
                archive.write(mongod, arcname="mongodb/bin/mongod.exe")
                archive.write(mongos, arcname="mongodb/bin/mongos.exe")

            provenance = under_test.make_release_binary_provenance(build_command_file, archive_path)

            self.assertEqual(
                under_test.hash_file(mongod), provenance["binaries"]["mongod"]["sha256"]
            )
            self.assertEqual(
                under_test.hash_file(mongos), provenance["binaries"]["mongos"]["sha256"]
            )
            self.assertEqual("mongodb/bin/mongod.exe", provenance["binaries"]["mongod"]["path"])
            self.assertEqual("mongodb/bin/mongos.exe", provenance["binaries"]["mongos"]["path"])

    def test_make_release_binary_provenance_hashes_crypt_archive_binary(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                f"bazel build archive-mongo_crypt-stripped {release_local_suffix()}"
            )
            archive_path = temp_path / "mongo_crypt.tgz"
            crypt_library = temp_path / "mongo_crypt_v1.so"
            crypt_library.write_text("crypt bytes")
            with tarfile.open(archive_path, "w:gz") as archive:
                archive.add(crypt_library, arcname="mongodb/lib/mongo_crypt_v1.so")

            provenance = under_test.make_release_binary_provenance(
                build_command_file, archive_path, under_test.CRYPT_RELEASE_BINARY_NAMES
            )

            self.assertEqual(
                under_test.hash_file(crypt_library),
                provenance["binaries"]["mongo_crypt_v1.so"]["sha256"],
            )

    def test_make_release_binary_provenance_hashes_crypt_dylib_archive_binary(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                f"bazel build archive-mongo_crypt-stripped {release_local_suffix()}"
            )
            archive_path = temp_path / "mongo_crypt.tgz"
            crypt_library = temp_path / "mongo_crypt_v1.dylib"
            crypt_library.write_text("crypt bytes")
            with tarfile.open(archive_path, "w:gz") as archive:
                archive.add(crypt_library, arcname="mongodb/lib/mongo_crypt_v1.dylib")

            provenance = under_test.make_release_binary_provenance(
                build_command_file, archive_path, under_test.CRYPT_RELEASE_BINARY_NAMES
            )

            self.assertEqual(
                under_test.hash_file(crypt_library),
                provenance["binaries"]["mongo_crypt_v1.so"]["sha256"],
            )
            self.assertEqual(
                "mongodb/lib/mongo_crypt_v1.dylib",
                provenance["binaries"]["mongo_crypt_v1.so"]["path"],
            )

    def test_make_release_binary_provenance_hashes_crypt_dll_zip_archive_binary(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                f"bazel build archive-mongo_crypt-stripped {release_local_suffix()}"
            )
            archive_path = temp_path / "mongo_crypt.zip"
            crypt_library = temp_path / "mongo_crypt_v1.dll"
            crypt_library.write_text("crypt bytes")
            with zipfile.ZipFile(archive_path, "w") as archive:
                archive.write(crypt_library, arcname="mongodb/bin/mongo_crypt_v1.dll")

            provenance = under_test.make_release_binary_provenance(
                build_command_file, archive_path, under_test.CRYPT_RELEASE_BINARY_NAMES
            )

            self.assertEqual(
                under_test.hash_file(crypt_library),
                provenance["binaries"]["mongo_crypt_v1.so"]["sha256"],
            )
            self.assertEqual(
                "mongodb/bin/mongo_crypt_v1.dll",
                provenance["binaries"]["mongo_crypt_v1.so"]["path"],
            )

    def test_release_binary_provenance_validates_against_archive(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            archive_path = temp_path / "mongo_crypt.tgz"
            crypt_library = temp_path / "mongo_crypt_v1.so"
            crypt_library.write_text("crypt bytes")
            with tarfile.open(archive_path, "w:gz") as archive:
                archive.add(crypt_library, arcname="mongodb/lib/mongo_crypt_v1.so")

            provenance = {
                "distro_id": "release-build-host",
                "build_id": "build_id",
                "build_command": f"bazel build archive-mongo_crypt-stripped {release_local_suffix()}",
                "binaries": under_test.hash_release_binaries_in_archive(
                    archive_path, under_test.CRYPT_RELEASE_BINARY_NAMES
                ),
            }

            under_test.validate_release_binary_provenance_against_archive(
                json.dumps(provenance),
                archive_path,
                expected_build_id="build_id",
                binary_names=under_test.CRYPT_RELEASE_BINARY_NAMES,
            )

    def test_create_provenance_file_rejects_missing_execution_log_file(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                f"bazel build archive-dist-stripped {release_local_suffix()}"
            )
            archive_path = temp_path / "dist.tgz"
            mongod = temp_path / "mongod"
            mongos = temp_path / "mongos"
            mongod.write_text("mongod bytes")
            mongos.write_text("mongos bytes")
            with tarfile.open(archive_path, "w:gz") as archive:
                archive.add(mongod, arcname="mongodb/bin/mongod")
                archive.add(mongos, arcname="mongodb/bin/mongos")

            with self.assertRaisesRegex(RuntimeError, "Release execution log file does not exist"):
                under_test.create_provenance_file(
                    build_command_file,
                    archive_path,
                    temp_path / "release_binary_provenance.json",
                    temp_path / "missing_execution_log.binpb.zst",
                )

    def test_create_provenance_file_skips_ordinary_patch_build(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                "bazel build --config=public-release archive-dist-stripped"
            )
            output_file = temp_path / "release_binary_provenance.json"
            output_file.write_text("stale provenance")

            with mock.patch.dict(
                "os.environ",
                {
                    "is_patch": "true",
                    "is_release": "false",
                    "task_name": "package",
                    "project": "mongodb-mongo-master-nightly",
                },
                clear=False,
            ):
                under_test.create_provenance_file(
                    build_command_file, temp_path / "missing-dist.tgz", output_file
                )

            self.assertFalse(output_file.exists())

    def test_create_provenance_file_can_skip_non_release_safe_build_command(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text("bazel build archive-mongo_crypt-stripped")
            output_file = temp_path / "release_binary_provenance.json"
            output_file.write_text("stale provenance")

            under_test.create_provenance_file(
                build_command_file,
                temp_path / "missing-crypt.tgz",
                output_file,
                binary_names=under_test.CRYPT_RELEASE_BINARY_NAMES,
                skip_if_build_command_not_release_safe=True,
            )

            self.assertFalse(output_file.exists())

    def test_nightly_release_patch_skips_local_execution_provenance(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            output_file = root / "release_binary_provenance.json"
            output_file.write_text("stale provenance")
            with mock.patch.dict(
                os.environ,
                {
                    "project": "mongodb-mongo-master-nightly",
                    "is_patch": "true",
                    "is_release": "true",
                },
            ):
                self.assertFalse(under_test.should_create_release_binary_provenance())
                under_test.create_provenance_file(
                    root / "missing-command",
                    root / "missing-archive",
                    output_file,
                    root / "missing-execution-log",
                )
            self.assertFalse(output_file.exists())

    def test_release_provenance_policy_across_projects(self) -> None:
        source = workspace_file_path("buildscripts/package_test/package_test.py").read_text()
        validation_function = next(
            node
            for node in ast.parse(source).body
            if isinstance(node, ast.FunctionDef)
            and node.name == "should_validate_package_build_provenance"
        )
        namespace = {
            "os": os,
            "logging": logging,
            "should_create_release_binary_provenance": under_test.should_create_release_binary_provenance,
        }
        exec(
            compile(
                ast.Module(body=[validation_function], type_ignores=[]), "package_test.py", "exec"
            ),
            namespace,
        )
        for project in ("mongodb-mongo-master-nightly", "mongodb-mongo-v9.0", "mongo-release"):
            for is_patch in ("true", "false"):
                for is_release in ("true", "false"):
                    with (
                        self.subTest(project=project, is_patch=is_patch, is_release=is_release),
                        mock.patch.dict(
                            os.environ,
                            {"project": project, "is_patch": is_patch, "is_release": is_release},
                        ),
                    ):
                        expected = is_patch != "true" or (
                            is_release != "false" and project != "mongodb-mongo-master-nightly"
                        )
                        self.assertEqual(
                            expected, under_test.should_create_release_binary_provenance()
                        )
                        self.assertEqual(
                            expected, namespace["should_validate_package_build_provenance"]()
                        )

    def test_nightly_package_creates_provenance_for_its_own_binaries(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            build_command_file = temp_path / "build_command.txt"
            Path(f"{build_command_file}.distro_id").write_text("release-build-host\n")
            build_command_file.write_text(
                f"bazel build archive-dist-stripped {release_local_suffix()}"
            )
            output_file = temp_path / "release_binary_provenance.json"
            output_file.write_text("stale provenance")
            archive_path = temp_path / "dist.tgz"
            with tarfile.open(archive_path, "w:gz") as archive:
                for name in under_test.RELEASE_BINARY_NAMES:
                    binary = temp_path / name
                    binary.write_bytes(f"nightly {name}".encode())
                    archive.add(binary, arcname=f"mongodb/bin/{name}")
            execution_log = temp_path / "release_execution_log.binpb"
            execution_log.write_bytes(compact_log_with_spawns(("local", False)))

            with mock.patch.dict(
                "os.environ",
                {
                    "is_patch": "false",
                    "is_release": "false",
                    "project": "mongodb-mongo-master-nightly",
                    "task_name": "package",
                },
                clear=False,
            ):
                under_test.create_provenance_file(
                    build_command_file, archive_path, output_file, execution_log
                )

            provenance = json.loads(output_file.read_text())
            self.assertEqual("package", provenance["task_name"])
            self.assertEqual("release-build-host", provenance["distro_id"])
            for name in under_test.RELEASE_BINARY_NAMES:
                self.assertEqual(
                    under_test.hash_file(temp_path / name), provenance["binaries"][name]["sha256"]
                )

    def test_archive_dist_test_can_create_provenance_outside_server_release_project(self):
        with mock.patch.dict(
            "os.environ",
            {
                "is_patch": "false",
                "is_release": "false",
                "project": "mongodb-mongo-master-nightly",
                "task_name": "archive_dist_test",
            },
            clear=False,
        ):
            self.assertTrue(under_test.should_create_release_binary_provenance())

    def test_package_task_can_create_provenance_in_server_release_project(self):
        with mock.patch.dict(
            "os.environ",
            {
                "is_patch": "false",
                "is_release": "false",
                "project": "mongo-release",
                "task_name": "package",
            },
            clear=False,
        ):
            self.assertTrue(under_test.should_create_release_binary_provenance())

    def test_package_task_can_create_provenance_in_prefixed_server_release_project(self):
        for project in ("mongo-release-v8.0", "mongo-release-testing"):
            with self.subTest(project=project):
                with mock.patch.dict(
                    "os.environ",
                    {
                        "is_patch": "false",
                        "is_release": "false",
                        "project": project,
                        "task_name": "package",
                    },
                    clear=False,
                ):
                    self.assertTrue(under_test.should_create_release_binary_provenance())


if __name__ == "__main__":
    unittest.main()
