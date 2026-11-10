"""Exercise the Evergreen SCons wrapper and incremental release build behavior."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


class SConsCompileProvenanceTest(unittest.TestCase):
    def setUp(self):
        self.temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp_dir.cleanup)
        self.root = Path(self.temp_dir.name)
        self.src = self.root / 'src'
        (self.src / 'evergreen').mkdir(parents=True)
        (self.src / 'buildscripts').mkdir()
        (self.src / 'buildscripts/__init__.py').touch()
        shutil.copy(REPO_ROOT / 'evergreen/scons_compile.sh', self.src / 'evergreen')
        shutil.copy(REPO_ROOT / 'evergreen/release_binary_provenance.sh', self.src / 'evergreen')
        shutil.copy(REPO_ROOT / 'buildscripts/package_test_provenance.py',
                    self.src / 'buildscripts')
        (self.src / 'evergreen/prelude.sh').write_text(
            'activate_venv() { python="$TEST_PYTHON"; }\n'
            'sleep() { :; }\n'
            'export -n is_patch is_release push_bucket compiling_for_test\n'
            'export PYTHONPATH="$workdir/src"\n', newline='\n')
        (self.src / 'buildscripts/scons.py').write_text('''
import json
import os
import sys
import tarfile
from pathlib import Path

Path('compiler_args.json').write_text(json.dumps(sys.argv[1:]))
# Native Windows processes may receive an empty environment variable as unset.
# Match SCons' default for SCONSFLAGS while preserving other environment values.
Path('compiler_environment.json').write_text(json.dumps({
    'SCONSFLAGS': os.environ.get('SCONSFLAGS', ''),
    'DEVELOPER_DIR': os.environ.get('DEVELOPER_DIR'),
}))
if os.environ.get('FAIL_BUILD') == 'true':
    sys.exit(7)
targets = {
    'archive-dist': ('mongodb-dist.tgz', ('mongod', 'mongos')),
    'archive-dist-test': ('mongodb-binaries.tgz', ('mongod', 'mongos')),
    'archive-mongo-crypt-dev': ('mongo-crypt-dev.tgz', ('mongo_crypt_v1.so',)),
}
for arg in sys.argv[1:]:
    if arg not in targets:
        continue
    archive_name, binaries = targets[arg]
    with tarfile.open(archive_name, 'w:gz') as archive:
        for name in binaries:
            path = Path(name)
            path.write_bytes(name.encode())
            archive.add(path, arcname=f'mongodb/bin/{name}')
''')
        self.env = {
            **os.environ, 'workdir': self.root.as_posix(), 'TEST_PYTHON': Path(
                sys.executable).as_posix(), 'OS': 'Linux', 'is_patch': 'false',
            'is_release': 'false', 'push_bucket': 'downloads.mongodb.org', 'compiling_for_test': '',
            'compile_env': 'DEVELOPER_DIR="/Applications/Xcode with spaces.app"', 'compile_flags':
                '--opt=on', 'task_compile_flags': '', 'task_compile_flags_extra': '', 'extra_args':
                    '', 'scons_cache_args': '--cache=/cache', 'patch_compile_flags': '', 'targets':
                        'archive-dist', 'task_name': 'package', 'project':
                            'mongodb-mongo-v7.0-staging', 'build_id': 'build', 'task_id': 'primary',
            'distro_id': 'release-host', 'version': '7.0.29', 'install_directory': '', 'skip_tests':
                'skip_tests', 'build_patch_id': '', 'reuse_compile_from': ''
        }
        self.env.pop('SCONSFLAGS', None)

    def run_compile(self, **env):
        return subprocess.run(['bash', str(self.src / 'evergreen/scons_compile.sh')], cwd=self.root,
                              env={**self.env, **env}, capture_output=True, text=True)

    def run_upload(self, **env):
        return subprocess.run(
            ['bash', str(self.src / 'evergreen/release_binary_provenance.sh')], cwd=self.root,
            env={**self.env, **env}, capture_output=True, text=True)

    def test_nonrelease_builds_upload_without_provenance(self):
        for env in ({'is_patch': 'true'}, {'push_bucket': ''}, {'compiling_for_test': 'true'},
                    {'is_patch': 'true', 'is_release': 'true', 'push_bucket': ''}):
            with self.subTest(env=env):
                result = self.run_compile()
                self.assertEqual(0, result.returncode, result.stderr)
                result = self.run_compile(**env)
                self.assertEqual(0, result.returncode, result.stderr)
                result = self.run_upload(**env)
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertFalse((self.src / 'release_binary_provenance.json').exists())

    def test_release_upload_requires_primary_invocation(self):
        for env in ({'is_patch': 'false'}, {'is_patch': 'true', 'is_release': 'true'}):
            with self.subTest(env=env):
                result = self.run_upload(**env)
                self.assertNotEqual(0, result.returncode)
                self.assertIn('Missing primary release package build invocation', result.stderr)

    def test_primary_archives_capture_command_and_metadata(self):
        for task, target, names in (('package', 'archive-dist', {'mongod', 'mongos'}),
                                    ('archive_dist_test', 'archive-dist-test',
                                     {'mongod',
                                      'mongos'}), ('crypt_create_lib', 'archive-mongo-crypt-dev',
                                                   {'mongo_crypt_v1.so'})):
            with self.subTest(task=task):
                result = self.run_compile(task_name=task, targets=target)
                self.assertEqual(0, result.returncode, result.stderr + result.stdout)
                provenance = json.loads((self.src / 'release_binary_provenance.json').read_text())
                self.assertEqual(names, set(provenance['binaries']))
                self.assertEqual('primary', provenance['task_id'])
                self.assertEqual('release-host', provenance['distro_id'])
                self.assertEqual(provenance['build_environment'],
                                 json.loads((self.src / 'compiler_environment.json').read_text()))
                self.assertEqual(
                    {'SCONSFLAGS': '', 'DEVELOPER_DIR': '/Applications/Xcode with spaces.app'},
                    provenance['build_environment'])
                self.assertEqual(['--cache-disable', 'CCACHE=', 'ICECC='],
                                 json.loads((self.src / 'compiler_args.json').read_text())[-3:])

    def test_later_compile_preserves_primary_invocation(self):
        result = self.run_compile()
        self.assertEqual(0, result.returncode, result.stderr)
        before = (self.src / '.scons_provenance_build_invocation').read_text()
        result = self.run_compile(targets='install-dbtest')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(before, (self.src / '.scons_provenance_build_invocation').read_text())

    def test_ordinary_patch_clears_stale_provenance(self):
        result = self.run_compile()
        self.assertEqual(0, result.returncode, result.stderr)
        result = self.run_compile(is_patch='true')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertFalse((self.src / 'release_binary_provenance.json').exists())
        self.assertFalse((self.src / '.scons_provenance_build_invocation').exists())

    def test_release_patch_rebuilds_current_source(self):
        result = self.run_compile(is_patch='true', is_release='true', build_patch_id='old-build')
        self.assertEqual(0, result.returncode, result.stderr + result.stdout)
        self.assertTrue((self.src / 'release_binary_provenance.json').exists())
        self.assertTrue((self.src / 'compiler_args.json').exists())

    def test_release_preparatory_compiles_disable_wrappers(self):
        for is_patch, is_release in (('false', 'false'), ('true', 'true')):
            for task, target, test_only in (('compile_dist_test_half',
                                             'compile_first_half_non_test_source', ''),
                                            ('compile_dist_test', 'install-dist-test',
                                             ''), ('compile_all_but_not_unittests',
                                                   'install-all-meta-but-not-unittests', 'true')):
                with self.subTest(task=task, is_patch=is_patch):
                    result = self.run_compile(task_name=task, targets=target,
                                              compiling_for_test=test_only, is_patch=is_patch,
                                              is_release=is_release, build_patch_id='old-build',
                                              compile_flags='--opt=on CCACHE=ccache ICECC=icecc')
                    self.assertEqual(0, result.returncode, result.stderr + result.stdout)
                    self.assertEqual(['--cache-disable', 'CCACHE=', 'ICECC='],
                                     json.loads((self.src / 'compiler_args.json').read_text())[-3:])
                    self.assertFalse((self.src / '.scons_provenance_build_invocation').exists())

    def test_preparatory_compile_rejects_uncaptured_options(self):
        for env in ({'compile_env': 'SCONSFLAGS=--cache-enable'}, {'SCONSFLAGS': '--cache-enable'},
                    {'patch_compile_flags': '--'}):
            with self.subTest(env=env):
                result = self.run_compile(task_name='compile_dist_test',
                                          targets='install-dist-test', **env)
                self.assertNotEqual(0, result.returncode)
                self.assertFalse((self.src / 'compiler_args.json').exists())

    def test_nonrelease_compile_keeps_wrappers(self):
        for env in ({'is_patch': 'true'}, {'push_bucket': ''}):
            with self.subTest(env=env):
                result = self.run_compile(task_name='compile_dist_test',
                                          targets='install-dist-test',
                                          compile_flags='--opt=on CCACHE=ccache ICECC=icecc', **env)
                self.assertEqual(0, result.returncode, result.stderr + result.stdout)
                args = json.loads((self.src / 'compiler_args.json').read_text())
                self.assertIn('CCACHE=ccache', args)
                self.assertIn('ICECC=icecc', args)
                self.assertNotIn('--cache-disable', args)

    def test_incremental_archive_reuses_local_binaries(self):
        # Use the vendored SCons engine: a stub cannot expose signature-based reuse.
        vendor = REPO_ROOT / 'src/third_party/scons-4.9.1/scons-local-4.9.1'
        (self.src / 'buildscripts/scons.py'
         ).write_text('import sys\nsys.path.insert(0, ' + repr(str(vendor)) + ')\n'
                      'import SCons.Script\nSCons.Script.main()\n')
        (self.src / 'build_binary.py').write_text('''
from pathlib import Path
import sys
with Path('binary_builds.txt').open('a') as output:
    output.write(sys.argv[1] + '\\n')
Path(sys.argv[1]).write_bytes(b'locally compiled binary')
''')
        (self.src / 'compiler_wrapper.py').write_text('''
from pathlib import Path
import subprocess
import sys
Path('wrapper_used').touch()
sys.exit(subprocess.call(sys.argv[1:]))
''')
        (self.src / 'SConstruct').write_text('''
import os
import tarfile
from SCons.Script import AddOption, Alias, ARGUMENTS, Environment
for option in ('jlink', 'separate-debug', 'opt', 'build-fast-and-loose'):
    AddOption('--' + option, action='store', default='')
AddOption('--release', action='store_true', default=False)
env = Environment(ENV=dict(os.environ))
env['PYTHON'] = ''' + repr(Path(sys.executable).as_posix()) + '''
env['CCACHE'] = '$PYTHON compiler_wrapper.py' if ARGUMENTS.get('CCACHE') else ''
env['ICECC'] = '$PYTHON compiler_wrapper.py' if ARGUMENTS.get('ICECC') else ''
env.CacheDir('build-cache')
# The repository's ccache and icecream tools use these signature-exclusion sigils.
binaries = [env.Command(name, 'build_binary.py',
            '$( $CCACHE $) $( $ICECC $) $PYTHON $SOURCE $TARGET') for name in ('mongod', 'mongos')]
Alias('install-dist-test', binaries)
Alias('install-all-meta-but-not-unittests', binaries)
def archive(target, source, env):
    with tarfile.open(str(target[0]), 'w:gz') as output:
        for binary in source:
            output.add(str(binary), arcname='mongodb/bin/' + str(binary))
Alias('archive-dist', env.Command('mongodb-dist.tgz', binaries, archive))
''')
        self.env.update(compile_flags='--opt=on CCACHE=ccache ICECC=icecc', scons_cache_args='')
        for task, target, test_only in (('compile_dist_test', 'install-dist-test',
                                         ''), ('compile_all_but_not_unittests',
                                               'install-all-meta-but-not-unittests', 'true'),
                                        ('package', 'archive-dist', '')):
            if test_only:
                # Force the test-only compile to contribute new objects to the archive.
                with (self.src / 'build_binary.py').open('a') as source:
                    source.write('\n# Modified source for the test-only compile.\n')
            result = self.run_compile(task_name=task, targets=target, compiling_for_test=test_only)
            self.assertEqual(0, result.returncode, result.stderr + result.stdout)
        self.assertFalse((self.src / 'wrapper_used').exists())
        cached_files = [path for path in (self.src / 'build-cache').rglob('*') if path.is_file()]
        self.assertEqual(['CACHEDIR.TAG', 'config'], sorted(path.name for path in cached_files))
        self.assertEqual(['mongod', 'mongos', 'mongod', 'mongos'],
                         (self.src / 'binary_builds.txt').read_text().splitlines())
        self.assertTrue((self.src / 'release_binary_provenance.json').exists())

    def test_compile_failure_creates_no_provenance(self):
        result = self.run_compile(FAIL_BUILD='true')
        self.assertEqual(7, result.returncode, result.stderr + result.stdout)
        self.assertTrue((self.src / 'skip_tests').exists())
        self.assertFalse((self.src / 'release_binary_provenance.json').exists())

    def test_invalid_safety_command_never_starts_compiler(self):
        result = self.run_compile(patch_compile_flags='--')
        self.assertNotEqual(0, result.returncode)
        self.assertFalse((self.src / 'compiler_args.json').exists())

    def test_release_rejects_uncaptured_scons_options(self):
        for env in ({'compile_env': 'SCONSFLAGS=--cache-enable'}, {'SCONSFLAGS': '--cache-enable'}):
            with self.subTest(env=env):
                result = self.run_compile(**env)
                self.assertNotEqual(0, result.returncode)
                self.assertFalse((self.src / 'compiler_args.json').exists())

    def test_archive_transformation_updates_hashes(self):
        import tarfile
        from buildscripts import package_test_provenance
        result = self.run_compile()
        self.assertEqual(0, result.returncode, result.stderr)
        (self.src / 'mongod').write_bytes(b'notarized binary')
        with tarfile.open(self.src / 'mongodb-dist.tgz', 'w:gz') as archive:
            for name in ('mongod', 'mongos'):
                archive.add(self.src / name, arcname=f'mongodb/bin/{name}')
        result = subprocess.run(
            ['bash', str(self.src / 'evergreen/release_binary_provenance.sh')], cwd=self.root,
            env=self.env, capture_output=True, text=True)
        self.assertEqual(0, result.returncode, result.stderr)
        provenance = (self.src / 'release_binary_provenance.json').read_text()
        package_test_provenance.validate_release_binary_provenance_against_archive(
            provenance, self.src / 'mongodb-dist.tgz', 'build')


if __name__ == '__main__':
    unittest.main()
