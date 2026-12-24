"""Unit tests for configure_resmoke's handling of --enableEvergreenApiTestSelection."""

import io
import os
import unittest
from contextlib import redirect_stderr
from unittest.mock import patch

from buildscripts.idl import gen_all_feature_flag_list
from buildscripts.resmokelib import config as _config
from buildscripts.resmokelib.parser import parse, parse_command_line


class TestEnableEvergreenApiTestSelection(unittest.TestCase):
    """Test selection is off unless the flag explicitly turns it on.

    Whether the Evergreen project allows test selection is decided in
    evergreen/resmoke_tests_execute.sh, which passes the flag along; resmoke itself only
    honors what it is given.
    """

    def setUp(self):
        self._orig_tss_enabled = _config.ENABLE_EVERGREEN_API_TEST_SELECTION

    def tearDown(self):
        _config.ENABLE_EVERGREEN_API_TEST_SELECTION = self._orig_tss_enabled

    def test_defaults_to_disabled(self):
        self.assertIs(_config.DEFAULTS["enable_evergreen_api_test_selection"], False)

    # --- flag parsing ---

    def test_flag_omitted_parses_as_none(self):
        # None is what lets _update_config_vars() fall through to DEFAULTS.
        _, parsed_args = parse(["run", "--suite=my_suite"])
        self.assertIsNone(parsed_args["enable_evergreen_api_test_selection"])

    def test_flag_value_is_case_insensitive(self):
        for value in ("true", "True", "TRUE"):
            with self.subTest(value=value):
                _, parsed_args = parse(
                    ["run", "--suite=my_suite", f"--enableEvergreenApiTestSelection={value}"]
                )
                self.assertIs(parsed_args["enable_evergreen_api_test_selection"], True)

    def test_non_true_flag_value_parses_as_false(self):
        for value in ("false", "False", "no"):
            with self.subTest(value=value):
                _, parsed_args = parse(
                    ["run", "--suite=my_suite", f"--enableEvergreenApiTestSelection={value}"]
                )
                self.assertIs(parsed_args["enable_evergreen_api_test_selection"], False)

    # --- end-to-end into _config ---

    @patch("pathlib.Path.exists", return_value=True)
    def test_flag_omitted_leaves_test_selection_disabled(self, mock_exists):
        parse_command_line(["run", "--suite=my_suite", "my_test.js"], should_configure_otel=False)
        self.assertIs(_config.ENABLE_EVERGREEN_API_TEST_SELECTION, False)

    @patch("pathlib.Path.exists", return_value=True)
    def test_flag_true_enables_test_selection(self, mock_exists):
        parse_command_line(
            [
                "run",
                "--suite=my_suite",
                "--enableEvergreenApiTestSelection=true",
                "my_test.js",
            ],
            should_configure_otel=False,
        )
        self.assertIs(_config.ENABLE_EVERGREEN_API_TEST_SELECTION, True)

    @patch("pathlib.Path.exists", return_value=True)
    def test_flag_false_overrides_enabled_state(self, mock_exists):
        # Explicit false must not be mistaken for "unset" when merging over DEFAULTS.
        _config.ENABLE_EVERGREEN_API_TEST_SELECTION = True
        parse_command_line(
            [
                "run",
                "--suite=my_suite",
                "--enableEvergreenApiTestSelection=false",
                "my_test.js",
            ],
            should_configure_otel=False,
        )
        self.assertIs(_config.ENABLE_EVERGREEN_API_TEST_SELECTION, False)


