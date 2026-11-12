"""Verify installed release hashes without importing the container-only package test script."""
import ast
import hashlib
import io
import os
import pathlib
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock
from buildscripts import package_test_installed_provenance as under_test


def workspace_file_path(relative_path: str) -> Path:
    test_srcdir = os.environ.get('TEST_SRCDIR')
    test_workspace = os.environ.get('TEST_WORKSPACE')
    if test_srcdir and test_workspace:
        candidate = Path(test_srcdir) / test_workspace / relative_path
        if candidate.exists():
            return candidate
    return Path(__file__).resolve().parents[2] / relative_path


class PackageTestInstalledProvenanceTest(unittest.TestCase):
    def test_installed_hashes_match_archive(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            binary_dir = pathlib.Path(temporary_directory)
            hashes = {}
            for name in ('mongod', 'mongos'):
                contents = (name + ' release binary').encode()
                (binary_dir / name).write_bytes(contents)
                hashes[name] = hashlib.sha256(contents).hexdigest()
            under_test.validate_installed_release_binaries(hashes, binary_dir)
            for name in hashes:
                with self.subTest(binary=name):
                    original = (binary_dir / name).read_bytes()
                    (binary_dir / name).write_bytes(original + b'changed metadata')
                    with self.assertRaisesRegex(ValueError, 'hash mismatch for ' + name):
                        under_test.validate_installed_release_binaries(hashes, binary_dir)
                    (binary_dir / name).write_bytes(original)

    def test_installed_hashes_accept_custom_names(self):
        for names in (('mongod', ), ('mongos', ), ('mongod', 'mongos', 'mongocryptd')):
            with self.subTest(names=names), tempfile.TemporaryDirectory() as temporary_directory:
                binary_dir = pathlib.Path(temporary_directory)
                hashes = {}
                for name in names:
                    contents = (name + ' release binary').encode()
                    (binary_dir / name).write_bytes(contents)
                    hashes[name] = hashlib.sha256(contents).hexdigest()
                under_test.validate_installed_release_binaries(hashes, binary_dir)
                changed_binary = names[-1]
                with (binary_dir / changed_binary).open('ab') as binary:
                    binary.write(b'changed metadata')
                with self.assertRaisesRegex(ValueError, 'hash mismatch for ' + changed_binary):
                    under_test.validate_installed_release_binaries(hashes, binary_dir)

    def test_installed_hashes_require_nonempty(self):
        with self.assertRaisesRegex(ValueError, 'at least one binary hash'):
            under_test.validate_installed_release_binaries({})

    def test_installed_hashes_match_case_insensitively(self):
        for filename in ('mongod', 'mongos', 'mongo_crypt_v1.so', 'CustomBinary'):
            with self.subTest(
                    filename=filename), tempfile.TemporaryDirectory() as temporary_directory:
                binary_dir = pathlib.Path(temporary_directory)
                binary = binary_dir / filename
                contents = b'finalized release binary'
                binary.write_bytes(contents)
                selected_name = filename.swapcase()
                hashes = {selected_name: hashlib.sha256(contents).hexdigest()}
                under_test.validate_installed_release_binaries(hashes, binary_dir)
                binary.write_bytes(contents + b'modified')
                with self.assertRaisesRegex(ValueError, 'hash mismatch for ' + selected_name):
                    under_test.validate_installed_release_binaries(hashes, binary_dir)

    def test_installed_hashes_reject_ambiguous_names(self) -> None:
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
                    with self.assertRaisesRegex(ValueError,
                                                "Ambiguous installed release binary name"):
                        under_test.validate_installed_release_binaries(
                            {selected_name: expected_hash}, binary_dir)
                    exact_path.open.assert_not_called()
                    for entry in entries:
                        entry.open.assert_not_called()

    def test_installed_hashes_reject_missing_binary(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            with self.assertRaises(FileNotFoundError):
                under_test.validate_installed_release_binaries(
                    {'mongod': '0' * 64, 'mongos': '0' * 64}, pathlib.Path(temporary_directory))

    def test_branch_package_tests_keep_verified_hashes(self):
        source = workspace_file_path('buildscripts/package_test.py').read_text()
        construction = next(
            (node for node in ast.walk(ast.parse(source))
             if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and (
                 node.func.id == 'Test') and any((keyword.arg == 'release_binary_hashes'
                                                  for keyword in node.keywords))))
        hashes = {'mongod': '2' * 64, 'mongos': '3' * 64}
        namespace = {
            'Test': types.SimpleNamespace, 'args': types.SimpleNamespace(
                edition='enterprise', server_version='7.0'), 'test_os': 'ubuntu2204',
            'urls': ['server.pkg'], 'release_binary_hashes': hashes
        }
        # Execute only the constructor, avoiding the script's network requests.
        assignment = ast.Assign(targets=[ast.Name(id="test", ctx=ast.Store())], value=construction)
        module = ast.fix_missing_locations(ast.Module(body=[assignment], type_ignores=[]))
        exec(compile(module, "package_test.py", "exec"), namespace)
        self.assertEqual(hashes, namespace["test"].release_binary_hashes)
