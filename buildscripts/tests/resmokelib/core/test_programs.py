import logging
import os
import stat
import sys
import tempfile
import unittest
from unittest import mock

from buildscripts.resmokelib import config, multiversionconstants
from buildscripts.resmokelib.core import programs
from buildscripts.resmokelib.core.programs import (
    _format_shell_vars,
    get_binary_version,
    get_binary_version_output,
    get_version_suffix,
    mongod_program,
)
from buildscripts.resmokelib.multiversion.multiversion_service import (
    ManifestLastPatchBehavior,
    MongoReleases,
    MongoVersion,
    MultiversionService,
)
from buildscripts.resmokelib.utils.history import make_historic


class GetBinaryVersionOutputTestCase(unittest.TestCase):
    def test_resolves_bare_binary_via_augmented_path(self):
        """A bare binary name living in a multiversion dir must be resolved to an absolute
        path before invocation.
        """
        get_binary_version_output.cache_clear()

        exe_suffix = ".exe" if sys.platform == "win32" else ""

        # Create a multiversion binary in a separate directory and look it up by its bare name.
        with tempfile.TemporaryDirectory() as multiversion_dir:
            binary_name = "mongod-99.0"
            binary_path = os.path.join(multiversion_dir, binary_name + exe_suffix)
            with open(binary_path, "w") as f:
                f.write("")
            os.chmod(binary_path, os.stat(binary_path).st_mode | stat.S_IEXEC)

            with (
                mock.patch(
                    "buildscripts.resmokelib.core.programs.config.MULTIVERSION_DIRS",
                    [multiversion_dir],
                ),
                mock.patch(
                    "buildscripts.resmokelib.core.programs.check_output",
                    return_value=b"db version v99.0.0",
                ) as mock_check_output,
            ):
                output = get_binary_version_output(binary_name)

            self.assertEqual(output, "db version v99.0.0")
            called_args = mock_check_output.call_args[0][0]
            # The bare name must have been resolved to the absolute path in the multiversion dir.
            self.assertEqual(len(called_args), 2)
            self.assertEqual(os.path.normcase(called_args[0]), os.path.normcase(binary_path))
            self.assertEqual(called_args[1], "--version")


class GetVersionSuffixTestCase(unittest.TestCase):
    def test_suffixed_binary(self):
        self.assertEqual(get_version_suffix("mongod-9.0"), "9.0")
        self.assertEqual(get_version_suffix("/data/multiversion/mongod-8.2"), "8.2")

    def test_latest_binary(self):
        self.assertIsNone(get_version_suffix("mongod"))
        self.assertIsNone(get_version_suffix("/data/mci/abc/src/dist-test/bin/mongod"))


class GetBinaryVersionTestCase(unittest.TestCase):
    def test_suffixed_binary(self):
        self.assertEqual(get_binary_version("mongod-8.2"), "8.2")

    def test_latest_binary(self):
        from buildscripts.resmokelib.multiversionconstants import LATEST_FCV

        self.assertEqual(get_binary_version("mongod"), LATEST_FCV)


class MongodProgramSetParametersTestCase(unittest.TestCase):
    PARAM = "migrationRecipientPITHistoryToPreserveInSecs"

    def _final_set_parameters(self, executable):
        mongod_options = make_historic({"set_parameters": {self.PARAM: 1}, "port": 12345})
        _, final_options = mongod_program(
            logging.getLogger(__name__), 0, executable, {}, mongod_options
        )
        return final_options["set_parameters"]

    def test_strips_the_parameter_only_for_multiversion_binaries_that_predate_it(self):
        # The 9.0 branch reports the same version as master (9.0), so the suffix is what
        # identifies a downloaded binary that does not have the parameter.
        self.assertNotIn(self.PARAM, self._final_set_parameters("mongod-9.0"))
        self.assertNotIn(self.PARAM, self._final_set_parameters("/data/multiversion/mongod-8.2"))
        self.assertIn(self.PARAM, self._final_set_parameters("mongod-9.1"))
        self.assertIn(self.PARAM, self._final_set_parameters("mongod"))
        self.assertIn(
            self.PARAM, self._final_set_parameters("/data/mci/abc/src/dist-test/bin/mongod")
        )


class ResmokeProgramsTestCase(unittest.TestCase):
    def test_format_shell_vars_with_dot(self):
        string_builder = []
        with_dot = {"a.b": "c"}
        _format_shell_vars(string_builder, ["dummy_key"], with_dot)
        expected = ["dummy_key = new Object()", 'dummy_key["a.b"] = "c"']
        self.assertEqual(string_builder, expected)

        string_builder = []
        without_dot = {"a": {"b": "c"}}
        _format_shell_vars(string_builder, ["dummy_key"], without_dot)
        expected = [
            "dummy_key = new Object()",
            'dummy_key["a"] = new Object()',
            'dummy_key["a"]["b"] = "c"',
        ]
        self.assertEqual(string_builder, expected)