class TestEnableUnreleasedRolloutFlags(unittest.TestCase):
    """--enableUnreleasedRolloutFlags enables 'rollout' phase IFR flags and replaces
    the deprecated --disableUnreleasedIFRFlags.

    It takes an optional true/false value: the bare flag enables (matching the mongod startup
    option of the same name), and --enableUnreleasedRolloutFlags=false disables, so a single
    global default can be set and overridden per build variant.
    """

    ROLLOUT_FLAGS = ["featureFlagRollingOut", "featureFlagAlsoRollingOut"]

    def setUp(self):
        patches = [
            patch("pathlib.Path.exists", return_value=True),
            # Force the fallback to gen_all_feature_flag_list rather than bazel-generated files.
            patch(
                "buildscripts.resmokelib.configure_resmoke.os.path.exists",
                side_effect=lambda p: not str(p).startswith("bazel/resmoke/")
                and os.path.lexists(p),
            ),
            patch.object(
                gen_all_feature_flag_list,
                "get_all_feature_flags_turned_off_by_default",
                return_value=self.ROLLOUT_FLAGS + ["featureFlagInDev", "featureFlagOther"],
            ),
            patch.object(
                gen_all_feature_flag_list,
                "get_all_rollout_ifr_feature_flags",
                return_value=self.ROLLOUT_FLAGS,
            ),
            patch.object(
                gen_all_feature_flag_list,
                "get_all_unreleased_ifr_feature_flags",
                return_value=self.ROLLOUT_FLAGS + ["featureFlagInDev"],
            ),
            patch.object(
                gen_all_feature_flag_list,
                "get_all_ifr_feature_flags",
                return_value=self.ROLLOUT_FLAGS + ["featureFlagInDev"],
            ),
        ]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)

    def _enabled_flags(self, *args):
        parse_command_line(
            ["run", "--suite=my_suite", *args, "my_test.js"], should_configure_otel=False
        )
        return set(_config.ENABLED_FEATURE_FLAGS)

    def _parsed_flag(self, *args):
        _, parsed_args = parse(["run", "--suite=my_suite", *args, "my_test.js"])
        return parsed_args["enable_unreleased_rollout_flags"]

    def test_omitted_enables_only_rollout_flags(self):
        self.assertEqual(self._enabled_flags(), set(self.ROLLOUT_FLAGS))

    # --- flag parsing ---

    def test_flag_omitted_parses_as_none(self):
        # None is what lets _update_config_vars() fall through to DEFAULTS, so a global
        # default can be applied when the option is not given.
        self.assertIsNone(self._parsed_flag())

    def test_true_value_parses_as_true(self):
        for value in ("true", "True", "TRUE"):
            with self.subTest(value=value):
                self.assertIs(self._parsed_flag(f"--enableUnreleasedRolloutFlags={value}"), True)

    def test_false_value_parses_as_false(self):
        # Explicit false must not be mistaken for "unset" when merging over DEFAULTS.
        for value in ("false", "False", "no"):
            with self.subTest(value=value):
                self.assertIs(self._parsed_flag(f"--enableUnreleasedRolloutFlags={value}"), False)

    def test_invalid_value_is_rejected(self):
        stderr = io.StringIO()
        with redirect_stderr(stderr), self.assertRaises(SystemExit) as error:
            self._parsed_flag("--enableUnreleasedRolloutFlags=ture")
        self.assertEqual(error.exception.code, 2)
        self.assertIn("expected true, false, or no", stderr.getvalue())

    def test_bare_flag_parses_as_true(self):
        # The bare form (no value) enables, matching the mongod startup option of the same name.
        _, parsed_args = parse(["run", "--suite=my_suite", "--enableUnreleasedRolloutFlags"])
        self.assertIs(parsed_args["enable_unreleased_rollout_flags"], True)

    # --- end-to-end into _config ---

    def test_false_value_disables_rollout_flags(self):
        self.assertEqual(self._enabled_flags("--enableUnreleasedRolloutFlags=false"), set())

    def test_bare_flag_enables_rollout_flags(self):
        # The bare flag is placed last so it is not mistaken for the value of a preceding option.
        parse_command_line(
            ["run", "--suite=my_suite", "my_test.js", "--enableUnreleasedRolloutFlags"],
            should_configure_otel=False,
        )
        self.assertEqual(set(_config.ENABLED_FEATURE_FLAGS), set(self.ROLLOUT_FLAGS))

    def test_enables_only_rollout_flags(self):
        self.assertEqual(
            self._enabled_flags("--enableUnreleasedRolloutFlags=true"), set(self.ROLLOUT_FLAGS)
        )

    def test_explicitly_disabled_rollout_flag_stays_disabled(self):
        enabled = self._enabled_flags(
            "--enableUnreleasedRolloutFlags=true", "--disableFeatureFlags=featureFlagRollingOut"
        )
        self.assertEqual(enabled, {"featureFlagAlsoRollingOut"})
        self.assertIn("featureFlagRollingOut", _config.DISABLED_FEATURE_FLAGS)

    def test_explicitly_added_in_development_flag_is_kept(self):
        enabled = self._enabled_flags(
            "--enableUnreleasedRolloutFlags=true", "--additionalFeatureFlags=featureFlagInDev"
        )
        self.assertEqual(enabled, set(self.ROLLOUT_FLAGS) | {"featureFlagInDev"})

    def test_explicitly_added_rollout_flag_is_enabled_when_group_is_disabled(self):
        enabled = self._enabled_flags(
            "--enableUnreleasedRolloutFlags=false", "--additionalFeatureFlags=featureFlagRollingOut"
        )
        self.assertEqual(enabled, {"featureFlagRollingOut"})

    def test_run_all_feature_flag_tests_enables_rollout_flags(self):
        # --runAllFeatureFlagTests enables rollout flags independently of the rollout option.
        self.assertEqual(
            self._enabled_flags("--runAllFeatureFlagTests", "--enableUnreleasedRolloutFlags=false"),
            set(self.ROLLOUT_FLAGS) | {"featureFlagInDev", "featureFlagOther"},
        )

    def test_combination_with_run_all_feature_flag_tests(self):
        # Combining --runAllFeatureFlagTests with --enableUnreleasedRolloutFlags is allowed and
        # leaves the result unchanged, since runAll already enables rollout flags.
        self.assertEqual(
            self._enabled_flags("--runAllFeatureFlagTests", "--enableUnreleasedRolloutFlags=true"),
            set(self.ROLLOUT_FLAGS) | {"featureFlagInDev", "featureFlagOther"},
        )

    def test_conflicts_with_deprecated_disable_option(self):
        with self.assertRaisesRegex(ValueError, "cannot be used together"):
            self._enabled_flags(
                "--enableUnreleasedRolloutFlags=true", "--disableUnreleasedIFRFlags"
            )

    def test_fully_disabled_rollout_flag_is_rejected(self):
        # A 'rollout' phase flag must not be in fully_disabled_feature_flags.yml: the server's
        # --enableUnreleasedRolloutFlags enables every 'rollout' phase flag, so forcing one off
        # here would make resmoke and mongod disagree about which flags are enabled.
        with patch(
            "buildscripts.resmokelib.configure_resmoke._load_force_disabled_feature_flags",
            return_value={"featureFlagRollingOut"},
        ):
            with self.assertRaisesRegex(ValueError, "featureFlagRollingOut"):
                self._enabled_flags("--enableUnreleasedRolloutFlags=true")

    def test_fully_disabled_non_rollout_flag_is_allowed(self):
        # Only 'rollout' phase flags are rejected; a flag in another phase may stay fully disabled.
        with patch(
            "buildscripts.resmokelib.configure_resmoke._load_force_disabled_feature_flags",
            return_value={"featureFlagInDev"},
        ):
            enabled = self._enabled_flags("--enableUnreleasedRolloutFlags=true")
        self.assertEqual(enabled, set(self.ROLLOUT_FLAGS))

    def test_bazel_generated_rollout_list_takes_precedence_over_source_scan(self):
        # The sandboxed resmoke_suite_test environment has no IDL sources to scan, so the
        # bazel-generated list must be used when present.
        with (
            patch(
                "buildscripts.resmokelib.configure_resmoke.os.path.exists",
                side_effect=lambda p: str(p) == "bazel/resmoke/rollout_ifr_flags.txt"
                or os.path.lexists(p),
            ),
            patch(
                "buildscripts.resmokelib.configure_resmoke.process_feature_flag_file",
                return_value=["featureFlagRollingOut"],
            ) as mock_process,
        ):
            enabled = self._enabled_flags("--enableUnreleasedRolloutFlags=true")
        mock_process.assert_called_once_with("bazel/resmoke/rollout_ifr_flags.txt")
        self.assertEqual(enabled, {"featureFlagRollingOut"})

    def test_deprecated_disable_option_still_works_and_warns(self):
        with patch("sys.stderr", new_callable=io.StringIO) as stderr:
            enabled = self._enabled_flags("--runAllFeatureFlagTests", "--disableUnreleasedIFRFlags")
        self.assertEqual(enabled, {"featureFlagOther"})
        self.assertIn("deprecated", stderr.getvalue())


