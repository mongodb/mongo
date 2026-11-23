"""Unit tests for buildscripts/resmokelib/parser.py."""

import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from buildscripts.resmokelib import config, multiversionconstants, multiversionsetupconstants
from buildscripts.resmokelib.multiversion.multiversion_service import GitLastPatchBehavior
from buildscripts.resmokelib.parser import parse, parse_command_line
from buildscripts.resmokelib.run import to_local_args


class TestLocalCommandLine(unittest.TestCase):
    """Unit tests for the to_local_args() function."""

    def test_keeps_any_positional_arguments(self):
        cmdline = to_local_args(
            [
                "run",
                "test_file1.js",
                "test_file2.js",
                "test_file3.js",
                "test_file4.js",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "test_file1.js",
                "test_file2.js",
                "test_file3.js",
                "test_file4.js",
            ],
        )

    def test_keeps_continue_on_failure_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--continueOnFailure",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--continueOnFailure",
            ],
        )

    def test_keeps_exclude_with_any_tags_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--excludeWithAnyTags=tag1,tag2,tag4",
                "--excludeWithAnyTags=tag3,tag5",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--excludeWithAnyTags=tag1,tag2,tag4",
                "--excludeWithAnyTags=tag3,tag5",
            ],
        )

    def test_keeps_include_with_any_tags_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--includeWithAnyTags=tag1,tag2,tag4",
                "--includeWithAnyTags=tag3,tag5",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--includeWithAnyTags=tag1,tag2,tag4",
                "--includeWithAnyTags=tag3,tag5",
            ],
        )

    def test_keeps_num_clients_per_fixture_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--numClientsPerFixture=10",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--numClientsPerFixture=10",
            ],
        )

    def test_keeps_repeat_options(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--repeatSuites=1000",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--repeatSuites=1000",
            ],
        )

        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--repeatTests=1000",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--repeatTests=1000",
            ],
        )

        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--repeatTestsMax=1000",
                "--repeatTestsMin=20",
                "--repeatTestsSecs=300",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--repeatTestsMax=1000",
                "--repeatTestsMin=20",
                "--repeatTestsSecs=300.0",
            ],
        )

    def test_keeps_shuffle_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--shuffle",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--shuffle",
            ],
        )

    def test_keeps_storage_engine_cache_size_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--storageEngineCacheSizeGB=1",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--storageEngineCacheSizeGB=1",
            ],
        )

    def test_origin_suite_option_replaces_suite_option(self):
        cmdline = to_local_args(
            [
                # We intentionally say --suite rather than --suites here to protect against this command
                # line option from becoming ambiguous if more similarly named command line options are
                # added in the future.
                "run",
                "--suite=part_of_my_suite",
                "--originSuite=my_entire_suite",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(
            cmdline, ["run", "--suites=my_entire_suite", "--storageEngine=my_storage_engine"]
        )

    def test_removes_archival_options(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--archiveLimitMb=100",
                "--archiveLimitTests=10",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(cmdline, ["run", "--suites=my_suite", "--storageEngine=my_storage_engine"])

    def test_removes_evergreen_options(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--buildId=some_build_id",
                "--distroId=some_distro_id",
                "--executionNumber=1",
                "--gitRevision=c0de",
                "--patchBuild",
                "--projectName=some_project",
                "--revisionOrderId=20",
                "--taskName=some_task",
                "--taskId=some_task_id",
                "--variantName=some_variant",
                "--versionId=some_version_id",
                "--storageEngine=my_storage_engine",
                "--enableEvergreenApiTestSelection=true",
            ]
        )

        self.assertEqual(cmdline, ["run", "--suites=my_suite", "--storageEngine=my_storage_engine"])


def test_removes_log_option(self):
    cmdline = to_local_args(
        [
            "run",
            "--suites=my_suite",
            "--log=evg",
            "--storageEngine=my_storage_engine",
        ]
    )

    self.assertEqual(cmdline, ["run", "--suites=my_suite", "--storageEngine=my_storage_engine"])

    def test_removes_report_file_options(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--reportFile=report.json",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(cmdline, ["run", "--suites=my_suite", "--storageEngine=my_storage_engine"])

    def test_removes_stagger_jobs_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--staggerJobs=on",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(cmdline, ["run", "--suites=my_suite", "--storageEngine=my_storage_engine"])

    def test_removes_tag_file_option(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites=my_suite",
                "--tagFile=etc/test_retrial.yml",
                "--storageEngine=my_storage_engine",
            ]
        )

        self.assertEqual(cmdline, ["run", "--suites=my_suite", "--storageEngine=my_storage_engine"])

    def test_accepts_space_delimited_args(self):
        cmdline = to_local_args(
            [
                "run",
                "--suites",
                "my_suite",
                "--tagFile=etc/test_retrial.yml",
                "--storageEngine",
                "my_storage_engine",
                "--includeWithAnyTags",
                "tag1,tag2,tag4",
                "--includeWithAnyTags",
                "tag3,tag5",
            ]
        )

        self.assertEqual(
            cmdline,
            [
                "run",
                "--suites=my_suite",
                "--storageEngine=my_storage_engine",
                "--includeWithAnyTags=tag1,tag2,tag4",
                "--includeWithAnyTags=tag3,tag5",
            ],
        )


class TestParseArgs(unittest.TestCase):
    """Unit tests for the parse() function."""

    def test_files_at_end(self):
        _, args = parse(
            [
                "run",
                "--suites=my_suite1,my_suite2",
                "test_file1.js",
                "test_file2.js",
                "test_file3.js",
            ]
        )

        self.assertEqual(
            args["test_files"],
            [
                "test_file1.js",
                "test_file2.js",
                "test_file3.js",
            ],
        )
        # suites get split up when config.py gets populated
        self.assertEqual(args["suite_files"], "my_suite1,my_suite2")

    def test_files_in_the_middle(self):
        _, args = parse(
            [
                "run",
                "--storageEngine=my_storage_engine",
                "test_file1.js",
                "test_file2.js",
                "test_file3.js",
                "--suites=my_suite1",
            ]
        )

        self.assertEqual(
            args["test_files"],
            [
                "test_file1.js",
                "test_file2.js",
                "test_file3.js",
            ],
        )
        self.assertEqual(args["suite_files"], "my_suite1")

    def test_enable_tss_true_parses_to_bool(self):
        _, args = parse(["run", "--suites=my_suite", "--enableEvergreenApiTestSelection=true"])
        self.assertIs(args["enable_evergreen_api_test_selection"], True)

    def test_enable_tss_false_parses_to_bool(self):
        _, args = parse(["run", "--suites=my_suite", "--enableEvergreenApiTestSelection=false"])
        self.assertIs(args["enable_evergreen_api_test_selection"], False)

    def test_enable_tss_absent_defaults_to_none(self):
        _, args = parse(["run", "--suites=my_suite"])
        self.assertIsNone(args["enable_evergreen_api_test_selection"])


class TestParseCommandLine(unittest.TestCase):
    """Unit tests for the parse_command_line() function."""

    def setUp(self):
        self.enterContext(patch.object(multiversionconstants, "_service", None))
        self.enterContext(patch.object(multiversionconstants, "_service_manifest_loader", None))
        self.enterContext(
            patch.object(
                multiversionsetupconstants,
                "USE_EXISTING_RELEASES_FILE",
                multiversionsetupconstants.USE_EXISTING_RELEASES_FILE,
            )
        )

    def test_execution_initializes_selection_after_configuring_directories(self):
        for command in ("run", "generate-multiversion-exclude-tags"):
            with self.subTest(command=command), tempfile.TemporaryDirectory() as directory:
                multiversionconstants._service = None
                root = Path(directory)
                (root / "version.yml").write_text(json.dumps({"mongo_version": "42.3.2"}))
                (root / "releases.yml").write_text(
                    json.dumps(
                        {
                            "featureCompatibilityVersions": ["41.0", "42.2", "42.3"],
                            "longTermSupportReleases": ["41.0"],
                            "eolVersions": [],
                        }
                    )
                )
                (root / "multiversion-downloads.json").write_text(
                    json.dumps(
                        [
                            {
                                "bin_suffix": "42.3.1",
                                "discovery_request": {
                                    "request_type": "mongo_last_patch_version",
                                    "identifier": "42.3.1",
                                },
                            }
                        ]
                    )
                )
                with (
                    patch.object(config, "MULTIVERSION_DIRS", []),
                    patch.object(config, "MONGO_VERSION_FILE", str(root / "version.yml")),
                    patch.object(config, "RELEASES_FILE", str(root / "releases.yml")),
                    patch(
                        "buildscripts.resmokelib.multiversion.multiversion_service.find_previous_release_tag"
                    ) as git,
                ):
                    parse_command_line(
                        [
                            f"--mongoVersionFile={root / 'version.yml'}",
                            f"--releasesFile={root / 'releases.yml'}",
                            command,
                            f"--multiversionDir={directory}",
                        ],
                        should_configure_otel=False,
                    )
                    self.assertEqual(config.MULTIVERSION_DIRS, [directory])
                    service = multiversionconstants.get_multiversion_service()
                    self.assertEqual(
                        service.get_binary_name_for_version("last_patch", "mongod"), "mongod-42.3.1"
                    )
                    git.assert_not_called()

    def test_discovery_keeps_preprovisioning_policy(self):
        parse_command_line(["multiversion-config"], should_configure_otel=False)
        self.assertIsNone(multiversionconstants._service)
        self.assertIsInstance(
            multiversionconstants.get_multiversion_service().last_patch_behavior,
            GitLastPatchBehavior,
        )

    def test_find_suites(self):
        subcommand_obj = parse_command_line(["find-suites"], should_configure_otel=False)
        self.assertTrue(hasattr(subcommand_obj, "execute"))

    def test_list_suites(self):
        subcommand_obj = parse_command_line(["list-suites"], should_configure_otel=False)
        self.assertTrue(hasattr(subcommand_obj, "execute"))

    @patch("pathlib.Path.exists", return_value=True)
    def test_run(self, mock_exists):
        subcommand_obj = parse_command_line(
            ["run", "--suite=my_suite", "my_test.js"], should_configure_otel=False
        )

        self.assertTrue(hasattr(subcommand_obj, "execute"))

        mock_exists.assert_called_once()

    def test_run_fails_with_nonexistent_file(self):
        with self.assertRaises(SystemExit) as cm:
            parse_command_line(["run", "nonexistent_file.js"], should_configure_otel=False)
        self.assertEqual(cm.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