class MongoShellProgramTestCase(unittest.TestCase):
    def setUp(self):
        # Provide normalized "unset" values for the settings mongo_shell_program needs.
        for attr in (
            "MONGOD_SET_PARAMETERS",
            "MONGOS_SET_PARAMETERS",
            "MONGOCRYPTD_SET_PARAMETERS",
            "MONGO_SET_PARAMETERS",
            "ENABLED_FEATURE_FLAGS",
            "DISABLED_FEATURE_FLAGS",
            "IFR_FEATURE_FLAGS",
            "CONFIG_FUZZER_ENCRYPTION_OPTS",
        ):
            self.enterContext(mock.patch.object(config, attr, None))
        # These attributes are installed only when configure_resmoke runs.
        for attr in ("LOG_FORMAT", "LOG_LEVEL", "MOCHA_GREP"):
            self.enterContext(mock.patch.object(config, attr, None, create=True))
        self.enterContext(mock.patch.object(config, "MULTIVERSION_BIN_VERSION", None))
        self.enterContext(mock.patch.dict(os.environ, {"MULTIVERSION_VERSIONS": ""}))

    def _shell_eval_string(self, test_data=None):
        with mock.patch.object(programs, "get_binary_version", return_value="8.0.0"):
            proc = programs.mongo_shell_program(
                mock.Mock(),
                "test_name",
                executable="/usr/bin/false",
                connection_string="mongodb://localhost:27017",
                filenames=["jstests/dummy.js"],
                global_vars={"TestData": test_data or {}},
            )
        return proc.args[proc.args.index("--eval") + 1]


class MongoShellProgramSkipExtensionsSignatureVerificationTestCase(MongoShellProgramTestCase):
    """TestData mirrors resmoke's extension signature verification setting."""

    def test_marker_set_when_skipping(self):
        with mock.patch.object(config, "SKIP_EXTENSIONS_SIGNATURE_VERIFICATION", True):
            self.assertIn(
                'TestData["skipExtensionsSignatureVerification"] = true', self._shell_eval_string()
            )

    def test_marker_absent_by_default(self):
        with mock.patch.object(config, "SKIP_EXTENSIONS_SIGNATURE_VERIFICATION", False):
            self.assertNotIn("skipExtensionsSignatureVerification", self._shell_eval_string())