class TestRepeatTestsAcrossShards(unittest.TestCase):
    """The shards together must repeat the tests at least as often as a single shard would."""

    REPEATS = ("--repeatTestsSecs=600", "--repeatTestsMin=2", "--repeatTestsMax=1000")

    def setUp(self):
        for name in (
            "SHARD_INDEX",
            "SHARD_COUNT",
            "REPEAT_TESTS_SECS",
            "REPEAT_TESTS_MIN",
            "REPEAT_TESTS_MAX",
            "REPEAT_TESTS_ACROSS_SHARDS",
        ):
            self.addCleanup(setattr, _config, name, getattr(_config, name))

    def _repeats(self, *args):
        with patch("pathlib.Path.exists", return_value=True):
            parse_command_line(
                ["run", "--suite=my_suite", *self.REPEATS, *args, "my_test.js"],
                should_configure_otel=False,
            )
        return (_config.REPEAT_TESTS_SECS, _config.REPEAT_TESTS_MIN, _config.REPEAT_TESTS_MAX)

    def test_divides_the_repeats_and_rounds_up(self):
        self.assertEqual(
            self._repeats("--repeatTestsAcrossShards", "--shardIndex=1", "--shardCount=4"),
            (150, 1, 250),
        )
        self.assertEqual(
            self._repeats("--repeatTestsAcrossShards", "--shardIndex=1", "--shardCount=3"),
            (200, 1, 334),
        )

    def test_first_shard_keeps_the_minimum(self):
        self.assertEqual(
            self._repeats("--repeatTestsAcrossShards", "--shardIndex=0", "--shardCount=4"),
            (150, 2, 250),
        )

    def test_first_shard_keeps_the_minimum_with_a_low_maximum(self):
        args = ("--repeatTestsAcrossShards", "--repeatTestsMax=2", "--shardCount=4")
        self.assertEqual(self._repeats(*args, "--shardIndex=0"), (150, 2, 2))
        self.assertEqual(self._repeats(*args, "--shardIndex=1"), (150, 1, 1))

    def test_minimum_above_the_maximum_is_an_error(self):
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            self._repeats(
                "--repeatTestsAcrossShards",
                "--repeatTestsMin=3",
                "--repeatTestsMax=2",
                "--shardIndex=0",
                "--shardCount=4",
            )

    def test_a_single_shard_does_all_repeats(self):
        self.assertEqual(
            self._repeats("--repeatTestsAcrossShards", "--shardIndex=0", "--shardCount=1"),
            (600, 2, 1000),
        )
        self.assertEqual(self._repeats("--repeatTestsAcrossShards"), (600, 2, 1000))

    def test_off_by_default(self):
        self.assertEqual(self._repeats("--shardIndex=1", "--shardCount=4"), (600, 2, 1000))


