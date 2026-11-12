"""Regression coverage for SCons release binary provenance."""

import json
import io
import ast
import logging
import os
import tarfile
import tempfile
import types
import unittest
import zipfile
import time
import uuid
from pathlib import Path
from unittest import mock

from buildscripts import package_test_provenance as under_test
from buildscripts.package_test_installed_provenance import validate_installed_release_binaries


class PackageTestProvenanceTest(unittest.TestCase):
    def setUp(self):
        env = mock.patch.dict(
            os.environ, {
                'is_patch': 'false', 'is_release': 'false', 'push_bucket': 'downloads.mongodb.org',
                'compiling_for_test': ''
            })
        env.start()
        self.addCleanup(env.stop)
        self.temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp_dir.cleanup)
        self.root = Path(self.temp_dir.name)
        self.command = self.root / '.scons_provenance_build_invocation'
        self.archive = self.root / 'dist.tgz'
        self.bin_dir = self.root / 'bin'
        self.bin_dir.mkdir()
        for name in under_test.RELEASE_BINARY_NAMES:
            (self.bin_dir / name).write_bytes(name.encode())
        with tarfile.open(self.archive, 'w:gz') as archive:
            for binary in self.bin_dir.iterdir():
                archive.add(binary, arcname=f'mongodb/bin/{binary.name}')
        self.build_args = [
            'env', 'SCONSFLAGS=', 'python', './buildscripts/scons.py', 'archive-dist', '--release',
            '--cache-disable', 'CCACHE=', 'ICECC='
        ]

    def record(self):
        under_test.capture_build_invocation(
            self.command, self.build_args, {
                'build_id': 'build', 'task_id': 'compile', 'distro_id': 'release-build-host',
                'revision': 'rev'
            })

    def test_requires_release_and_final_safety_flags(self):
        under_test.validate_release_build_command(' '.join(self.build_args))
        for command in ('python buildscripts/scons.py archive-dist --release',
                        'python buildscripts/scons.py archive-dist --cache-disable CCACHE= ICECC=',
                        'python buildscripts/scons.py --release -- --cache-disable CCACHE= ICECC=',
                        'bazel build archive-dist --release --cache-disable CCACHE= ICECC=',
                        ' '.join(self.build_args + ['CCACHE=ccache'])):
            with self.subTest(command=command), self.assertRaises(ValueError):
                under_test.validate_release_build_command(command)
        for args in (self.build_args[:-3], [arg for arg in self.build_args if arg != '--release'],
                     self.build_args[:4] + ['--'] + self.build_args[4:]):
            with self.subTest(args=args), self.assertRaises(ValueError):
                under_test.validate_release_build_command(' '.join(args))

    def test_capture_preserves_args_and_primary_metadata(self):
        self.build_args.insert(4, 'PKGDIR=directory with spaces')
        self.build_args.insert(2, 'DEVELOPER_DIR=/Applications/Xcode with spaces.app')
        self.record()
        with mock.patch.dict(os.environ, {'task_id': 'later', 'distro_id': 'later-host'}):
            provenance = under_test.make_release_binary_provenance(self.command, self.archive)
        self.assertEqual('compile', provenance['task_id'])
        self.assertEqual('release-build-host', provenance['distro_id'])
        self.assertIn("'PKGDIR=directory with spaces'", provenance['build_command'])
        self.assertEqual({'SCONSFLAGS': '', 'DEVELOPER_DIR': '/Applications/Xcode with spaces.app'},
                         provenance['build_environment'])

    def test_environment_options_cannot_bypass_capture(self):
        for prefix in (['env'], ['env', 'SCONSFLAGS=--cache-enable'], ['env', '-i'],
                       ['env', 'SCONSFLAGS=', 'bash', '-c']):
            with self.subTest(prefix=prefix), self.assertRaises(ValueError):
                under_test.capture_build_invocation(self.command, prefix + self.build_args[2:])
        self.record()
        provenance = under_test.make_release_binary_provenance(self.command, self.archive)
        provenance['build_environment'] = {'DEVELOPER_DIR': 'different'}
        with self.assertRaisesRegex(ValueError, 'build_environment does not match'):
            under_test.validate_release_binary_provenance(json.dumps(provenance), self.bin_dir)

    def test_installed_binaries_match_archive_provenance(self):
        hashes = {
            name: value['sha256']
            for name, value in under_test.hash_release_binaries_in_archive(self.archive).items()
        }
        validate_installed_release_binaries(hashes, self.bin_dir)
        (self.bin_dir / 'mongod').write_bytes(b'tampered package binary')
        with self.assertRaisesRegex(ValueError, 'hash mismatch for mongod'):
            validate_installed_release_binaries(hashes, self.bin_dir)
        (self.bin_dir / 'mongod').unlink()
        with self.assertRaises(FileNotFoundError):
            validate_installed_release_binaries(hashes, self.bin_dir)
        with self.assertRaises(ValueError):
            validate_installed_release_binaries({}, self.bin_dir)

    def test_archive_duplicate_binaries_are_rejected(self):
        self.record()
        provenance = json.dumps(
            under_test.make_release_binary_provenance(self.command, self.archive))
        for kind in ('tar', 'zip'):
            for decoy in ('mongodb/bin/mongod', 'decoy/mongod', 'decoy/MONGOD.exe'):
                with self.subTest(kind=kind, decoy=decoy):
                    archive_path = self.root / ('decoys.' + kind)
                    entries = [('mongodb/bin/mongod', b'tampered'), ('mongodb/bin/mongos',
                                                                     b'mongos'), (decoy, b'mongod')]
                    if kind == 'tar':
                        with tarfile.open(archive_path, 'w') as archive:
                            for name, data in entries:
                                member = tarfile.TarInfo(name)
                                member.size = len(data)
                                archive.addfile(member, io.BytesIO(data))
                    else:
                        with zipfile.ZipFile(archive_path, 'w') as archive:
                            for name, data in entries:
                                archive.writestr(name, data)
                    with self.assertRaisesRegex(ValueError, 'Duplicate release binary'):
                        under_test.make_release_binary_provenance(self.command, archive_path)
                    with self.assertRaisesRegex(ValueError, 'Duplicate release binary'):
                        under_test.validate_release_binary_provenance_against_archive(
                            provenance, archive_path)

    def test_nonregular_archive_binaries_are_rejected(self):
        archive_path = self.root / 'link.tar'
        with tarfile.open(archive_path, 'w') as archive:
            member = tarfile.TarInfo('mongodb/bin/mongod')
            member.type = tarfile.SYMTYPE
            member.linkname = 'decoy/mongod'
            archive.addfile(member)
        with self.assertRaisesRegex(ValueError, 'regular file'):
            under_test.hash_release_binaries_in_archive(archive_path)

    def test_container_receives_verified_package_hashes(self):
        source = Path(__file__).resolve().parents[1] / 'package_test.py'
        tree = ast.parse(source.read_text())
        run_test = next(
            node for node in tree.body
            if isinstance(node, ast.FunctionDef) and node.name == 'run_test')
        namespace = {
            'Test': object, 'DockerClient': object, 'Result': dict, 'Tuple': tuple, 'List': list,
            'Path': Path, 'time': time, 'uuid': uuid, 'logging': logging, 'os': os, 'json':
                json, '__file__': str(source), 'get_image': mock.Mock(return_value='image'),
            'build_python_setup_commands': lambda command: [],
            'join_commands': lambda commands, sep=' && ': sep.join(commands), 'docker':
                types.SimpleNamespace(errors=types.SimpleNamespace(APIError=RuntimeError))
        }
        exec(compile(ast.Module(body=[run_test], type_ignores=[]), str(source), 'exec'), namespace)
        for hashes in (None, {'mongod': 'a', 'mongos': 'b'}):
            test = types.SimpleNamespace(os_name='ubuntu2204', base_packages=[], packages_urls=[],
                                         release_binary_hashes=hashes, update_command='update',
                                         install_command='install {}', python_command='python3',
                                         version='7.0', name=lambda: 'provenance')
            client = mock.Mock()
            client.containers.run.return_value.logs.return_value = []
            client.containers.run.return_value.wait.return_value = {'StatusCode': 0}
            with mock.patch.object(os, 'makedirs'), mock.patch.dict(
                    os.environ, {'custom_ld_library_path': '', 'mongo_openssl_root': ''}):
                namespace['run_test'](test, client)
            environment = client.containers.run.call_args.kwargs['environment']
            self.assertEqual(
                {} if hashes is None else {'MONGO_RELEASE_BINARY_HASHES': json.dumps(hashes)},
                environment)

    def test_package_validation_precedes_server_start(self):
        source = Path(__file__).resolve().parents[1] / 'package_test_internal.py'
        tree = ast.parse(source.read_text())
        start = next(i for i, node in enumerate(tree.body) if isinstance(node, ast.Assign) and any(
            isinstance(target, ast.Name) and target.id == 'package_urls'
            for target in node.targets))
        pipeline = compile(ast.Module(body=tree.body[start:], type_ignores=[]), str(source), 'exec')
        calls = []
        namespace = {
            'sys': types.SimpleNamespace(
                argv=['script', 'log',
                      'packages'], exit=mock.Mock()), 'os': os, 'json': json, 'logging': logging,
            'download_extract_all_packages': lambda urls: ['server.deb', 'mongos.deb'],
            'run_and_log': lambda *args, **kwargs: types.SimpleNamespace(returncode=0),
            'run_apt_test': lambda **kwargs: calls.append('install'),
            'get_test_args': lambda *args: {},
            'validate_installed_release_binaries': lambda hashes: calls.append('validate')
        }
        for name in ('setup', 'install_fake_systemd', 'test_start', 'test_install_is_complete',
                     'test_ulimits_correct', 'test_restart', 'test_stop', 'test_install_compass',
                     'test_uninstall', 'test_uninstall_is_complete'):
            namespace[name] = mock.Mock()
        with mock.patch.dict(os.environ, {'MONGO_RELEASE_BINARY_HASHES': '{}'}):
            exec(pipeline, namespace)
            self.assertEqual(['install', 'validate'], calls)
            namespace['test_start'].assert_called_once()
            namespace['test_start'].reset_mock()
            namespace['validate_installed_release_binaries'] = mock.Mock(
                side_effect=ValueError('mismatch'))
            with self.assertRaisesRegex(ValueError, 'mismatch'):
                exec(pipeline, namespace)
            namespace['test_start'].assert_not_called()

    def test_archive_validation_returns_verified_hashes(self):
        self.record()
        provenance = json.dumps(
            under_test.make_release_binary_provenance(self.command, self.archive))
        expected = {
            name: value['sha256']
            for name, value in under_test.hash_release_binaries_in_archive(self.archive).items()
        }
        self.assertEqual(
            expected,
            under_test.validate_release_binary_provenance_against_archive(
                provenance, self.archive, 'build'))
        self.assertEqual({'mongod': expected['mongod']},
                         under_test.validate_release_binary_provenance_against_archive(
                             provenance, self.archive, 'build', ('mongod', )))
        with self.assertRaisesRegex(ValueError, 'build_id'):
            under_test.validate_release_binary_provenance_against_archive(
                provenance, self.archive, 'wrong-build')

    def test_archive_and_extracted_binaries_match(self):
        self.record()
        provenance = json.dumps(
            under_test.make_release_binary_provenance(self.command, self.archive))
        under_test.validate_release_binary_provenance(provenance, self.bin_dir, 'build')
        under_test.validate_release_binary_provenance_against_archive(provenance, self.archive,
                                                                      'build')
        (self.bin_dir / 'mongod').write_bytes(b'changed')
        with self.assertRaisesRegex(ValueError, 'hash mismatch'):
            under_test.validate_release_binary_provenance(provenance, self.bin_dir, 'build')
        with self.assertRaisesRegex(ValueError, 'build_id does not match'):
            under_test.validate_release_binary_provenance_against_archive(
                provenance, self.archive, 'different')

    def test_windows_and_macos_binary_names(self):
        for suffix in ('.exe', ''):
            archive_path = self.root / f'binaries{suffix}.zip'
            with zipfile.ZipFile(archive_path, 'w') as archive:
                for name in under_test.RELEASE_BINARY_NAMES:
                    archive.writestr(f'mongodb/bin/{name}{suffix}', name.encode())
            hashes = under_test.hash_release_binaries_in_archive(archive_path)
            self.assertEqual(set(under_test.RELEASE_BINARY_NAMES), set(hashes))
        for suffix in ('.so', '.dylib', '.dll'):
            self.assertEqual(
                'mongo_crypt_v1.so',
                under_test.release_binary_name_from_path(f'mongodb/lib/mongo_crypt_v1{suffix}',
                                                         under_test.CRYPT_RELEASE_BINARY_NAMES))

    def test_missing_binary_rejected(self):
        (self.bin_dir / 'mongos').unlink()
        with self.assertRaisesRegex(RuntimeError, 'mongos'):
            under_test.hash_release_binaries_in_directory(self.bin_dir)

    def test_missing_capture_metadata_rejected(self):
        self.command.write_text(' '.join(self.build_args))
        with self.assertRaisesRegex(ValueError, 'captured build metadata'):
            under_test.make_release_binary_provenance(self.command, self.archive)

    def test_ordinary_patch_removes_stale_provenance(self):
        output = self.root / 'provenance.json'
        output.write_text('stale')
        with mock.patch.dict(os.environ, {'is_patch': 'true', 'is_release': 'false'}):
            under_test.create_provenance_file(self.command, self.archive, output)
        self.assertFalse(output.exists())

    def test_staging_and_release_patch_create_provenance(self):
        self.record()
        output = self.root / 'provenance.json'
        for env in ({
                'project': 'mongodb-mongo-v7.0-staging', 'task_name': 'package',
                'is_patch': 'false', 'push_bucket': 'downloads.mongodb.org'
        }, {'is_patch': 'true', 'is_release': 'true', 'push_bucket': 'downloads.mongodb.org'}):
            with mock.patch.dict(os.environ, env, clear=True):
                under_test.create_provenance_file(self.command, self.archive, output)
            self.assertEqual('build', json.loads(output.read_text())['build_id'])

    def test_nonrelease_builds_skip_package_validation(self):
        for env in ({'is_patch': 'true'}, {'push_bucket': ''}, {'compiling_for_test': 'true'},
                    {'is_patch': 'true', 'is_release': 'true', 'push_bucket': ''}):
            with self.subTest(env=env), mock.patch.dict(os.environ, env):
                api = mock.Mock()
                under_test.validate_package_build_provenance(api, 'build', self.root)
                api.tasks_by_build.assert_not_called()

    def test_release_builds_require_package_provenance(self):
        task = types.SimpleNamespace(task_id='compile', display_name='package', artifacts=[])
        api = mock.Mock()
        api.tasks_by_build.return_value = [task]
        for env in ({'is_patch': 'false'}, {'is_patch': 'true', 'is_release': 'true'}):
            with self.subTest(env=env), mock.patch.dict(os.environ, env), \
                    mock.patch.object(under_test, 'NUM_ARTIFACT_URL_RETRIES', 1), \
                    self.assertRaises(under_test.ArtifactNotFoundError):
                under_test.validate_package_build_provenance(api, 'build', self.root)

    def test_artifact_retry_and_duplicate_detection(self):
        task = types.SimpleNamespace(task_id='compile', display_name='package', artifacts=[])
        refreshed = types.SimpleNamespace(
            task_id='compile', display_name='package',
            artifacts=[types.SimpleNamespace(name='Provenance', url='https://example.invalid')])
        with mock.patch.object(under_test.time, 'sleep') as sleep:
            url = under_test.find_task_artifact_url_with_retry(task,
                                                               'Provenance', lambda: refreshed)
        self.assertEqual('https://example.invalid', url)
        sleep.assert_called_once_with(15)
        refreshed.artifacts *= 2
        with mock.patch.object(under_test.time, 'sleep') as sleep, self.assertRaises(RuntimeError):
            under_test.find_task_artifact_url_with_retry(refreshed, 'Provenance', lambda: refreshed)
        sleep.assert_not_called()

    def test_package_validation_uses_primary_archive(self):
        self.record()
        provenance = under_test.make_release_binary_provenance(self.command, self.archive)
        task = types.SimpleNamespace(
            task_id='compile', display_name='package', artifacts=[
                types.SimpleNamespace(name=under_test.RELEASE_BINARY_PROVENANCE_ARTIFACT_NAME,
                                      url='https://example.invalid/provenance'),
                types.SimpleNamespace(name='Dist Tarball', url='https://example.invalid/dist')
            ])
        api = mock.Mock()
        api.tasks_by_build.return_value = [task]
        provenance_response = mock.Mock(text=json.dumps(provenance))
        archive_response = mock.Mock()
        archive_response.iter_content.return_value = [self.archive.read_bytes()]
        for local_archive in (None, self.root / 'missing.tgz'):
            with self.subTest(local_archive=local_archive), \
                    mock.patch.object(under_test.requests, 'get',
                                      side_effect=[provenance_response, archive_response]) as get:
                hashes = under_test.validate_package_build_provenance(
                    api, 'build', self.root / 'download', local_archive)
                self.assertEqual(
                    {name: value['sha256']
                     for name, value in provenance['binaries'].items()}, hashes)
                self.assertEqual(2, get.call_count)
        self.assertEqual(2, api.tasks_by_build.call_count)
        for field, value in (('task_id', 'other-task'), ('build_id', 'other-build')):
            with self.subTest(field=field):
                response = mock.Mock(text=json.dumps({**provenance, field: value}))
                with mock.patch.object(under_test.requests, 'get', return_value=response), \
                        self.assertRaisesRegex(ValueError, f'{field} does not match'):
                    under_test.validate_package_build_provenance(api, 'build',
                                                                 self.root / 'download')

    def test_package_validation_reuses_local_archive(self):
        self.record()
        provenance = under_test.make_release_binary_provenance(self.command, self.archive)
        task = types.SimpleNamespace(
            task_id='compile', display_name='package', artifacts=[
                types.SimpleNamespace(name=under_test.RELEASE_BINARY_PROVENANCE_ARTIFACT_NAME,
                                      url='https://example.invalid/provenance')
            ])
        api = mock.Mock()
        api.tasks_by_build.return_value = [task]
        response = mock.Mock(text=json.dumps(provenance))
        with mock.patch.object(under_test.requests, 'get', return_value=response) as get:
            under_test.validate_package_build_provenance(api, 'build', self.root / 'download',
                                                         self.archive)
        get.assert_called_once_with('https://example.invalid/provenance', timeout=300)
        self.assertFalse((self.root / 'download').exists())
        (self.bin_dir / 'mongod').write_bytes(b'changed')
        with tarfile.open(self.archive, 'w:gz') as archive:
            for binary in self.bin_dir.iterdir():
                archive.add(binary, arcname=f'mongodb/bin/{binary.name}')
        with mock.patch.object(under_test.requests, 'get', return_value=response), \
                self.assertRaisesRegex(ValueError, 'hash mismatch'):
            under_test.validate_package_build_provenance(api, 'build', self.root / 'download',
                                                         self.archive)

    def test_provenance_precedes_primary_binary_upload(self):
        import yaml
        config = yaml.safe_load((Path(__file__).resolve().parents[2] /
                                 'etc/evergreen_yml_components/definitions.yml').read_text())
        tasks = {task['name']: task for task in config['tasks']}
        for name in ('package', 'archive_dist_test', 'crypt_create_lib'):
            commands = tasks[name]['commands']
            compile_index = next(
                i for i, command in enumerate(commands) if command.get('func') == 'scons compile')
            provenance_index = next(i for i, command in enumerate(commands)
                                    if command.get('func') == 'upload release binary provenance')
            upload_index = next(
                i for i, command in enumerate(commands) if command.get('command') == 's3.put')
            self.assertLess(compile_index, provenance_index)
            self.assertLess(provenance_index, upload_index)
        archive = next(command for command in tasks['archive_dist_test']['commands']
                       if command.get('command') == 'archive.targz_pack')
        self.assertIn('.scons_provenance_build_invocation', archive['params']['include'])
        self.assertIn('.scons_provenance_build_invocation.metadata.json',
                      archive['params']['include'])


if __name__ == '__main__':
    unittest.main()