class MongoShellProgramLastPatchTestCase(MongoShellProgramTestCase):
    def setUp(self):
        super().setUp()
        self.enterContext(
            mock.patch.object(
                config, "MULTIVERSION_BIN_VERSION", config.MultiversionOptions.LAST_PATCH
            )
        )

    def test_unrequested_last_patch_is_not_resolved(self):
        for old_version, test_data, versions in (
            (None, {}, ""),
            (config.MultiversionOptions.LAST_LTS, {}, ""),
            (config.MultiversionOptions.LAST_CONTINUOUS, {}, ""),
            (None, {"multiversionBinVersion": "last-lts"}, ""),
            (config.MultiversionOptions.LAST_LTS, {"multiversionBinVersion": "last-patch"}, ""),
            (None, {"useRandomBinVersionsWithinReplicaSet": "last-lts"}, ""),
            (None, {"mongosBinVersion": "last-continuous"}, ""),
            (None, {}, "last-lts,last-continuous"),
        ):
            with (
                self.subTest(old_version=old_version, test_data=test_data, versions=versions),
                mock.patch.object(config, "MULTIVERSION_BIN_VERSION", old_version),
                mock.patch.dict(
                    os.environ,
                    {
                        "MULTIVERSION_VERSIONS": versions,
                        "DB_CONTRIB_TOOL_RELEASE_FEED_SOURCE": "atlas",
                    },
                ),
                mock.patch(
                    "buildscripts.resmokelib.multiversionconstants.get_multiversion_service",
                    side_effect=AssertionError("Unrequested last-patch must not be resolved"),
                ) as service,
            ):
                shell_eval = self._shell_eval_string(test_data)
                self.assertIn('TestData["lastPatchBinary"] = null', shell_eval)
                service.assert_not_called()

    def test_declared_last_patch_requirements_publish_selection(self):
        for old_version, test_data, versions in (
            (config.MultiversionOptions.LAST_PATCH, {}, ""),
            (None, {"multiversionBinVersion": "last-patch"}, ""),
            (None, {"useRandomBinVersionsWithinReplicaSet": "last-patch"}, ""),
            (None, {"mongosBinVersion": "last-patch"}, ""),
            (None, {}, "last-lts,last-patch"),
        ):
            with (
                self.subTest(old_version=old_version, test_data=test_data, versions=versions),
                mock.patch.object(config, "MULTIVERSION_BIN_VERSION", old_version),
                mock.patch.dict(os.environ, {"MULTIVERSION_VERSIONS": versions}),
                mock.patch(
                    "buildscripts.resmokelib.multiversionconstants.get_multiversion_service",
                    return_value=self._service(),
                ),
            ):
                shell_eval = self._shell_eval_string(test_data)
                self.assertIn('TestData["lastPatchBinary"]["version"] = "42.2.1-rc7"', shell_eval)
                self.assertIn('TestData["lastPatchBinary"]["binSuffix"] = "42.2"', shell_eval)
                self.assertIn('TestData["lastPatchBinary"]["fcv"] = "42.2"', shell_eval)

    def _service(self, latest="42.3.0", release="42.2.1-rc7", suffix="42.2", downloads=None):
        mongo_version = MongoVersion(mongo_version=latest)
        releases = MongoReleases(
            featureCompatibilityVersions=["41.0", "42.2", "42.3", "42.4"],
            longTermSupportReleases=["41.0"],
            eolVersions=[],
        )
        entry = {
            "bin_suffix": suffix,
            "discovery_request": {
                "request_type": "mongo_last_patch_version",
                "identifier": release,
            },
        }
        behavior = ManifestLastPatchBehavior(
            mongo_version, releases, lambda: [entry] if downloads is None else downloads
        )
        return MultiversionService(mongo_version, releases, behavior)

    def _assert_selection_exported(self, service):
        with mock.patch(
            "buildscripts.resmokelib.multiversionconstants.get_multiversion_service",
            return_value=service,
        ):
            shell_eval = self._shell_eval_string({"lastPatchBinary": {"binSuffix": "ignored"}})
        expected = {
            "version": service.get_last_patch_version(),
            "fcv": service.get_last_patch_fcv(),
            "binSuffix": service.get_binary_name_for_version("last_patch", "mongod").removeprefix(
                "mongod-"
            ),
        }
        for key, value in expected.items():
            self.assertIn(f'TestData["lastPatchBinary"]["{key}"] = "{value}"', shell_eval)
        self.assertNotIn('= "ignored"', shell_eval)

    def test_selected_binary_survives_latest_version_changes(self):
        for latest in ("42.2.2", "42.3.0", "42.4.0"):
            with self.subTest(latest=latest):
                self._assert_selection_exported(self._service(latest=latest))
        self._assert_selection_exported(self._service(release="42.3.1-rc2", suffix="42.3"))

    def test_custom_suffix_is_distinct_from_release_and_fcv(self):
        self._assert_selection_exported(self._service(suffix="dsc-old"))

    def test_asc_same_series_selection(self):
        version = MongoVersion(mongo_version="42.3.2")
        releases = MongoReleases(
            featureCompatibilityVersions=["41.0", "42.2", "42.3"],
            longTermSupportReleases=["41.0"],
            eolVersions=[],
        )
        entry = {
            "bin_suffix": "42.3.1",
            "discovery_request": {
                "request_type": "mongo_last_patch_version",
                "identifier": "42.3.1",
            },
        }
        for downloads in ([entry], []):
            with (
                self.subTest(downloads=downloads),
                mock.patch.object(multiversionconstants, "_service", None),
                mock.patch.object(multiversionconstants, "_service_manifest_loader", None),
                mock.patch.object(MongoVersion, "from_yaml_file", return_value=version),
                mock.patch.object(MongoReleases, "from_yaml_file", return_value=releases),
                mock.patch.object(
                    multiversionconstants, "_read_installed_downloads", return_value=downloads
                ),
                mock.patch(
                    "buildscripts.resmokelib.multiversion.multiversion_service.find_previous_release_tag",
                    side_effect=AssertionError("Execution must not discover releases with Git"),
                ) as git,
            ):
                multiversionconstants.get_multiversion_service(
                    manifest_loader=multiversionconstants._read_installed_downloads
                )
                shell_eval = self._shell_eval_string()
                if downloads:
                    expected = {"version": "42.3.1", "binSuffix": "42.3.1", "fcv": "42.3"}
                    for key, value in expected.items():
                        self.assertIn(
                            f'TestData["lastPatchBinary"]["{key}"] = "{value}"', shell_eval
                        )
                else:
                    self.assertIn(
                        'TestData["lastPatchBinary"]["error"] = "Invalid last-patch metadata:',
                        shell_eval,
                    )
                git.assert_not_called()

    def test_invalid_selection_is_reported_without_blocking_other_aliases(self):
        for service in (self._service(downloads=[]), self._service(suffix="../old")):
            with (
                self.subTest(service=service),
                mock.patch(
                    "buildscripts.resmokelib.multiversionconstants.get_multiversion_service",
                    return_value=service,
                ),
            ):
                self.assertIn(
                    'TestData["lastPatchBinary"]["error"] = "Invalid last-patch metadata:',
                    self._shell_eval_string(),
                )


if __name__ == "__main__":
    unittest.main()