class TestHostShardOptions(unittest.TestCase):
    """Bad host shard options must fail, as they could otherwise run nothing and pass."""

    def setUp(self):
        for name in ("HOST_SHARD_INDEX", "HOST_SHARD_COUNT"):
            self.addCleanup(setattr, _config, name, getattr(_config, name))

    def _parse(self, *args):
        with patch("pathlib.Path.exists", return_value=True):
            parse_command_line(
                ["run", "--suite=my_suite", *args, "my_test.js"], should_configure_otel=False
            )

    def test_valid_options(self):
        self._parse("--hostShardIndex=2", "--hostShardCount=3")
        self.assertEqual((_config.HOST_SHARD_INDEX, _config.HOST_SHARD_COUNT), (2, 3))

    def test_off_by_default(self):
        self._parse()
        self.assertEqual((_config.HOST_SHARD_INDEX, _config.HOST_SHARD_COUNT), (None, None))

    def test_invalid_options_are_rejected(self):
        for args in (
            ["--hostShardIndex=0"],
            ["--hostShardCount=3"],
            ["--hostShardIndex=3", "--hostShardCount=3"],
            ["--hostShardIndex=-1", "--hostShardCount=3"],
            ["--hostShardIndex=0", "--hostShardCount=0"],
            ["--hostShardIndex=one", "--hostShardCount=3"],
        ):
            stderr = io.StringIO()
            with self.subTest(args=args), redirect_stderr(stderr):
                with self.assertRaises(SystemExit):
                    self._parse(*args)
                self.assertIn("--hostShardIndex", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
