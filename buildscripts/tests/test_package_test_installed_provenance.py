"""Verify installed release hashes without importing the container-only package test script."""

import ast
import hashlib
import io
import json
import logging
import os
import pathlib
import tempfile
import time
import types
import unittest
import uuid
from pathlib import Path
from unittest import mock

from buildscripts import package_test_installed_provenance as under_test


def workspace_file_path(relative_path: str) -> Path:
    test_srcdir = os.environ.get("TEST_SRCDIR")
    test_workspace = os.environ.get("TEST_WORKSPACE")
    if test_srcdir and test_workspace:
        candidate = Path(test_srcdir) / test_workspace / relative_path
        if candidate.exists():
            return candidate
    return Path(__file__).resolve().parents[2] / relative_path


class PackageTestInstalledProvenanceTest(unittest.TestCase):
    def test_installed_release_binaries_match_archive_hashes(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            binary_dir = pathlib.Path(temporary_directory)
            hashes = {}
            for name in ("mongod", "mongos"):
                contents = (name + " release binary").encode()
                (binary_dir / name).write_bytes(contents)
                hashes[name] = hashlib.sha256(contents).hexdigest()

            under_test.validate_installed_release_binaries(hashes, binary_dir)
            for name in hashes:
                with self.subTest(binary=name):
                    original = (binary_dir / name).read_bytes()
                    (binary_dir / name).write_bytes(original + b"changed metadata")
                    with self.assertRaisesRegex(ValueError, "hash mismatch for " + name):
                        under_test.validate_installed_release_binaries(hashes, binary_dir)
                    (binary_dir / name).write_bytes(original)

    def test_installed_release_binaries_accept_custom_binary_names(self):
        for names in (("mongod",), ("mongos",), ("mongod", "mongos", "mongocryptd")):
            with (
                self.subTest(names=names),
                tempfile.TemporaryDirectory() as temporary_directory,
            ):
                binary_dir = pathlib.Path(temporary_directory)
                hashes = {}
                for name in names:
                    contents = (name + " release binary").encode()
                    (binary_dir / name).write_bytes(contents)
                    hashes[name] = hashlib.sha256(contents).hexdigest()

                under_test.validate_installed_release_binaries(hashes, binary_dir)
                changed_binary = names[-1]
                with (binary_dir / changed_binary).open("ab") as binary:
                    binary.write(b"changed metadata")
                with self.assertRaisesRegex(ValueError, "hash mismatch for " + changed_binary):
                    under_test.validate_installed_release_binaries(hashes, binary_dir)

    def test_installed_release_binaries_require_nonempty_hashes(self):
        with self.assertRaisesRegex(ValueError, "at least one binary hash"):
            under_test.validate_installed_release_binaries({})

    def test_installed_release_binaries_match_custom_names_case_insensitively(self):
        for filename in ("mongod", "mongos", "mongo_crypt_v1.so", "CustomBinary"):
            with (
                self.subTest(filename=filename),
                tempfile.TemporaryDirectory() as temporary_directory,
            ):
                binary_dir = pathlib.Path(temporary_directory)
                binary = binary_dir / filename
                contents = b"finalized release binary"
                binary.write_bytes(contents)
                selected_name = filename.swapcase()
                hashes = {selected_name: hashlib.sha256(contents).hexdigest()}
                under_test.validate_installed_release_binaries(hashes, binary_dir)

                binary.write_bytes(contents + b"modified")
                with self.assertRaisesRegex(ValueError, "hash mismatch for " + selected_name):
                    under_test.validate_installed_release_binaries(hashes, binary_dir)

    def test_installed_release_binaries_reject_ambiguous_case_insensitive_match(self) -> None:
        # Model directory entries explicitly so this also runs on Windows.
        contents = b"finalized release binary"
        expected_hash = hashlib.sha256(contents).hexdigest()
        for selected_name in ("mongod", "MongoD", "MONGOD"):
            for exact_path_exists in (False, True):
                with self.subTest(selected_name=selected_name, exact_path_exists=exact_path_exists):
                    binary_dir = mock.MagicMock(spec=pathlib.Path)
                    exact_path = binary_dir.__truediv__.return_value
                    exact_path.exists.return_value = exact_path_exists
                    exact_path.open.return_value = io.BytesIO(contents)
                    entries = []
                    for filename in ("mongod", "MongoD"):
                        entry = mock.Mock(spec=pathlib.Path)
                        entry.name = filename
                        entry.is_file.return_value = True
                        entries.append(entry)
                    binary_dir.iterdir.return_value = entries
                    with self.assertRaisesRegex(
                        ValueError, "Ambiguous installed release binary name"
                    ):
                        under_test.validate_installed_release_binaries(
                            {selected_name: expected_hash}, binary_dir
                        )
                    exact_path.open.assert_not_called()
                    for entry in entries:
                        entry.open.assert_not_called()

    def test_installed_release_binaries_reject_missing_binary(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            with self.assertRaises(FileNotFoundError):
                under_test.validate_installed_release_binaries(
                    {"mongod": "0" * 64, "mongos": "0" * 64}, pathlib.Path(temporary_directory)
                )

    def test_container_receives_verified_package_hashes(self):
        source = workspace_file_path("buildscripts/package_test.py")
        tree = ast.parse(source.read_text())
        run_test = next(
            node
            for node in tree.body
            if isinstance(node, ast.FunctionDef) and node.name == "run_test"
        )
        namespace = {
            "Test": object,
            "DockerClient": object,
            "Result": dict,
            "Tuple": tuple,
            "List": list,
            "urlparse": mock.Mock(),
            "Path": Path,
            "time": time,
            "uuid": uuid,
            "logging": mock.Mock(),
            "os": os,
            "json": json,
            "__file__": str(source),
            "get_image": mock.Mock(return_value="image"),
            "build_python_setup_commands": lambda command: [],
            "join_commands": lambda commands, sep=" && ": sep.join(commands),
            "docker": types.SimpleNamespace(errors=types.SimpleNamespace(APIError=RuntimeError)),
        }
        exec(compile(ast.Module(body=[run_test], type_ignores=[]), str(source), "exec"), namespace)
        for hashes in (None, {"mongod": "a", "mongos": "b"}):
            test = types.SimpleNamespace(
                os_name="ubuntu2204",
                base_packages=[],
                packages_urls=[],
                release_binary_hashes=hashes,
                update_command="update",
                install_command="install {}",
                python_command="python3",
                version="8.0",
                name=lambda: "provenance",
            )
            client = mock.Mock()
            client.containers.run.return_value.logs.return_value = []
            client.containers.run.return_value.wait.return_value = {"StatusCode": 0}
            with (
                mock.patch.object(os, "makedirs"),
                mock.patch.dict(
                    os.environ, {"custom_ld_library_path": "", "mongo_openssl_root": ""}
                ),
            ):
                namespace["run_test"](test, client)
            environment = client.containers.run.call_args.kwargs["environment"]
            self.assertEqual(
                {} if hashes is None else {"MONGO_RELEASE_BINARY_HASHES": json.dumps(hashes)},
                environment,
            )

    def test_package_validation_precedes_server_start(self):
        source = workspace_file_path("buildscripts/package_test_internal.py")
        tree = ast.parse(source.read_text())
        start = next(
            i
            for i, node in enumerate(tree.body)
            if isinstance(node, ast.Assign)
            and any(
                isinstance(target, ast.Name) and target.id == "package_urls"
                for target in node.targets
            )
        )
        pipeline = compile(ast.Module(body=tree.body[start:], type_ignores=[]), str(source), "exec")
        calls = []
        namespace = {
            "sys": types.SimpleNamespace(argv=["script", "log", "packages"], exit=mock.Mock()),
            "os": os,
            "json": json,
            "logging": mock.Mock(),
            "download_extract_all_packages": lambda urls: ["server.deb", "mongos.deb"],
            "run_and_log": lambda *args, **kwargs: types.SimpleNamespace(returncode=0),
            "run_apt_test": lambda **kwargs: calls.append("install"),
            "get_test_args": lambda *args: {},
            "validate_installed_release_binaries": lambda hashes: calls.append("validate"),
        }
        for name in (
            "setup",
            "install_fake_systemd",
            "test_start",
            "test_install_is_complete",
            "test_ulimits_correct",
            "test_restart",
            "test_stop",
            "test_install_compass",
            "test_uninstall",
            "test_uninstall_is_complete",
        ):
            namespace[name] = mock.Mock()
        with mock.patch.dict(os.environ, {"MONGO_RELEASE_BINARY_HASHES": "{}"}):
            exec(pipeline, namespace)
            self.assertEqual(["install", "validate"], calls)
            namespace["test_start"].assert_called_once()
            namespace["test_start"].reset_mock()
            namespace["validate_installed_release_binaries"] = mock.Mock(
                side_effect=ValueError("mismatch")
            )
            with self.assertRaisesRegex(ValueError, "mismatch"):
                exec(pipeline, namespace)
            namespace["test_start"].assert_not_called()

    def test_branch_package_tests_keep_verified_hashes(self):
        source = workspace_file_path("buildscripts/package_test.py").read_text()
        construction = next(
            node
            for node in ast.walk(ast.parse(source))
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Name)
            and node.func.id == "Test"
            and any(keyword.arg == "release_binary_hashes" for keyword in node.keywords)
        )
        hashes = {"mongod": "2" * 64, "mongos": "3" * 64}
        namespace = {
            "Test": types.SimpleNamespace,
            "args": types.SimpleNamespace(edition="enterprise", server_version="8.0"),
            "test_os": "ubuntu2204",
            "urls": ["server.pkg"],
            "release_binary_hashes": hashes,
        }
        # Execute only the constructor, avoiding the script's network requests.
        assignment = ast.Assign(targets=[ast.Name(id="test", ctx=ast.Store())], value=construction)
        module = ast.fix_missing_locations(ast.Module(body=[assignment], type_ignores=[]))
        exec(compile(module, "package_test.py", "exec"), namespace)
        self.assertEqual(hashes, namespace["test"].release_binary_hashes)
