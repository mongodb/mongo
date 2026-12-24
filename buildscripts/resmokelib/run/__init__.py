"""Command line utility for executing MongoDB tests of all kinds."""

import argparse
import collections
import json
import math
import os
import os.path
import platform
import random
import shlex
import statistics
import subprocess
import sys
import textwrap
import time
from abc import ABC, abstractmethod
from logging import Logger
from typing import Optional

import psutil
import yaml
from opentelemetry import trace
from opentelemetry.trace.status import StatusCode

from buildscripts.ciconfig.evergreen import parse_evergreen_file
from buildscripts.resmokelib import (
    config,
    configure_resmoke,
    errors,
    logging,
    reportfile,
    sighandler,
    suitesconfig,
    testing,
    utils,
)
from buildscripts.resmokelib import parser as main_parser
from buildscripts.resmokelib.plugin import PluginInterface, Subcommand
from buildscripts.resmokelib.run import (
    generate_multiversion_exclude_tags,
    list_tags,
)
from buildscripts.resmokelib.suitesconfig import get_suite_files
from buildscripts.resmokelib.testing.docker_cluster_image_builder import build_images
from buildscripts.resmokelib.testing.suite import Suite
from buildscripts.resmokelib.utils import runtime_recorder
from buildscripts.resmokelib.utils.dictionary import get_dict_value
from buildscripts.util.download_utils import get_s3_client
from buildscripts.util.golden_test_config import (
    GOLDEN_TEST_CONFIG_PATH_ENV,
    GOLDEN_TEST_OUTPUT_ROOT_PATTERN_ENV,
    GoldenTestConfig,
)
from buildscripts.util.teststats import HistoricTaskData

_INTERNAL_OPTIONS_TITLE = "Internal Options"
_MONGODB_SERVER_OPTIONS_TITLE = "MongoDB Server Options"
_BENCHMARK_ARGUMENT_TITLE = "Benchmark/Benchrun test options"
_EVERGREEN_ARGUMENT_TITLE = "Evergreen options"
_CEDAR_ARGUMENT_TITLE = "Cedar options"

TRACER = trace.get_tracer("resmoke")


class TestRunner(Subcommand):
    """The main class to run tests with resmoke."""

    def __init__(self, command: str, start_time=time.time()):
        """Initialize the Resmoke instance."""
        self.__start_time = start_time
        self.__command = command
        self._exec_logger: Optional[Logger] = None
        self._resmoke_logger: Optional[Logger] = None
        self._archive = None
        self._interrupted = False
        self._exit_code = 0
        runtime_recorder.setup_start_time(start_time)

    def _setup_logging(self):
        logging.loggers.configure_loggers()
        logging.flush.start_thread()
        self._exec_logger = logging.loggers.ROOT_EXECUTOR_LOGGER
        self._resmoke_logger = logging.loggers.new_resmoke_logger()

    def _exit_logging(self):
        if self._interrupted:
            # We want to exit as quickly as possible when interrupted by a user and therefore don't
            # bother waiting for all log output to be flushed to logkeeper.
            return

        flush_success = logging.flush.stop_thread()
        if not flush_success:
            self._resmoke_logger.error(
                "Failed to flush all logs within a reasonable amount of time, "
                "treating logs as incomplete"
            )

    def _setup_golden_test(self):
        """Pre-calculate the golden test output root pattern so that all golden tests
        end up in the same directory.

        Each jstest is executed in its own mongo shell subprocess. The C++
        golden test framework reads ``outputRootPattern`` from the YAML config
        pointed to by ``GOLDEN_TEST_CONFIG_PATH`` and replaces each ``%`` in
        the basename with a random hex digit. Because that substitution happens
        once per process, each test would otherwise produce its own
        UUID-suffixed output directory.
        """
        if GOLDEN_TEST_OUTPUT_ROOT_PATTERN_ENV in os.environ:
            return

        golden_test_cfg_path = os.environ.get(GOLDEN_TEST_CONFIG_PATH_ENV)
        if not golden_test_cfg_path:
            return

        golden_test_cfg = GoldenTestConfig.from_yaml_file(golden_test_cfg_path)
        if not golden_test_cfg.outputRootPattern or "%" not in golden_test_cfg.outputRootPattern:
            return

        # Substitute `%` placeholders only in the file name, mirroring `fs::unique_path(filename)`
        # on the C++ side.
        parent_dir, file_name = os.path.split(golden_test_cfg.outputRootPattern)
        file_name_uuid = "".join(
            random.choice("0123456789abcdef") if c == "%" else c for c in file_name
        )
        output_root = os.path.join(parent_dir, file_name_uuid)

        # Store the calculated value in the `GOLDEN_TEST_OUTPUT_ROOT_PATTERN` variable so
        # that the C++ code can reference it.
        os.environ[GOLDEN_TEST_OUTPUT_ROOT_PATTERN_ENV] = output_root

        # Create the resolved UUID directory eagerly so that
        # `buildscripts/golden_test.py latest/diff/accept` can find this run even
        # when every golden test passes.
        os.makedirs(os.path.join(output_root, "actual"), exist_ok=True)
        os.makedirs(os.path.join(output_root, "expected"), exist_ok=True)

    def execute(self):
        """Execute the 'run' subcommand."""

        self._setup_logging()

        try:
            if self.__command == "list-suites":
                self.list_suites()
            elif self.__command == "find-suites":
                self.find_suites()
            elif self.__command == "list-tags":
                self.list_tags()
            elif self.__command == "generate-multiversion-exclude-tags":
                self.generate_multiversion_exclude_tags()
            elif self.__command == "generate-matrix-suites":
                suitesconfig.generate()
            elif config.DRY_RUN == "tests":
                self.dry_run(only_included=False)
            elif config.DRY_RUN == "included-tests":
                self.dry_run(only_included=True)
            else:
                self.run_tests()
        finally:
            # self._exit_logging() may never return when the log output is incomplete.
            # Our workaround is to call os._exit().
            self._exit_logging()

    def list_suites(self):
        """List the suites that are available to execute."""
        suite_names = suitesconfig.get_named_suites()
        for suite in suite_names:
            print(suite)

    def find_suites(self):
        """List the suites that run the specified tests."""
        suites = self._get_suites()
        suites_by_test = self._find_suites_by_test(suites)
        for test in sorted(suites_by_test):
            for suite_name in suites_by_test[test]:
                print(suite_name)

    def list_tags(self):
        """
        List the tags and its documentation available in the suites.

        Note: this currently ignores composed/matrix suites as it's not obvious the suite
        a particular tag applies to.
        """
        tag_docs = {}
        out_tag_names = []
        for suite_name, suite_file in get_suite_files().items():
            # Matrix suites are ignored.
            tags_blocks = list_tags.get_tags_blocks(suite_file)

            for tags_block in tags_blocks:
                splitted_tags_block = list_tags.split_into_tags(tags_block)

                for single_tag_block in splitted_tags_block:
                    tag_name, doc = list_tags.get_tag_doc(single_tag_block)

                    if tag_name and (
                        tag_name not in tag_docs or len(doc) > len(tag_docs[tag_name])
                    ):
                        tag_docs[tag_name] = doc

                    if suite_name in config.SUITE_FILES:
                        out_tag_names.append(tag_name)

        if config.SUITE_FILES == [config.DEFAULTS["suite_files"]]:
            out_tag_docs = tag_docs
        else:
            out_tag_docs = {tag: doc for tag, doc in tag_docs.items() if tag in out_tag_names}

        self._resmoke_logger.info("Found tags in suites:%s", list_tags.make_output(out_tag_docs))

    def generate_multiversion_exclude_tags(self):
        """Generate multiversion exclude tags file."""
        generate_multiversion_exclude_tags.generate_exclude_yaml(
            config.MULTIVERSION_BIN_VERSION,
            config.EXCLUDE_TAGS_FILE_PATH,
            self._resmoke_logger,
        )

    @staticmethod
    def _find_suites_by_test(suites: list[Suite]):
        """
        Look up what other resmoke suites run the tests specified in the suites parameter.

        Return a dict keyed by test name, value is array of suite names.
        """
        memberships = {}
        test_membership = suitesconfig.create_test_membership_map()
        for suite in suites:
            for test in suite.tests:
                memberships[test] = test_membership[test]
        return memberships

    def dry_run(self, only_included=False):
        """List which tests would run and which tests would be excluded in a resmoke invocation."""
        suites = self._get_suites()
        for suite in suites:
            self._shuffle_tests(suite)
            sb = ["Tests that would be run in suite {}".format(suite.get_display_name())]
            sb.extend(suite.tests or ["(no tests)"])
            if not only_included:
                sb.append(
                    "Tests that would be excluded from suite {}".format(suite.get_display_name())
                )
                sb.extend(suite.excluded or ["(no tests)"])
            self._exec_logger.info("\n".join(sb))

    def run_tests(self):
        """Run the suite and tests specified."""
        self._setup_golden_test()

        # This code path should only execute when resmoke is running from a workload container.
        if config.REQUIRES_WORKLOAD_CONTAINER_SETUP:
            self._setup_workload_container()

        self._resmoke_logger.info(
            "verbatim resmoke.py invocation: %s", " ".join([shlex.quote(arg) for arg in sys.argv])
        )
        self._check_for_mongo_processes()

        if config.EVERGREEN_TASK_DOC:
            self._resmoke_logger.info(
                "Evergreen task documentation:\n%s", config.EVERGREEN_TASK_DOC
            )
        elif config.EVERGREEN_TASK_NAME:
            self._resmoke_logger.info("Evergreen task documentation is absent for this task.")
            task_name = utils.get_task_name_without_suffix(
                config.EVERGREEN_TASK_NAME, config.EVERGREEN_VARIANT_NAME
            )
            self._resmoke_logger.info(
                "If you are familiar with the functionality of %s task, "
                "please consider adding documentation for it in %s",
                task_name,
                os.path.join(config.CONFIG_DIR, "evg_task_doc", "evg_task_doc.yml"),
            )

        self._log_local_resmoke_invocation()
        from buildscripts.resmokelib import multiversionconstants

        multiversionconstants.log_constants(self._resmoke_logger)

        suites = None
        try:
            suites = self._get_suites()
            self._setup_archival()
            self._setup_signal_handler(suites)

            for suite in suites:
                self._interrupted = self._run_suite(suite)
                self._fail_on_test_selection_error(suite)
                if self._interrupted or (suite.options.fail_fast and suite.return_code != 0):
                    self._log_resmoke_summary(suites)
                    self.exit(suite.return_code)

            self._log_resmoke_summary(suites)

            # Exit with a nonzero code if any of the suites failed.
            exit_code = max(suite.return_code for suite in suites)
            self.exit(exit_code)
        finally:
            self._exit_archival()
            if suites:
                reportfile.write(suites)

    def _setup_workload_container(self):
        """Perform any setup needed to run this resmoke suite from within the workload container."""
        # Right now, this is only needed to setup jstestfuzz suites. We do a simple check
        # of the 'roots' and generate jstestfuzz test files if they are expected.
        #
        # If this expands, we should definitely do this more intelligently.
        # ie: run the exact bash scripts from the corresponding evergreen task defintion
        #     so that everything is setup exactly how it would be in Evergreen.

        jstestfuzz_repo_dir = "/mongo/jstestfuzz"
        jstests_dir = "/mongo/jstests"
        jstestfuzz_tests_dir = "/mongo/jstestfuzz/out"

        # Currently, you can only run one suite at a time from within a workload container
        suite = self._get_suites()[0]
        if "jstestfuzz/out/*.js" in suite.get_selector_config().get("roots", []) and not any(
            filename.endswith(".js") for filename in os.listdir(jstestfuzz_tests_dir)
        ):
            subprocess.run(
                [
                    "./src/scripts/npm_run.sh",
                    "jstestfuzz",
                    "--",
                    "--jsTestsDir",
                    jstests_dir,
                ],
                cwd=jstestfuzz_repo_dir,
                stdout=sys.stdout,
                stderr=sys.stderr,
                check=True,
            )

    def _run_suite(self, suite: Suite):
        """Run a test suite."""
        self._log_suite_config(suite)
        suite.record_suite_start()
        interrupted = self._execute_suite(suite)
        suite.record_suite_end()
        self._log_suite_summary(suite)
        return interrupted

    def _get_fuzzed_param_resmoke_invocation(self, set_parameters):
        """
        Formats fuzzed parameter resmoke string to be used in a a resmoke invocation with parameters for flags --mongo(d/s)SetParameters.

        Input:
        set_parameters - A string consisting with a key of being the parameter being fuzzed and the value being the fuzzed parameter value.
                        e.g.:
                        analyzeShardKeySplitPointExpirationSecs: 50
                        ...
                        mirrorReads:
                            samplingRate: 0.25

        Output:
        A string that can be used for an argument to --mongo(d/s)SetParameters
        e.g.:
        '{analyzeShardKeySplitPointExpirationSecs: 216, ..., mirrorReads: {samplingRate: 0.25}}'
        """

        def format_item(key, value):
            if isinstance(value, dict):
                # Recursively format nested dictionaries
                inner_items = ", ".join(format_item(k, v) for k, v in value.items())
                return f"{key}: {{{inner_items}}}"
            else:
                return f"{key}: {value}"

        set_parameters = yaml.safe_load(set_parameters)
        items = ", ".join(format_item(k, v) for k, v in set_parameters.items())
        return f"{{{items}}}"

    def _get_fuzzed_param_log_str(self, binary_name_str, set_parameters, extra_configs=False):
        """
        Formats a string containing the fuzzed parameter's name, the fuzzed parameter's values, and the fuzzed parameters' min and maxes for logging.

        Input:
        binary_name_str - A string that represents the parameters of the binary that is getting fuzzed, e.g. "mongod"
        set_parameters - A string consisting with a key of being the parameter being fuzzed and the value being the fuzzed parameter value.
                         e.g.:
                         analyzeShardKeySplitPointExpirationSecs: 50
                         ...

        Output:
        e.g.:
        analyzeShardKeySplitPointExpirationSecs: 216, 50: 1, max: 300
        min: 1, max: 16, options: [1, 4, 16]
        ...
        """
        from buildscripts.resmokelib.generate_fuzz_config.config_fuzzer_limits import (
            config_fuzzer_extra_configs,
            config_fuzzer_params,
        )

        param_limits = config_fuzzer_params[binary_name_str]
        if extra_configs:
            param_limits = config_fuzzer_extra_configs[binary_name_str]
        local_args = to_local_args()
        local_args = strip_fuzz_config_params(local_args)
        params_str = ""
        set_parameters = yaml.safe_load(set_parameters)
        for param in set_parameters:
            curr_params_str = param + ": " + str(set_parameters[param])
            # The param should be in both min and max in the case that the param has a min or a max.
            if (param in param_limits and "min" in param_limits[param]) and (
                param in param_limits and "max" in param_limits[param]
            ):
                curr_params_str += ", min: " + str(param_limits[param]["min"])
                curr_params_str += ", max: " + str(param_limits[param]["max"])

            if param in param_limits and "choices" in param_limits[param]:
                curr_params_str += ", options: " + str(param_limits[param]["choices"])
            params_str += curr_params_str + "\n"
        return params_str

    def _format_wired_tiger_engine_config_str(self, isFuzzed):
        """
        Helper function that logs the wiredTigerEngineConfigString's parameter names, parameter values, and parameters' min and maxes.
        To accept both when the wiredTigerEngineConfigStrings that are created through the fuzzer and that are passed in by the user, we have to accept both [] and () braces for the nested parameter arguments.

        This function only supports one level of WT config string nesting.

        Input:
        debug_mode=(eviction=false,realloc_exact=true,rollback_error=0,slow_checkpoint=false),eviction_checkpoint_target=4
        OR
         debug_mode=[eviction=false,realloc_exact=true,rollback_error=0,slow_checkpoint=false],eviction_checkpoint_target=4

        Output:
        debug_mode.eviction: false
        debug_mode.realloc_exact: true
        debug_mode.rollback_error: 0
        debug_mode.slow_checkpoint: false
        eviction_checkpoint_target: 4, min: 1, max: 99
        """
        from buildscripts.resmokelib.generate_fuzz_config.config_fuzzer_wt_limits import (
            config_fuzzer_params,
        )

        # check_limit_dict checks if a parameter is in a dictionary that may have the parameter's mins and maxes (limits).
        def check_limit_dict(limit_dict, param_name):
            limit_substr = ""
            if param_name in limit_dict:
                if "min" in limit_dict[curr_param_name] and "max" in limit_dict[param_name]:
                    limit_substr += (
                        ", min: "
                        + str(limit_dict[param_name]["min"])
                        + ", max: "
                        + str(limit_dict[param_name]["max"])
                    )
                if "choices" in limit_dict[param_name]:
                    limit_substr += ", options: " + str(wt_table_params[curr_param_name]["choices"])
            return limit_substr

        wt_table_params = config_fuzzer_params["wt_table"]
        wt_params = config_fuzzer_params["wt"]
        wt_engine_config_str = []
        curr_param_name = ""
        current_word = ""
        curr_paren_word = ""

        prev_word_closing_paren = False
        # Parsing the WiredTiger configuration string, accounting for when there is one-level nested arguments.
        for char in str(config.WT_ENGINE_CONFIG):
            if char == "(" or char == "[":
                curr_paren_word = current_word[: len(current_word) - 2]
                current_word = ""
            elif char == "=":
                curr_param_name = current_word
                current_word += ": "
            elif char in (",", ")", "]"):
                # Checks both the wt_table_params and wt_params to see if the current parameters has limits in either of these limit dictionaries.
                # check_limit_dict returns an empty string if there are no limits found in a dictionary, so we can append results from
                # checking both limit dictionaries.
                # Only checks the limits when it is a fuzzed parameter.
                limit_substr = ""
                if isFuzzed:
                    limit_substr += check_limit_dict(wt_table_params, curr_param_name)
                    limit_substr += check_limit_dict(wt_params, curr_param_name)
                if not prev_word_closing_paren:
                    if curr_paren_word != "":
                        wt_engine_config_str.append(
                            curr_paren_word + "." + current_word.strip() + limit_substr
                        )
                    else:
                        wt_engine_config_str.append(current_word.strip() + limit_substr)

                if char == ")" or char == "]":
                    prev_word_closing_paren = True
                    curr_paren_word = ""
                else:
                    prev_word_closing_paren = False

                current_word = ""
            else:
                current_word += char
        if current_word:
            wt_engine_config_str.append(current_word.strip())

        return "\n".join(wt_engine_config_str) + "\n"

    def _format_config_str(self, config_str):
        pairs = config_str.split(",")
        formatted_lines = []
        for pair in pairs:
            if "=" in pair:
                key, value = pair.split("=")
                formatted_lines.append(f"{key}: {value}")
        return "\n".join(formatted_lines) + "\n"

    def _log_local_resmoke_invocation(self):
        """Log local resmoke invocation example."""

        # We want to log the following parameters when the config fuzzer is run locally, which is why we log them before the Evergreen check.
        if config.FUZZ_MONGOD_CONFIGS or config.FUZZ_MONGOS_CONFIGS:
            self._resmoke_logger.info("configFuzzSeed: %s\n", str(config.CONFIG_FUZZ_SEED))

        if config.FUZZ_MONGOD_CONFIGS:
            params_str = self._get_fuzzed_param_log_str("mongod", config.MONGOD_SET_PARAMETERS)
            self._resmoke_logger.info("Fuzzed mongodSetParameters:\n%s", params_str)

        if config.FUZZ_MONGOD_CONFIGS:
            params_str = self._get_fuzzed_param_log_str(
                "mongod", utils.dump_yaml(config.MONGOD_EXTRA_CONFIG), extra_configs=True
            )
            self._resmoke_logger.info("Fuzzed mongod extra configs:\n%s", params_str)

        if config.FUZZ_MONGOS_CONFIGS:
            params_str = self._get_fuzzed_param_log_str("mongos", config.MONGOS_SET_PARAMETERS)
            self._resmoke_logger.info("Fuzzed mongosSetParameters:\n%s", params_str)

        if config.WT_ENGINE_CONFIG:
            self._resmoke_logger.info(
                "wiredTigerEngineConfigString:\n%s",
                self._format_wired_tiger_engine_config_str(config.FUZZ_MONGOD_CONFIGS),
            )

        if config.WT_COLL_CONFIG:
            self._resmoke_logger.info(
                "wiredTigerCollectionConfigString:\n%s",
                self._format_config_str(config.WT_COLL_CONFIG),
            )

        if config.WT_INDEX_CONFIG:
            self._resmoke_logger.info(
                "wiredTigerIndexConfigString:\n%s", self._format_config_str(config.WT_INDEX_CONFIG)
            )

        # We don't need to return the resmoke invocation if we aren't running on evergreen.
        if not config.EVERGREEN_TASK_ID:
            self._resmoke_logger.info(
                "Skipping local invocation because evergreen task id was not provided."
            )
            return

        if not os.path.exists(config.EVERGREEN_PROJECT_CONFIG_PATH):
            self._resmoke_logger.warning(
                "Skipping local invocation because the Evergreen config '%s' does not exist.",
                config.EVERGREEN_PROJECT_CONFIG_PATH,
            )
            return

        evg_conf = parse_evergreen_file(config.EVERGREEN_PROJECT_CONFIG_PATH)

        suite = self._get_suites()[0]
        suite_name = config.ORIGIN_SUITE or suite.get_name()

        # try to find the evergreen task from the resmoke suite name
        task = evg_conf.get_task(suite_name) or evg_conf.get_task(f"{suite_name}_gen")

        multiversion_bin_version = None
        # Some evergreen task names do not reflect what suite names they run.
        # The suite names should be in the evergreen functions in this case
        if task is None:
            for current_task in evg_conf.tasks:
                func = (
                    current_task.find_func_command("run tests")
                    or current_task.find_func_command("generate resmoke tasks")
                    or current_task.find_func_command("run benchmark tests")
                )
                if func and get_dict_value(func, ["vars", "suite"]) == suite_name:
                    task = current_task
                    break

                func = current_task.find_func_command("initialize multiversion tasks")
                if not func:
                    continue
                for subtask in func["vars"]:
                    if subtask == suite_name:
                        task = current_task
                        multiversion_bin_version = func["vars"][subtask]
                        break

                if task:
                    break

        # Skip mongod/mongos set parameters - they'll be conditionally re-added below if non-empty
        skip_args = ["mongod_set_parameters", "mongos_set_parameters"]
        local_args = to_local_args(additional_skipped_args=skip_args)
        local_args = strip_fuzz_config_params(local_args)

        # We have two lines that are provided to the user. The local_resmoke_invocation has the --configFuzzSeed and --fuzzMongo(d/s)Configs
        # local_resmoke_invocation_with_params directly includes the engine, index, and collection storage engine configuration.
        local_resmoke_invocation = (
            f"{os.path.join('buildscripts', 'resmoke.py')} {' '.join(local_args)}"
        )
        local_resmoke_invocation_with_params = (
            f"{os.path.join('buildscripts', 'resmoke.py')} {' '.join(local_args)}"
        )

        if config.FUZZ_MONGOD_CONFIGS or config.FUZZ_MONGOS_CONFIGS:
            local_resmoke_invocation += f" --configFuzzSeed={str(config.CONFIG_FUZZ_SEED)}"

        if config.FUZZ_MONGOD_CONFIGS:
            local_resmoke_invocation += f" --fuzzMongodConfigs={config.FUZZ_MONGOD_CONFIGS}"

        if config.FUZZ_MONGOS_CONFIGS:
            local_resmoke_invocation += f" --fuzzMongosConfigs={config.FUZZ_MONGOS_CONFIGS}"

        if config.WT_ENGINE_CONFIG:
            # Make the engine_config_str correctly formatted for the resmoke output by replacing round braces with square braces.
            local_resmoke_invocation_with_params += f" --wiredTigerEngineConfigString '{config.WT_ENGINE_CONFIG.replace('(', '[').replace(')', ']')}'"

        if config.WT_COLL_CONFIG:
            local_resmoke_invocation_with_params += (
                f" --wiredTigerCollectionConfigString '{config.WT_COLL_CONFIG}'"
            )

        if config.WT_INDEX_CONFIG:
            local_resmoke_invocation_with_params += (
                f" --wiredTigerIndexConfigString '{config.WT_INDEX_CONFIG}'"
            )

        if config.MONGOD_SET_PARAMETERS and config.MONGOD_SET_PARAMETERS != "{}":
            local_resmoke_invocation_with_params += f" --mongodSetParameters='{self._get_fuzzed_param_resmoke_invocation(config.MONGOD_SET_PARAMETERS)}'"

        if config.MONGOD_EXTRA_CONFIG:
            for k, v in config.MONGOD_EXTRA_CONFIG.items():
                if v is True:
                    local_resmoke_invocation_with_params += f" --{k}"
                elif v:  # truthy but not True
                    local_resmoke_invocation_with_params += f" --{k}={v}"

        if config.MONGOS_SET_PARAMETERS and config.MONGOS_SET_PARAMETERS != "{}":
            local_resmoke_invocation_with_params += f" --mongosSetParameters='{self._get_fuzzed_param_resmoke_invocation(config.MONGOS_SET_PARAMETERS)}'"

        if multiversion_bin_version:
            default_tag_file = config.DEFAULTS["exclude_tags_file_path"]
            local_resmoke_invocation += f" --tagFile={default_tag_file}"
            local_resmoke_invocation_with_params += f" --tagFile={default_tag_file}"

        resmoke_env_options = ""
        if os.path.exists("resmoke_env_options.txt"):
            with open("resmoke_env_options.txt") as fin:
                resmoke_env_options = fin.read().strip()

        local_resmoke_invocation = f"{resmoke_env_options} {local_resmoke_invocation}"
        if config.FUZZ_MONGOD_CONFIGS or config.FUZZ_MONGOS_CONFIGS:
            self._resmoke_logger.info(
                "resmoke.py invocation for local usage: %s", local_resmoke_invocation
            )

        local_resmoke_invocation_with_params = (
            f"{resmoke_env_options} {local_resmoke_invocation_with_params}"
        )
        self._resmoke_logger.info(
            "resmoke.py invocation with params for local usage: %s",
            local_resmoke_invocation_with_params,
        )

        if task is None:
            self._resmoke_logger.warning(
                "Skipping local-resmoke-invocation.txt because no evergreen task definition could"
                " be found for %s.",
                suite_name,
            )
            return

        try:
            lines = []

            is_multiversion = "multiversion" in task.tags
            generate_func = task.find_func_command("generate resmoke tasks")
            is_jstestfuzz = False
            if generate_func:
                is_jstestfuzz = get_dict_value(generate_func, ["vars", "is_jstestfuzz"]) == "true"

            if is_multiversion:
                lines.append("# DISCLAIMER:")
                lines.append(
                    "#     The `db-contrib-tool` command downloads the latest last-continuous/lts mongo shell binaries available in CI."
                )
                if multiversion_bin_version:
                    lines.append(
                        "#     The generated `multiversion_exclude_tags.yml` is dependent on the `backports_required_for_multiversion_tests.yml` file of the last-continuous/lts mongo shell binary git commit."
                    )
                lines.append(
                    "#     If there have been new commits to last-continuous/lts, the excluded tests & binaries may be slightly different on this task vs locally."
                )
            if is_jstestfuzz:
                lines.append(
                    "# This is a jstestfuzz suite and is dependent on the generated tests specific to this task execution."
                )

            if suite.get_description():
                lines.append(f"# {suite.get_description()}")

            lines.append(
                "# Having trouble reproducing your failure with this? Feel free to reach out in #server-testing."
            )
            lines.append("")
            if is_multiversion:
                if not os.path.exists("local-db-contrib-tool-invocation.txt"):
                    raise RuntimeError(
                        "ERROR: local-db-contrib-tool-invocation.txt does not exist for multiversion task"
                    )

                with open("local-db-contrib-tool-invocation.txt", "r") as fh:
                    db_contrib_tool_invocation = fh.read().strip() + " && \\"
                    lines.append(db_contrib_tool_invocation)

                if multiversion_bin_version:
                    generate_tag_file_invocation = f"buildscripts/resmoke.py generate-multiversion-exclude-tags --oldBinVersion={multiversion_bin_version} && \\"
                    lines.append(generate_tag_file_invocation)

            if is_jstestfuzz:
                download_url = f"https://mciuploads.s3.amazonaws.com/{config.EVERGREEN_PROJECT_NAME}/{config.EVERGREEN_VARIANT_NAME}/{config.EVERGREEN_REVISION}/jstestfuzz/{config.EVERGREEN_TASK_ID}-{config.EVERGREEN_EXECUTION}.tgz"
                jstestfuzz_dir = "jstestfuzz/"
                jstests_tar = "jstests.tgz"
                lines.append(f"mkdir -p {jstestfuzz_dir} && \\")
                lines.append(f"rm -rf {jstestfuzz_dir}* && \\")
                lines.append(f"wget '{download_url}' -O {jstests_tar} && \\")
                lines.append(f"tar -xf {jstests_tar} -C {jstestfuzz_dir} && \\")
                lines.append(f"rm {jstests_tar} && \\")

            if config.FUZZ_MONGOD_CONFIGS or config.FUZZ_MONGOS_CONFIGS:
                lines.append(local_resmoke_invocation)
                lines.append("\n")
            lines.append(local_resmoke_invocation_with_params)

            with open("local-resmoke-invocation.txt", "w") as fh:
                fh.write("\n".join(lines))

        except Exception:
            if config.EVERGREEN_PROJECT_NAME and config.EVERGREEN_PROJECT_NAME.startswith(
                "mongodb-mongo-"
            ):
                raise
            else:
                self._resmoke_logger.warning(
                    "Could not write local-resmoke-invocation.txt file, this evergreen project is likely not configured to support it."
                )

    def _check_for_mongo_processes(self):
        """Check for existing mongo processes as they could interfere with running the tests."""

        if config.AUTO_KILL == "off" or config.SHELL_CONN_STRING is not None:
            return

        rogue_procs = []
        # Iterate over all running process
        for proc in psutil.process_iter():
            try:
                parent_resmoke_pid = proc.environ().get("RESMOKE_PARENT_PROCESS")
                parent_resmoke_ctime = proc.environ().get("RESMOKE_PARENT_CTIME")
                if not parent_resmoke_pid:
                    continue
                if platform.system() == "Darwin":
                    # On macOS, 'psutil.Process.environ' gives non-sensical output if the calling process
                    # does not have permission/entitlement to do so. Refer to the doc for psutil at
                    # https://psutil.readthedocs.io/en/stable/#psutil.Process.environ.
                    # Worst case, it returns the environment variables of a different process,
                    # which may unluckily contain RESMOKE_PARENT_PROCESS. To avoid attempting to kill arbitrary
                    # processes, double-check the environment against the results from 'ps'. Double-check rather
                    # than use ps for all processes because the subprocess handling is slower in the common case
                    # where there are no rogue resmoke processes.
                    cmd = ["ps", "-E", str(proc.pid)]
                    ps_proc = subprocess.run(cmd, capture_output=True)
                    if (
                        f"RESMOKE_PARENT_PROCESS={parent_resmoke_pid}"
                        not in ps_proc.stdout.decode()
                    ):
                        continue
                if psutil.pid_exists(int(parent_resmoke_pid)):
                    # Double check `parent_resmoke_pid` is really a rooting resmoke process. Having
                    # the RESMOKE_PARENT_PROCESS environment variable proves it is a process which
                    # was spawned through resmoke. Only a resmoke process has RESMOKE_PARENT_PROCESS
                    # as the value of its own PID.
                    parent_resmoke_proc = psutil.Process(int(parent_resmoke_pid))
                    if parent_resmoke_ctime == str(parent_resmoke_proc.create_time()):
                        continue

                rogue_procs.append(proc)

            except (psutil.NoSuchProcess, psutil.AccessDenied, psutil.ZombieProcess):
                pass

        if rogue_procs:
            msg = "detected existing mongo processes. Please clean up these processes as they may affect tests:"

            if config.AUTO_KILL == "on":
                msg += textwrap.dedent(
                    """\

                    Congratulations, you have selected auto kill mode:
                    HASTA LA VISTA MONGO"""
                    + r"""
                                          ______
                                         <((((((\\\
                                         /      . }\
                                         ;--..--._|}
                      (\                 '--/\--'  )
                       \\                | '-'  :'|
                        \\               . -==- .-|
                         \\               \.__.'   \--._
                         [\\          __.--|       //  _/'--.
                         \ \\       .'-._ ('-----'/ __/      \\
                          \ \\     /   __>|      | '--.       |
                           \ \\   |   \   |     /    /       /
                            \ '\ /     \  |     |  _/       /
                             \  \       \ |     | /        /
                              \  \      \        /
                    """
                )
                print(f"WARNING: {msg}")
            else:
                self._resmoke_logger.error("ERROR: %s", msg)

            def describe_exe(proc: psutil.Process) -> str:
                try:
                    return proc.exe()
                except (psutil.NoSuchProcess, psutil.AccessDenied, psutil.ZombieProcess) as exc:
                    return f"<unavailable: {type(exc).__name__}>"

            for proc in rogue_procs:
                if config.AUTO_KILL == "on":
                    proc_msg = f"    Target acquired: pid: {str(proc.pid).ljust(5)} name: {describe_exe(proc)}"
                    try:
                        proc.kill()
                    except (psutil.NoSuchProcess, psutil.AccessDenied, psutil.ZombieProcess) as exc:
                        proc_msg += f" - target escaped: {type(exc).__name__}"
                    else:
                        proc_msg += " - target destroyed\n"
                    print(proc_msg)

                else:
                    self._resmoke_logger.error(
                        "    pid: %s name: %s", str(proc.pid).ljust(5), describe_exe(proc)
                    )

            if config.AUTO_KILL == "on":
                print("I'll be back...\n")
            else:
                raise errors.ResmokeError(
                    textwrap.dedent("""\
                Failing because existing mongo processes detected.
                You can use --autoKillResmokeMongo=on to automatically kill the processes,
                or --autoKillResmokeMongo=off to ignore them.
                """)
                )

    def _log_resmoke_summary(self, suites):
        """Log a summary of the resmoke run."""
        time_taken = time.time() - self.__start_time
        if len(config.SUITE_FILES) > 1:
            testing.suite.Suite.log_summaries(self._resmoke_logger, suites, time_taken)

    def _log_suite_summary(self, suite: Suite):
        """Log a summary of the suite run."""
        self._resmoke_logger.info("=" * 80)
        self._resmoke_logger.info(
            "Summary of %s suite: %s", suite.get_display_name(), self._get_suite_summary(suite)
        )

    @TRACER.start_as_current_span("run.__init__._execute_suite")
    def _fail_on_test_selection_error(self, suite: Suite):
        """Fail the run if the suite's test selection file was unusable.

        The tests have already run by this point -- a broken selection step costs coverage
        nothing, because the suite falls back to running everything -- but it must not pass
        quietly, or selection could stay broken indefinitely while builds look green.
        """
        if not suite.tss_selection_error:
            return
        self._resmoke_logger.error(
            "Failing %s: %s", suite.get_display_name(), suite.tss_selection_error
        )
        suite.return_code = max(suite.return_code or 0, 2)

    def _execute_suite(self, suite: Suite) -> bool:
        """Execute a suite and return True if interrupted, False otherwise."""
        execute_suite_span = trace.get_current_span()
        execute_suite_span.set_attributes(attributes=suite.get_suite_otel_attributes())
        self._shuffle_tests(suite)

        # During "docker image build", we are not actually running any tests, so we do not care if there are no tests.
        # Specifically, when building the images for a jstestfuzz external SUT the jstestfuzz test files will not exist yet -- but we still want to
        # build the external SUT infrastructure. The jstestfuzz tests will be generated at runtime via the `_setup_workload_container` method when
        # actually running resmoke from within the workload container against the jstestfuzz external SUT.
        if not config.DOCKER_COMPOSE_BUILD_IMAGES and not suite.tests:
            self._exec_logger.info("Skipping %s, no tests to run", suite.test_kind)
            suite.return_code = 0
            execute_suite_span.set_status(StatusCode.OK)
            execute_suite_span.set_attributes(
                {
                    Suite.METRIC_NAMES.RETURN_CODE: suite.return_code,
                    Suite.METRIC_NAMES.RETURN_STATUS: "skipped",
                }
            )
            return False

        executor_config = suite.get_executor_config()
        if config.FUZZ_RUNTIME_STRESS in ("cpu", "all"):
            executor_config.setdefault("hooks", []).append({"class": "FuzzRuntimeStress"})
        if config.FUZZ_RUNTIME_STRESS in ("signals", "all"):
            executor_config.setdefault("hooks", []).append({"class": "PeriodicStackTrace"})
        if config.NO_HOOKS:
            executor_config["hooks"] = []

        try:
            executor = testing.executor.TestSuiteExecutor(
                self._exec_logger, suite, archive_instance=self._archive, **executor_config
            )
            # If this is a "docker compose build", we just build the docker compose images for
            # this resmoke configuration and exit.
            if config.DOCKER_COMPOSE_BUILD_IMAGES:
                build_images(suite.get_name(), executor._jobs[0].fixture)
                suite.return_code = 0
            else:
                executor.run()
        except (errors.UserInterrupt, errors.LoggerRuntimeConfigError) as err:
            self._exec_logger.error(
                "Encountered an error when running %ss of suite %s: %s",
                suite.test_kind,
                suite.get_display_name(),
                err,
            )
            suite.return_code = err.EXIT_CODE
            return_status = (
                "user_interrupt"
                if isinstance(err, errors.UserInterrupt)
                else "logger_runtime_config"
            )
            execute_suite_span.set_status(StatusCode.ERROR, description=return_status)
            execute_suite_span.set_attributes(
                {
                    Suite.METRIC_NAMES.RETURN_CODE: suite.return_code,
                    Suite.METRIC_NAMES.RETURN_STATUS: return_status,
                }
            )
            return True
        except OSError as err:
            self._exec_logger.error("Encountered an OSError: %s", err)
            suite.return_code = 74  # Exit code for OSError on POSIX systems.
            return_status = "os_error"
            execute_suite_span.set_status(StatusCode.ERROR, description=return_status)
            execute_suite_span.set_attributes(
                {
                    Suite.METRIC_NAMES.RETURN_CODE: suite.return_code,
                    Suite.METRIC_NAMES.RETURN_STATUS: return_status,
                    Suite.METRIC_NAMES.ERRORNO: err.errno,
                }
            )
            return True
        except:
            self._exec_logger.exception(
                "Encountered an error when running %ss of suite %s.",
                suite.test_kind,
                suite.get_display_name(),
            )
            suite.return_code = 2
            return_status = "unknown_error"
            execute_suite_span.set_status(StatusCode.ERROR, description=return_status)
            execute_suite_span.set_attributes(
                {
                    Suite.METRIC_NAMES.RETURN_CODE: suite.return_code,
                    Suite.METRIC_NAMES.RETURN_STATUS: return_status,
                }
            )
            return False
        execute_suite_span.set_status(StatusCode.OK)
        execute_suite_span.set_attributes(
            {
                Suite.METRIC_NAMES.RETURN_CODE: suite.return_code,
                Suite.METRIC_NAMES.RETURN_STATUS: "success",
            }
        )
        return False

    class ShuffleStrategy(ABC):
        @abstractmethod
        def shuffle(self, tests):
            pass

    class RandomShuffle(ShuffleStrategy):
        """A completely random shuffle."""

        def shuffle(self, tests):
            random.shuffle(tests)
            return tests

    class LongestFirstPartialShuffle(ShuffleStrategy):
        """
        A partial shuffle that prioritizes starting longer running tests earlier.

        For an illustration of typical shuffling results, see the test for this
        in buildscripts/tests/resmokelib/run/test_shuffle_tests.py
        """

        # How strongly a long running test is pulled towards the front of the run. The weight of
        # a test is this factor times sqrt(number of tests) times its standard deviations above
        # the mean runtime. Scaling this way keeps the ordering from collapsing to a
        # near-deterministic longest-first sort in large suites, while still placing the longest
        # tests within the first percent or so of the run. The weight is never scaled by more
        # than len(tests), so small suites are unchanged.
        STIFFNESS_FACTOR = 4.0

        # Runtime distributions are long tailed, so a single test can be dozens of standard
        # deviations above the mean and swamp every other weight. Clamping keeps the handful of
        # long tests competing with each other for the front of the run.
        MAX_STDEVS_ABOVE_MEAN = 6.0

        def __init__(self, historic_task_data: HistoricTaskData):
            self.runtimes_historic = {}
            for result in historic_task_data.historic_test_results:
                self.runtimes_historic[result.test_name] = result.avg_duration

        def shuffle(self, tests):
            """
            Performs a weighted_shuffle, where tests with a higher weight are more likely to be started earlier.
            The weight is determined by how many standard deviations above the mean runtime a particular test is.
            All tests below the mean or without historic data are equal weighted.
            """
            total, mean, stdev = self.compute_stats(tests)
            if not total:
                # Zero tests had historic runtime information
                return TestRunner.RandomShuffle().shuffle(tests)
            scale = min(len(tests), self.STIFFNESS_FACTOR * math.sqrt(len(tests)))
            arr = []
            for test in tests:
                if test in self.runtimes_historic:
                    stdevs_above_mean = min(
                        (self.runtimes_historic[test] - mean) / stdev, self.MAX_STDEVS_ABOVE_MEAN
                    )
                    weight = max(
                        stdevs_above_mean * scale, 1
                    )  # max(_, 1) ensures positive, non-zero weight.
                else:
                    weight = 1
                arr.append((test, weight))
            return self.weighted_shuffle(arr)

        def compute_stats(self, tests):
            total = 0
            runtimes = []
            for test in tests:
                if not isinstance(test, str):
                    # `test` is itself many tests, in parallel_fsm_workload_test suites
                    return None, None, None
                if test in self.runtimes_historic:
                    total += self.runtimes_historic[test]
                    runtimes.append(self.runtimes_historic[test])
            if len(runtimes) < 2:
                # There is not enough tests with historic data to compute stdev
                return None, None, None
            mean = statistics.mean(runtimes)
            stdev = statistics.stdev(runtimes)
            if not stdev:
                # Every test with historic data ran for the same amount of time, so there is no
                # long test to prioritize and no meaningful scale to weight tests against.
                return None, None, None
            return total, mean, stdev

        def weighted_shuffle(self, arr):
            """Shuffle an array of tuples (element, weight). Weights should be positive, non-zero."""
            for i, _ in enumerate(arr):
                v = self.weighted_index_choice(arr[i:])
                arr[i + v], arr[i] = arr[i], arr[i + v]
            return [test for test, _ in arr]

        def weighted_index_choice(self, arr):
            total_weight = sum(weight for _, weight in arr)
            choice = random.random() * total_weight
            i = 0
            cur = 0
            while True:
                weight = arr[i][1]
                cur += weight
                if choice <= cur:
                    return i
                i += 1

    def _shuffle_tests(self, suite: Suite):
        """Shuffle the tests if the shuffle cli option was set."""
        random.seed(config.RANDOM_SEED)
        if not config.SHUFFLE_STRATEGY:
            return
        self._exec_logger.info(
            "Shuffling order of tests for %ss in suite %s. The seed is %d.",
            suite.test_kind,
            suite.get_display_name(),
            config.RANDOM_SEED,
        )
        suite.tests = config.SHUFFLE_STRATEGY.shuffle(suite.tests)

    def _get_suites(self) -> list[Suite]:
        """Return the list of suites for this resmoke invocation."""
        try:
            return suitesconfig.get_suites(config.SUITE_FILES, config.TEST_FILES)
        except errors.SuiteNotFound as err:
            self._resmoke_logger.error("Failed to parse YAML suite definition: %s", str(err))
            self.list_suites()
            self.exit(1)
        except errors.InvalidMatrixSuiteError as err:
            self._resmoke_logger.error("Failed to get matrix suite: %s", str(err))
            self.exit(1)
        except errors.TestExcludedFromSuiteError as err:
            self._resmoke_logger.error(
                "Cannot run excluded test in suite config. Use '--force-excluded-tests' to override: %s",
                str(err),
            )
            self.exit(1)
        return []

    def _log_suite_config(self, suite: Suite):
        sb = [
            "YAML configuration of suite {}".format(suite.get_display_name()),
            utils.dump_yaml({"test_kind": suite.get_test_kind_config()}),
            "",
            utils.dump_yaml({"executor": suite.get_executor_config()}),
            "",
            utils.dump_yaml({"logging": config.LOGGING_CONFIG}),
        ]
        if config.SHARD_INDEX is None:
            # Only dump the selector config if sharding is not being used.
            # When sharding is used, the tests for the current shard will
            # be a subset of the selector config, and are logged later.
            sb += [
                "",
                utils.dump_yaml({"selector": suite.get_selector_config()}),
            ]
        self._resmoke_logger.info("\n".join(sb))

    @staticmethod
    def _get_suite_summary(suite: Suite):
        """Return a summary of the suite run."""
        sb: list[str] = []
        suite.summarize(sb)
        return "\n".join(sb)

    def _setup_signal_handler(self, suites: list[Suite]):
        """Set up a SIGUSR1 signal handler that logs a test result summary and a thread dump."""
        sighandler.register(self._resmoke_logger, suites, self.__start_time)

    def _setup_archival(self):
        """Set up the archival feature if enabled in the cli options."""
        if config.ARCHIVE_FILE:
            match config.ARCHIVE_MODE:
                case "s3":
                    base_path = "{}/{}/{}/datafiles/{}-".format(
                        config.EVERGREEN_PROJECT_NAME,
                        config.EVERGREEN_VARIANT_NAME,
                        config.EVERGREEN_REVISION,
                        config.EVERGREEN_TASK_ID,
                    )
                    archive_strategy = utils.archival.ArchiveToS3(
                        config.ARCHIVE_BUCKET, base_path, get_s3_client(), self._exec_logger
                    )
                case "directory":
                    archive_strategy = utils.archival.ArchiveToDirectory(
                        config.ARCHIVE_DIRECTORY, self._exec_logger
                    )
                case "test_archival":
                    archive_strategy = utils.archival.TestArchival(self._exec_logger)
            self._archive = utils.archival.Archival(
                archival_json_file=config.ARCHIVE_FILE,
                limit_size_mb=config.ARCHIVE_LIMIT_MB,
                limit_files=config.ARCHIVE_LIMIT_TESTS,
                logger=self._exec_logger,
                archive_strategy=archive_strategy,
            )

    def _exit_archival(self):
        """Finish up archival tasks before exit if enabled in the cli options."""
        if self._archive and not self._interrupted:
            self._archive.exit()

    def exit(self, exit_code: int):
        """Exit with the provided exit code."""
        self._exit_code = exit_code
        self._resmoke_logger.info("Exiting with code: %d", exit_code)
        sys.exit(exit_code)


_TagInfo = collections.namedtuple("_TagInfo", ["tag_name", "evergreen_aware", "suite_options"])


class TestRunnerEvg(TestRunner):
    """Execute Main class.

    A class for executing potentially multiple resmoke.py test suites in a way that handles
    additional options for running unreliable tests in Evergreen.
    """

    RESOURCE_INTENSIVE_TAG = _TagInfo(
        tag_name="resource_intensive",
        evergreen_aware=False,
        suite_options=config.SuiteOptions.ALL_INHERITED._replace(  # type: ignore
            num_jobs=1
        ),
    )

    @staticmethod
    def _make_evergreen_aware_tags(tag_name):
        """Return a list of resmoke.py tags.

        This list is for task, variant, and distro combinations in Evergreen.
        """

        tags_format = ["{tag_name}"]

        if config.EVERGREEN_TASK_NAME is not None:
            tags_format.append("{tag_name}|{task_name}")

            if config.EVERGREEN_VARIANT_NAME is not None:
                tags_format.append("{tag_name}|{task_name}|{variant_name}")

                if config.EVERGREEN_DISTRO_ID is not None:
                    tags_format.append("{tag_name}|{task_name}|{variant_name}|{distro_id}")

        return [
            tag.format(
                tag_name=tag_name,
                task_name=config.EVERGREEN_TASK_NAME,
                variant_name=config.EVERGREEN_VARIANT_NAME,
                distro_id=config.EVERGREEN_DISTRO_ID,
            )
            for tag in tags_format
        ]

    @classmethod
    def _make_tag_combinations(cls):
        """Return a list of (tag, enabled) pairs.

        These pairs represent all possible combinations of all possible pairings
        of whether the tags are enabled or disabled together.
        """

        combinations = []

        combinations.append(("resource intensive", [(cls.RESOURCE_INTENSIVE_TAG, True)]))
        combinations.append(("not resource intensive", [(cls.RESOURCE_INTENSIVE_TAG, False)]))

        return combinations

    def _get_suites(self) -> list[Suite]:
        """Return a list of resmokelib.testing.suite.Suite instances to execute.

        For every resmokelib.testing.suite.Suite instance returned by resmoke.Main._get_suites(),
        multiple copies of that test suite are run using different resmokelib.config.SuiteOptions()
        depending on whether each tag in the combination is enabled or not.
        """

        suites = []

        for suite in TestRunner._get_suites(self):
            if suite.test_kind != "js_test":
                # Tags are only support for JavaScript tests, so we leave the test suite alone when
                # running any other kind of test.
                suites.append(suite)
                continue

            for tag_desc, tag_combo in self._make_tag_combinations():
                suite_options_list = []

                for tag_info, enabled in tag_combo:
                    if tag_info.evergreen_aware:
                        tags = self._make_evergreen_aware_tags(tag_info.tag_name)
                        include_tags = {"$anyOf": tags}
                    else:
                        include_tags = tag_info.tag_name

                    if enabled:
                        suite_options = tag_info.suite_options._replace(include_tags=include_tags)
                    else:
                        suite_options = config.SuiteOptions.ALL_INHERITED._replace(
                            include_tags={"$not": include_tags}
                        )

                    suite_options_list.append(suite_options)

                suite_options = config.SuiteOptions.combine(*suite_options_list)
                suite_options = suite_options._replace(description=tag_desc)
                suites.append(suite.with_options(suite_options))

        return suites


class RunPlugin(PluginInterface):
    """Interface to parsing."""

    def add_subcommand(self, subparsers):
        """
        Add subcommand parser.

        :param subparsers: argparse subparsers
        """
        RunPlugin._add_run(subparsers)
        RunPlugin._add_list_suites(subparsers)
        RunPlugin._add_generate(subparsers)
        RunPlugin._add_find_suites(subparsers)
        RunPlugin._add_list_tags(subparsers)
        RunPlugin._add_generate_multiversion_exclude_tags(subparsers)

    def parse(self, subcommand, parser, parsed_args, should_configure_otel=True, **kwargs):
        """
        Return Run Subcommand if command is one we recognize.

        :param subcommand: equivalent to parsed_args.command
        :param parser: parser used
        :param parsed_args: output of parsing
        :param kwargs: additional args
        :return: None or a Subcommand
        """
        if subcommand in (
            "find-suites",
            "list-suites",
            "list-tags",
            "run",
            "generate-multiversion-exclude-tags",
            "generate-matrix-suites",
        ):
            configure_resmoke.validate_and_update_config(parser, parsed_args, should_configure_otel)
            if subcommand in ("run", "generate-multiversion-exclude-tags"):
                from buildscripts.resmokelib import multiversionconstants

                multiversionconstants.get_multiversion_service(
                    manifest_loader=multiversionconstants._read_installed_downloads
                )
            if config.EVERGREEN_TASK_ID is not None:
                return TestRunnerEvg(subcommand, **kwargs)
            else:
                return TestRunner(subcommand, **kwargs)
        return None

    @classmethod
    def _add_run(cls, subparsers: argparse._SubParsersAction):
        """Create and add the parser for the Run subcommand."""
        parser = subparsers.add_parser("run", help="Runs the specified tests.")

        parser.set_defaults(
            dry_run="off",
            shuffle="auto",
            stagger_jobs="off",
            majority_read_concern="on",
            no_hooks=False,
        )

        parser.add_argument(
            "test_files", metavar="TEST_FILES", nargs="*", help="Explicit test files to run"
        )

        parser.add_argument(
            "--suites",
            dest="suite_files",
            metavar="SUITE1,SUITE2",
            help=(
                "Comma separated list of YAML files that each specify the configuration"
                " of a suite. If the file is located in the resmokeconfig/suites/"
                " directory, then the basename without the .yml extension can be"
                " specified, e.g. 'core'. If a list of files is passed in as"
                " positional arguments, they will be run using the suites'"
                " configurations."
            ),
        )

        parser.add_argument(
            "--no-hooks",
            dest="no_hooks",
            action="store_true",
            help=("Disables all test executor hooks. This is useful for debugging purposes."),
        )

        parser.add_argument(
            "--messageFilterPlugin",
            dest="message_filter_plugin",
            action="store_true",
            help=(
                "Loads the MFP plugin into every mongod/mongos process started by resmoke. "
                "Requires the plugin .so to be present in dist-test/lib/, "
                "bazel-bin/install-dist-test/lib/, or "
                "bazel-bin/src/mongo/db/modules/enterprise/src/mfp/plugin/."
            ),
        )

        parser.add_argument(
            "--autoKillResmokeMongo",
            dest="auto_kill",
            choices=["on", "error", "off"],
            default="on",
            help=(
                "When resmoke starts up, existing mongo processes created from resmoke "
                " could cause issues when running tests. This option causes resmoke to kill"
                " the existing processes and continue running the test, or if 'error' option"
                " is used, prints the offending processes and fails the test."
            ),
        )

        parser.add_argument(
            "--installDir",
            dest="install_dir",
            metavar="INSTALL_DIR",
            help="Directory to search for MongoDB binaries",
        )

        parser.add_argument(
            "--alwaysUseLogFiles",
            dest="always_use_log_files",
            action="store_true",
            help=(
                "Logs server output to a file located in the db path and prevents the"
                " cleaning of dbpaths after testing. Note that conflicting options"
                " passed in from test files may cause an error."
            ),
        )

        parser.add_argument(
            "--basePort",
            dest="base_port",
            metavar="PORT",
            help=(
                "The starting port number to use for mongod and mongos processes"
                " spawned by resmoke.py or the tests themselves. Each fixture and Job"
                " allocates a contiguous range of ports."
            ),
        )

        parser.add_argument(
            "--continueOnFailure",
            action="store_true",
            dest="continue_on_failure",
            help="Executes all tests in all suites, even if some of them fail.",
        )

        parser.add_argument(
            "--testTimeout",
            dest="test_timeout",
            help="Timeout for execution of a single test, in seconds. Zero or empty are treated as no timeout.",
        )

        parser.add_argument(
            "--dbtest",
            dest="dbtest_executable",
            metavar="PATH",
            help="The path to the dbtest executable for resmoke to use.",
        )

        parser.add_argument(
            "--multiversionDir",
            dest="multiversion_dirs",
            action="append",
            metavar="MULTIVERSION_DIR",
            help="Directory to search for multiversion binaries. Can be specified multiple times.",
        )

        parser.add_argument(
            "--excludeWithAnyTags",
            action="append",
            dest="exclude_with_any_tags",
            metavar="TAG1,TAG2",
            help=(
                "Comma separated list of tags. Any jstest that contains any of the"
                " specified tags will be excluded from any suites that are run."
                " The tag '{}' is implicitly part of this list.".format(config.EXCLUDED_TAG)
            ),
        )

        parser.add_argument(
            "--force-excluded-tests",
            dest="force_excluded_tests",
            action="store_true",
            help=(
                "Allows running tests in a suite config's excluded test roots"
                " when passed as positional arg(s)."
            ),
        )

        parser.add_argument(
            "--skipExcludedTests",
            dest="skip_excluded_tests",
            action="store_true",
            help=(
                "Allows skipping any test passed as positional arg that is excluded by suite config."
                " Ignored when --force-excluded-tests is also set."
            ),
        )

        parser.add_argument(
            "--skipTestsCoveredByMoreComplexSuites",
            dest="skip_tests_covered_by_more_complex_suites",
            action="store_true",
            help=(
                "Excludes tests from running on some suite_A if a more complex"
                " suite_A_B will also run the same tests."
            ),
        )

        parser.add_argument(
            "--skipSymbolization",
            dest="skip_symbolization",
            action="store_true",
            help="Skips symbolizing stacktraces generated by tests.",
        )

        parser.add_argument(
            "--genny",
            dest="genny_executable",
            metavar="PATH",
            help="The path to the genny executable for resmoke to use.",
        )

        parser.add_argument(
            "--appendMongoPath",
            dest="append_mongo_path",
            action="append",
            metavar="PATH",
            help=(
                "Append a directory to MONGO_PATH for searching JavaScript modules used by "
                "load() and import(). Can be specified multiple times. Paths are searched in "
                "the order specified."
            ),
        )

        parser.add_argument(
            "--includeWithAnyTags",
            action="append",
            dest="include_with_any_tags",
            metavar="TAG1,TAG2",
            help=(
                "Comma separated list of tags. For the jstest portion of the suite(s),"
                " only tests which have at least one of the specified tags will be"
                " run."
            ),
        )

        parser.add_argument(
            "--dockerComposeBuildImages",
            dest="docker_compose_build_images",
            metavar="IMAGE1,IMAGE2,IMAGE3",
            help=(
                "Comma separated list of base images to build for running resmoke against an External System Under Test:"
                " (1) `workload`: Your mongo repo with a python development environment setup."
                " (2) `mongo-binaries`: The `mongo`, `mongod`, `mongos` binaries to run tests with."
                " (3) `config`: The target suite's `docker-compose.yml` file, startup scripts & configuration."
                " All three images are needed to successfully setup an External System Under Test."
                " This will not run any tests. It will just build the images and generate"
                " the `docker-compose.yml` configuration to set up the External System Under Test for the desired suite."
            ),
        )

        parser.add_argument(
            "--dockerComposeBuildEnv",
            dest="docker_compose_build_env",
            choices=["local", "evergreen"],
            default="local",
            help=(
                "Set the environment where this `--dockerComposeBuildImages` is happening -- defaults to: `local`."
            ),
        )

        parser.add_argument(
            "--dockerComposeTag",
            dest="docker_compose_tag",
            metavar="TAG",
            default="development",
            help=("The `tag` name to use for images built during a `--dockerComposeBuildImages`."),
        )

        parser.add_argument(
            "--dockerComposeTestComposerDirs",
            dest="docker_compose_test_composer_dirs",
            metavar="DIR1,DIR2",
            help=(
                "Comma separated list of test composer directories to include in the config image"
                " built with `--dockerComposeBuildImages`. These directories should be relative paths"
                " within `buildscripts/antithesis/test_composer/`."
                " Example: `random_resmoke,basic_js_commands`."
            ),
        )

        parser.add_argument(
            "--externalSUT",
            dest="external_sut",
            action="store_true",
            default=False,
            help=(
                "This option should only be used when running resmoke against an External System Under Test."
                " The External System Under Test should be setup via the command generated after"
                " running: `buildscripts/resmoke.py run --suite [suite_name] ... --dockerComposeBuildImages"
                " config,workload,mongo-binaries`."
            ),
        )

        parser.add_argument(
            "--sanityCheck",
            action="store_true",
            dest="sanity_check",
            help="Truncate the test queue to 1 item, just in order to verify the suite is properly set up.",
        )

        parser.add_argument(
            "--includeWithAllTags",
            action="append",
            dest="include_with_all_tags",
            metavar="TAG1,TAG2",
            help=(
                "Comma separated list of tags. For the jstest portion of the suite(s),"
                "tests that have all of the specified tags will be run."
            ),
        )

        parser.add_argument(
            "-n",
            action="store_const",
            const="tests",
            dest="dry_run",
            help="Outputs the tests that would be run.",
        )

        # TODO(SERVER-122699): add support for --dryRun=commands
        parser.add_argument(
            "--dryRun",
            action="store",
            dest="dry_run",
            choices=("off", "tests", "included-tests"),
            metavar="MODE",
            help=(
                "Instead of running the tests, outputs the tests that would be run"
                " (if MODE=tests). Defaults to MODE=%(default)s."
            ),
        )

        parser.add_argument(
            "-j",
            "--jobs",
            type=int,
            dest="jobs",
            metavar="JOBS",
            help=(
                "The number of Job instances to use. Each instance will receive its"
                " own MongoDB deployment to dispatch tests to."
            ),
        )

        parser.set_defaults(logger_file="console")

        parser.add_argument(
            "--shellSeed",
            action="store",
            dest="shell_seed",
            default=None,
            help=(
                "Sets the seed for replset and sharding fixtures to use. "
                "This only works when only one test is input into resmoke."
            ),
        )

        parser.add_argument(
            "--mongocryptdSetParameters",
            dest="mongocryptd_set_parameters",
            action="append",
            metavar="{key1: value1, key2: value2, ..., keyN: valueN}",
            help=(
                "Passes one or more --setParameter options to all mongocryptd processes"
                " started by resmoke.py. The argument is specified as bracketed YAML -"
                " i.e. JSON with support for single quoted and unquoted keys."
            ),
        )

        parser.add_argument(
            "--setShellParameters",
            dest="mongo_set_parameters",
            action="append",
            metavar="{key1: value1, key2: value2, ..., keyN: valueN}",
            help=(
                "Passes one or more --setParameter options to all mongo shell processes"
                " started by resmoke.py. The argument is specified as bracketed YAML -"
                " i.e. JSON with support for single quoted and unquoted keys."
            ),
        )

        parser.add_argument(
            "--numClientsPerFixture",
            type=int,
            dest="num_clients_per_fixture",
            help="Number of clients running tests per fixture.",
        )

        parser.add_argument(
            "--useTenantClient",
            default=False,
            dest="use_tenant_client",
            action="store_true",
            help="Use tenant client. If set, each client will be constructed with a generated tenant id.",
        )

        parser.add_argument(
            "--shellConnString",
            dest="shell_conn_string",
            metavar="CONN_STRING",
            help="Overrides the default fixture and connects with a mongodb:// connection"
            " string to an existing MongoDB cluster instead. This is useful for"
            " connecting to a MongoDB deployment started outside of resmoke.py including"
            " one running in a debugger.",
        )

        parser.add_argument(
            "--shellPort",
            dest="shell_port",
            metavar="PORT",
            help="Convenience form of --shellConnString for connecting to an"
            " existing MongoDB cluster with the URL mongodb://localhost:[PORT]."
            " This is useful for connecting to a server running in a debugger.",
        )

        parser.add_argument(
            "--shellGRPC",
            dest="shell_grpc",
            action="store_true",
            help="Whether to use gRPC by default when connecting via the shell.",
        )

        parser.add_argument(
            "--shellTls",
            dest="shell_tls_enabled",
            action="store_true",
            help="Whether to use TLS when connecting.",
        )

        parser.add_argument(
            "--shellTlsCertificateKeyFile",
            dest="shell_tls_certificate_key_file",
            metavar="SHELL_TLS_CERTIFICATE_KEY_FILE",
            help="The TLS certificate to use when connecting.",
        )

        parser.add_argument(
            "--repeat",
            "--repeatSuites",
            type=int,
            dest="repeat_suites",
            metavar="N",
            help="Repeats the given suite(s) N times, or until one fails.",
        )

        parser.add_argument(
            "--repeatTests",
            type=int,
            dest="repeat_tests",
            metavar="N",
            help="Repeats the tests inside each suite N times. This applies to tests"
            " defined in the suite configuration as well as tests defined on the command"
            " line.",
        )

        parser.add_argument(
            "--repeatTestsMax",
            type=int,
            dest="repeat_tests_max",
            metavar="N",
            help="Repeats the tests inside each suite no more than N time when"
            " --repeatTestsSecs is specified. This applies to tests defined in the suite"
            " configuration as well as tests defined on the command line.",
        )

        parser.add_argument(
            "--repeatTestsMin",
            type=int,
            dest="repeat_tests_min",
            metavar="N",
            help="Repeats the tests inside each suite at least N times when"
            " --repeatTestsSecs is specified. This applies to tests defined in the suite"
            " configuration as well as tests defined on the command line.",
        )

        parser.add_argument(
            "--repeatTestsSecs",
            type=float,
            dest="repeat_tests_secs",
            metavar="SECONDS",
            help="Repeats the tests inside each suite this amount of time. Note that"
            " this option is mutually exclusive with --repeatTests. This applies to"
            " tests defined in the suite configuration as well as tests defined on the"
            " command line.",
        )

        parser.add_argument(
            "--repeatTestsAcrossShards",
            dest="repeat_tests_across_shards",
            action="store_true",
            help="Run every test in each shard, and divide --repeatTestsSecs, --repeatTestsMin and"
            " --repeatTestsMax over the shards instead of dividing the tests. The first shard keeps"
            " the whole --repeatTestsMin.",
        )

        parser.add_argument(
            "--seed",
            type=int,
            dest="seed",
            metavar="SEED",
            help=(
                "Seed for the random number generator. Useful in combination with the"
                " --shuffle option for producing a consistent test execution order."
            ),
        )

        parser.add_argument(
            "--mongo",
            dest="mongo_executable",
            metavar="PATH",
            help="The path to the mongo shell executable for resmoke.py to use.",
        )

        parser.add_argument(
            "--shuffle",
            action="store_const",
            const="random",
            dest="shuffle",
            help=(
                "Randomizes the order in which tests are executed. This is equivalent"
                " to specifying --shuffleMode=random."
            ),
        )

        parser.add_argument(
            "--shuffleMode",
            action="store",
            dest="shuffle",
            choices=("random", "longest-first", "off", "auto"),
            metavar="random|longest-first|off|auto",
            help=(
                "Controls whether to randomize the order in which tests are executed."
                " The longest-first option requires historic runtime information via the evergreen"
                " project/variant/task name, otherwise fallsback to completely random."
                " Defaults to auto when not supplied. auto enables randomization in"
                " all cases except when the number of jobs requested is 1."
            ),
        )

        parser.add_argument(
            "--executor",
            dest="executor_file",
            help="OBSOLETE: Superceded by --suites; specify --suites=SUITE path/to/test"
            " to run a particular test under a particular suite configuration.",
        )

        parser.add_argument(
            "--linearChain",
            action="store",
            dest="linear_chain",
            choices=("on", "off"),
            metavar="ON|OFF",
            help="Enable or disable linear chaining for tests using ReplicaSetFixture.",
        )

        parser.add_argument(
            "--backupOnRestartDir",
            action="store",
            type=str,
            dest="backup_on_restart_dir",
            metavar="DIRECTORY",
            help="Every time a mongod restarts on existing data files, the data files will be backed up underneath the input directory.",
        )

        parser.add_argument(
            "--replayFile",
            action="store",
            type=str,
            dest="replay_file",
            metavar="FILE",
            help="Run the tests listed in the input file. This is an alternative to passing test files as positional arguments on the command line. Each line in the file must be a path to a test file relative to the current working directory. A short-hand for `resmoke run --replay_file foo` is `resmoke run @foo`.",
        )

        parser.add_argument(
            "--mrlog",
            action="store_const",
            const="mrlog",
            dest="mrlog",
            help="Pipe output through the `mrlog` binary for converting logv2 logs to human readable logs.",
        )

        parser.add_argument(
            "--userFriendlyOutput",
            action="store",
            type=str,
            dest="user_friendly_output",
            metavar="FILE",
            help="Have resmoke redirect all output to FILE. Additionally, stdout will contain lines that typically indicate that the test is making progress, or an error has happened. If `mrlog` is in the path it will be used. `tee` and `egrep` must be in the path.",
        )

        parser.add_argument(
            "--maxExceptionLength",
            action="store",
            type=int,
            dest="max_exception_length",
            metavar="LINES",
            default=150,
            help="Maximum number of lines to capture for an extracted exception in the test failure summary. Defaults to %(default)s.",
        )

        # TODO-99797: Change the default value or remove this parameter completely when the
        # depandent tools are ready to accept the new format.
        parser.add_argument(
            "--logFormat",
            dest="log_format",
            choices=("json", "plain"),
            default="plain",
            help="Resmoke output log format. Defaults to '%(default)s'.",
        )

        parser.add_argument(
            "--logLevel",
            dest="log_level",
            choices=("ERROR", "WARNING", "INFO", "DEBUG"),
            default="INFO",
            help="Resmoke output log severity level. Defaults to '%(default)s'.",
        )

        parser.add_argument(
            "--runAllFeatureFlagTests",
            dest="run_all_feature_flag_tests",
            action="store_true",
            help="Run MongoDB servers with all feature flags enabled and only run tests tags with these feature flags",
        )

        parser.add_argument(
            "--runNoFeatureFlagTests",
            dest="run_no_feature_flag_tests",
            action="store_true",
            help=(
                "Do not run any tests tagged with enabled feature flags."
                " This argument has precedence over --runAllFeatureFlagTests"
                "; used for multiversion suites"
            ),
        )

        parser.add_argument(
            "--additionalFeatureFlags",
            dest="additional_feature_flags",
            action="append",
            metavar="featureFlag1, featureFlag2, ...",
            help="Additional feature flags to enable, even if they would be disabled by --disableUnreleasedIFRFlags.",
        )

        parser.add_argument(
            "--additionalFeatureFlagsFile",
            dest="additional_feature_flags_file",
            action="store",
            metavar="FILE",
            help="The path to a file with feature flags, delimited by newlines.",
        )

        parser.add_argument(
            "--disableFeatureFlags",
            dest="excluded_feature_flags",
            action="append",
            metavar="featureFlag1, featureFlag2, ...",
            help="Explicitly disable feature flags, even if they wouold be enabled by --runAllFeatureFlagTests.",
        )

        # TODO(SERVER-138989): Remove this deprecated option.
        parser.add_argument(
            "--disableUnreleasedIFRFlags",
            dest="disable_unreleased_ifr_flags",
            action="store_true",
            help="DEPRECATED. Explicitly disable Incremental Feature Rollout (IFR) flags in the 'in_development' or 'rollout' state, even if they would be enabled by --runAllFeatureFlagTests. Cannot be combined with --enableUnreleasedRolloutFlags=true.",
        )

        def parse_rollout_flag(value: str) -> bool:
            normalized = value.lower()
            if normalized == "true":
                return True
            if normalized in ("false", "no"):
                return False
            raise argparse.ArgumentTypeError(f"expected true, false, or no; got {value!r}")

        parser.add_argument(
            "--enableUnreleasedRolloutFlags",
            dest="enable_unreleased_rollout_flags",
            type=parse_rollout_flag,
            nargs="?",
            const=True,
            metavar="{true,false,no}",
            default=None,
            help="Enable all Incremental Feature Rollout (IFR) flags in the 'rollout' state by default. A bare option also enables them. Pass false to skip enabling them as a group; --runAllFeatureFlagTests and --additionalFeatureFlags can still enable them. Flags in the 'in_development' state are unaffected, and a flag named in --disableFeatureFlags stays disabled.",
        )

        parser.add_argument(
            "--maxTestQueueSize", type=int, dest="max_test_queue_size", help=argparse.SUPPRESS
        )

        parser.add_argument(
            "--tagFile",
            action="append",
            dest="tag_files",
            metavar="TAG_FILES",
            help="One or more YAML files that associate tests and tags.",
        )

        parser.add_argument(
            "--evergreenTestSelectionStrategy",
            dest="test_selection_strategies_array",
            action="append",
            help="Specify test selection strategy. Can be specified multiple times.",
        )

        parser.add_argument(
            "--mochagrep",
            dest="mocha_grep",
            type=str,
            metavar="REGEX",
            help="Regex to filter mocha-style tests to run.",
        )

        parser.add_argument(
            "--jsdbg",
            dest="jsdbg",
            action="store_true",
            help="Enable JavaScript debugger for spawned mongo shells.",
        )

        class _DeprecatedShellJSDebugMode(argparse.Action):
            def __call__(self, parser, namespace, values, option_string=None):
                parser.error("\nThe flag --shellJSDebugMode has been renamed. Use --jsdbg instead.")

        parser.add_argument(
            "--shellJSDebugMode",
            dest="jsdbg",
            nargs=0,
            action=_DeprecatedShellJSDebugMode,
            help=argparse.SUPPRESS,
        )

        parser.add_argument(
            "--noValidateSelectorPaths",
            dest="validate_selector_paths",
            action="store_false",
            help="Skip validating that all paths in suite config selectors are valid.",
        )

        parser.add_argument(
            "--shardIndex", dest="shard_index", help="The shard index of the shard to run."
        )

        parser.add_argument("--shardCount", dest="shard_count", help="The total shard count.")

        parser.add_argument(
            "--hostShardIndex",
            dest="host_shard_index",
            help="Which host's share of the suite's tests to run, when it is split over hosts.",
        )

        parser.add_argument(
            "--hostShardCount",
            dest="host_shard_count",
            help="How many hosts the suite's tests are split over. Applied before --shardCount.",
        )

        parser.add_argument(
            "--historicTestRuntimes",
            dest="historic_test_runtimes",
            help='JSON containing historic test runtime, like [{"test_name": test.js, "avg_duration_pass": 1.4}]',
        )
        parser.add_argument(
            "--tssTestList",
            dest="tss_test_list",
            help=(
                "YAML file holding the tests Evergreen's test selection service chose for this"
                " suite, produced at build time. When the file records a successful selection,"
                " it is used instead of calling the selection endpoint from here."
            ),
        )
        parser.add_argument(
            "--mongoVersionFile",
            dest="mongo_version_file",
            help="A YAML file containing the current `mongo_version`",
        )
        parser.add_argument(
            "--releasesFile",
            dest="releases_file",
            help="An explicit releases YAML, if you do not want resmoke to fetch the latest one automatically.",
        )
        parser.add_argument(
            "--modules",
            dest="modules",
            type=str,
            help="Comma separated list of modules enabled, by default all modules that exist on dist will be enabled.",
            default="default",
        )

        configure_resmoke.add_otel_args(parser)

        mongodb_server_options = parser.add_argument_group(
            title=_MONGODB_SERVER_OPTIONS_TITLE,
            description=(
                "Options related to starting a MongoDB cluster that are forwarded from"
                " resmoke.py to the fixture."
            ),
        )

        mongodb_server_options.add_argument(
            "--mongod",
            dest="mongod_executable",
            metavar="PATH",
            help="The path to the mongod executable for resmoke.py to use.",
        )

        mongodb_server_options.add_argument(
            "--mongos",
            dest="mongos_executable",
            metavar="PATH",
            help="The path to the mongos executable for resmoke.py to use.",
        )

        mongodb_server_options.add_argument(
            "--mongodSetParameters",
            dest="mongod_set_parameters",
            action="append",
            metavar="{key1: value1, key2: value2, ..., keyN: valueN}",
            help=(
                "Passes one or more --setParameter options to all mongod processes"
                " started by resmoke.py. The argument is specified as bracketed YAML -"
                " i.e. JSON with support for single quoted and unquoted keys."
            ),
        )

        mongodb_server_options.add_argument(
            "--mongosSetParameters",
            dest="mongos_set_parameters",
            action="append",
            metavar="{key1: value1, key2: value2, ..., keyN: valueN}",
            help=(
                "Passes one or more --setParameter options to all mongos processes"
                " started by resmoke.py. The argument is specified as bracketed YAML -"
                " i.e. JSON with support for single quoted and unquoted keys."
            ),
        )

        mongodb_server_options.add_argument(
            "--dbpathPrefix",
            dest="dbpath_prefix",
            metavar="PATH",
            help=(
                "The directory which will contain the dbpaths of any mongod's started"
                " by resmoke.py or the tests themselves."
            ),
        )

        mongodb_server_options.add_argument(
            "--mozjsJsGcZeal",
            dest="mozjs_js_gc_zeal",
            action="store",
            help="sets JS_GC_ZEAL for mozjs.",
        )

        mongodb_server_options.add_argument(
            "--majorityReadConcern",
            action="store",
            dest="majority_read_concern",
            choices=("on", "off"),
            metavar="ON|OFF",
            help=("Enable or disable majority read concern support. Defaults to %(default)s."),
        )

        mongodb_server_options.add_argument(
            "--storageEngine",
            dest="storage_engine",
            metavar="ENGINE",
            help="The storage engine used by dbtests and jstests.",
        )

        mongodb_server_options.add_argument(
            "--storageEngineCacheSizeGB",
            dest="storage_engine_cache_size_gb",
            metavar="CONFIG",
            help="Sets the storage engine cache size configuration setting for all mongod's.",
        )

        mongodb_server_options.add_argument(
            "--storageEngineCacheSizePct",
            dest="storage_engine_cache_size_pct",
            metavar="CONFIG",
            help="Sets the storage engine cache size configuration as a percentage"
            " setting for all mongod's.",
        )

        mongodb_server_options.add_argument(
            "--tlsMode",
            dest="tls_mode",
            metavar="TLS_MODE",
            help="Indicates what TLS mode mongod "
            "and mongos servers should be started with. See also: https://www.mongodb.com"
            "/docs/manual/reference/configuration-options/#mongodb-setting-net.tls.mode",
        )

        mongodb_server_options.add_argument(
            "--tlsCAFile",
            dest="tls_ca_file",
            metavar="TLS_CA_FILE",
            help="Path to the CA certificate file to be used by all clients and servers.",
        )

        mongodb_server_options.add_argument(
            "--mongodTlsCertificateKeyFile",
            dest="mongod_tls_certificate_key_file",
            metavar="MONGOD_TLS_CERTIFICATE_KEY_FILE",
            help="Path to the TLS certificate to be used by all mongods.",
        )

        mongodb_server_options.add_argument(
            "--mongosTlsCertificateKeyFile",
            dest="mongos_tls_certificate_key_file",
            metavar="MONGOS_TLS_CERTIFICATE_KEY_FILE",
            help="Path to the TLS certificate to be used by all mongoses.",
        )

        mongodb_server_options.add_argument(
            "--numReplSetNodes",
            type=int,
            dest="num_replset_nodes",
            metavar="N",
            help="The number of nodes to initialize per ReplicaSetFixture. This is also "
            "used to indicate the number of replica set members per shard in a "
            "ShardedClusterFixture.",
        )

        mongodb_server_options.add_argument(
            "--numShards",
            type=int,
            dest="num_shards",
            metavar="N",
            help="The number of shards to use in a ShardedClusterFixture.",
        )

        mongodb_server_options.add_argument(
            "--wiredTigerCollectionConfigString",
            dest="wt_coll_config",
            metavar="CONFIG",
            help="Sets the WiredTiger collection configuration setting for all mongod's.",
        )

        mongodb_server_options.add_argument(
            "--wiredTigerEngineConfigString",
            dest="wt_engine_config",
            metavar="CONFIG",
            help="Sets the WiredTiger engine configuration setting for all mongod's.",
        )

        mongodb_server_options.add_argument(
            "--wiredTigerIndexConfigString",
            dest="wt_index_config",
            metavar="CONFIG",
            help="Sets the WiredTiger index configuration setting for all mongod's.",
        )

        mongodb_server_options.add_argument(
            "--fuzzMongodConfigs",
            dest="fuzz_mongod_configs",
            help="Randomly chooses mongod parameters that were not specified.",
            metavar="MODE",
            choices=("normal",),
        )

        mongodb_server_options.add_argument(
            "--fuzzRuntimeParams",
            action="store_true",
            dest="fuzz_runtime_params",
            help="Starts a hook that periodically updates shard and router server parameters while tests run",
        )

        parser.add_argument(
            "--fuzzRuntimeStress",
            dest="fuzz_runtime_stress",
            choices=["off", "cpu", "signals", "all"],
            default="off",
            help="Starts a hook or hooks that produces stress. Use 'cpu' to start a hook that "
            "produces stress on the CPU, the amount of which periodically changes. Use 'signals' "
            "to start a hook which periodically forces servers to handle signals.",
        )

        mongodb_server_options.add_argument(
            "--fuzzMongosConfigs",
            dest="fuzz_mongos_configs",
            help="Randomly chooses mongos parameters that were not specified",
            metavar="MODE",
            choices=("normal",),
        )

        mongodb_server_options.add_argument(
            "--configFuzzSeed",
            dest="config_fuzz_seed",
            metavar="PATH",
            help="Sets the seed used by mongod and mongos config fuzzers",
        )

        mongodb_server_options.add_argument(
            "--disableEncryptionFuzzing",
            dest="disable_encryption_fuzzing",
            action="store_true",
            help="Disables the fuzzing that sometimes enables the encrypted storage engine.",
        )

        mongodb_server_options.add_argument(
            "--configShard",
            dest="config_shard",
            metavar="CONFIG",
            help="If set, specifies which node is the config shard. Can also be set to 'any'.",
        )

        mongodb_server_options.add_argument(
            "--loadAllExtensions",
            dest="load_all_extensions",
            action="store_true",
            help="Loads all available test extensions in the server upon startup.",
        )

        mongodb_server_options.add_argument(
            "--skipExtensionsSignatureVerification",
            dest="skip_extensions_signature_verification",
            action="store_true",
            help="Skips extensions signature verification at load time during server startup.",
        )

        internal_options = parser.add_argument_group(
            title=_INTERNAL_OPTIONS_TITLE,
            description=(
                "Internal options for advanced users and resmoke developers."
                " These are not meant to be invoked when running resmoke locally."
            ),
        )

        internal_options.add_argument(
            "--log",
            dest="logger_file",
            metavar="LOGGER",
            help=(
                "A YAML file that specifies the logging configuration. If the file is"
                " located in the resmokeconfig/suites/ directory, then the basename"
                " without the .yml extension can be specified, e.g. 'console'."
            ),
        )

        # Used for testing resmoke.
        #
        # `is_inner_level`:
        #     Marks the resmoke process as a child of a parent resmoke process, meaning that"
        #     it was started by a shell process which itself was started by a top-level"
        #     resmoke process. This is used to ensure the hang-analyzer is called properly."
        #
        # `test_analysis`:
        #     When specified, the hang-analyzer writes out the pids it will analyze without
        #     actually running analysis, which can be time and resource intensive.
        internal_options.add_argument(
            "--internalParam", action="append", dest="internal_params", help=argparse.SUPPRESS
        )

        internal_options.add_argument(
            "--hangAnalyzerHookTimeout",
            type=float,
            dest="hang_analyzer_hook_timeout",
            help="The time (in seconds) that hooks are allowed to run after the hang"
            " analyzer has signaled Resmoke.",
        )

        internal_options.add_argument(
            "--cedarReportFile",
            dest="cedar_report_file",
            metavar="CEDAR_REPORT",
            help="Writes a JSON file with performance test results.",
        )

        internal_options.add_argument(
            "--reportFile",
            dest="report_file",
            metavar="REPORT",
            help="Writes a JSON file with test status and timing information.",
        )

        internal_options.add_argument(
            "--staggerJobs",
            action="store",
            dest="stagger_jobs",
            choices=("on", "off"),
            metavar="ON|OFF",
            help=(
                "Enables or disables the stagger of launching resmoke jobs."
                " Defaults to %(default)s."
            ),
        )

        internal_options.add_argument(
            "--exportMongodConfig",
            dest="export_mongod_config",
            choices=("off", "regular", "detailed"),
            help=(
                "Exports a yaml containing the history of each mongod config option to"
                " {nodeName}_config.yml."
                " Defaults to 'off'. A 'detailed' export will include locations of accesses."
            ),
        )

        internal_options.add_argument(
            "--pauseAfterPopulate",
            dest="pause_after_populate",
            action="store_true",
            help=(
                "Sets TestData.pauseAfterPopulate so that golden tests can pause after data population"
                " to allow for easier debugging"
            ),
        )

        internal_options.add_argument(
            "--resmokeModulesPath",
            dest="resmoke_modules_path",
            type=str,
            help=(
                "Sets the path to the resmoke modules config to allow testing different configurations."
            ),
        )

        def fast_check_params_parser(params: str | None) -> dict | None:
            if params:
                # Tools such as burn_in_tests.py read resmoke_args straight out of the Evergreen
                # project config, where expansions have not been substituted yet. Treat an
                # unexpanded expansion (e.g. "${fastCheckParameters|}") the same as an empty value.
                params = params.strip().strip("'\"")
                if params.startswith("${") and params.endswith("}"):
                    params = ""
            if not params:
                return None
            try:
                result = json.loads(params)
                if not isinstance(result, dict):
                    raise argparse.ArgumentTypeError("--fastCheckParameters must be a JSON object")
                return result
            except json.JSONDecodeError as e:
                raise argparse.ArgumentTypeError(f"Invalid JSON for --fastCheckParameters: {e}")

        internal_options.add_argument(
            "--fastCheckParameters",
            dest="fast_check_parameters",
            type=fast_check_params_parser,
            help=(
                "JSON string of parameters for fast-check property-based tests. "
                "Supported keys: numRuns, seed, replayPath, path, endOnFailure, minCommands, "
                "maxCommands, interruptAfterTimeLimit"
            ),
        )

        evergreen_options = parser.add_argument_group(
            title=_EVERGREEN_ARGUMENT_TITLE,
            description=(
                "Options used to propagate information about the Evergreen task running this"
                " script."
            ),
        )

        evergreen_options.add_argument(
            "--evergreenURL",
            dest="evergreen_url",
            metavar="EVERGREEN_URL",
            help=("The URL of the Evergreen service."),
        )

        evergreen_options.add_argument(
            "--archiveLimitMb",
            type=int,
            dest="archive_limit_mb",
            metavar="ARCHIVE_LIMIT_MB",
            help=(
                "Sets the limit (in MB) for archived files. A value of 0"
                " indicates there is no limit."
            ),
        )

        evergreen_options.add_argument(
            "--archiveLimitTests",
            type=int,
            dest="archive_limit_tests",
            metavar="ARCHIVE_LIMIT_TESTS",
            help=(
                "Sets the maximum number of tests to archive. A value"
                " of 0 indicates there is no limit."
            ),
        )

        evergreen_options.add_argument(
            "--archiveMode",
            dest="archive_mode",
            choices=("s3", "directory", "test_archival"),
            metavar="MODE",
            help=(
                "Where to store archived data files on failures - uploaded to s3 during execution, "
                "to a directory, or write the names of the files to archive for testing archival behavior."
            ),
        )

        evergreen_options.add_argument(
            "--archiveDirectory",
            dest="archive_directory",
            metavar="DIR",
            help=("Directory where to store archives when a test/hook fails."),
        )

        evergreen_options.add_argument(
            "--buildId", dest="build_id", metavar="BUILD_ID", help="Sets the build ID of the task."
        )

        evergreen_options.add_argument(
            "--distroId",
            dest="distro_id",
            metavar="DISTRO_ID",
            help=("Sets the identifier for the Evergreen distro running the tests."),
        )

        evergreen_options.add_argument(
            "--executionNumber",
            type=int,
            dest="execution_number",
            metavar="EXECUTION_NUMBER",
            help=("Sets the number for the Evergreen execution running the tests."),
        )

        evergreen_options.add_argument(
            "--gitRevision",
            dest="git_revision",
            metavar="GIT_REVISION",
            help=("Sets the git revision for the Evergreen task running the tests."),
        )

        # We intentionally avoid adding a new command line option that starts with --suite so it doesn't
        # become ambiguous with the --suites option and break how engineers run resmoke.py locally.
        evergreen_options.add_argument(
            "--originSuite",
            dest="origin_suite",
            metavar="SUITE",
            help=(
                "Indicates the name of the test suite prior to the"
                " evergreen_generate_resmoke_tasks.py script splitting it"
                " up."
            ),
        )

        evergreen_options.add_argument(
            "--patchBuild",
            action="store_true",
            dest="patch_build",
            help=("Indicates that the Evergreen task running the tests is a patch build."),
        )

        evergreen_options.add_argument(
            "--projectName",
            dest="project_name",
            metavar="PROJECT_NAME",
            help=("Sets the name of the Evergreen project running the tests."),
        )

        evergreen_options.add_argument(
            "--revisionOrderId",
            dest="revision_order_id",
            metavar="REVISION_ORDER_ID",
            help="Sets the chronological order number of this commit.",
        )

        evergreen_options.add_argument(
            "--taskName",
            dest="task_name",
            metavar="TASK_NAME",
            help="Sets the name of the Evergreen task running the tests.",
        )

        evergreen_options.add_argument(
            "--displayTaskName",
            dest="display_task_name",
            metavar="DISPLAY_TASK_NAME",
            help=(
                "Sets the name of the Evergreen display task that the task running the tests"
                " rolls up to, as reported to test selection. When omitted, the task name is"
                " reported instead."
            ),
        )

        evergreen_options.add_argument(
            "--taskId",
            dest="task_id",
            metavar="TASK_ID",
            help="Sets the Id of the Evergreen task running the tests.",
        )

        evergreen_options.add_argument(
            "--variantName",
            dest="variant_name",
            metavar="VARIANT_NAME",
            help=("Sets the name of the Evergreen build variant running the tests."),
        )

        evergreen_options.add_argument(
            "--versionId",
            dest="version_id",
            metavar="VERSION_ID",
            help="Sets the version ID of the task.",
        )

        evergreen_options.add_argument(
            "--requester",
            dest="requester",
            metavar="REQUESTER",
            help="Sets the requester of the task.",
        )

        evergreen_options.add_argument(
            "--taskWorkDir",
            dest="work_dir",
            metavar="TASK_WORK_DIR",
            help="Sets the working directory of the task.",
        )

        evergreen_options.add_argument(
            "--projectConfigPath",
            dest="evg_project_config_path",
            help="Sets the path to evergreen project configuration yaml.",
        )

        evergreen_options.add_argument(
            "--enableEvergreenApiTestSelection",
            dest="enable_evergreen_api_test_selection",
            type=lambda v: v.lower() == "true",
            metavar="{true,false}",
            default=None,
            help="Enable (true) or disable (false) test selection using the Evergreen CLI,"
            " overriding the Evergreen project configuration.",
        )

        benchmark_options = parser.add_argument_group(
            title=_BENCHMARK_ARGUMENT_TITLE,
            description="Options for running Benchmark/Benchrun tests",
        )

        benchmark_options.add_argument(
            "--benchmarkFilter",
            type=str,
            dest="benchmark_filter",
            metavar="BENCHMARK_FILTER",
            help="Regex to filter Google benchmark tests to run.",
        )

        benchmark_options.add_argument(
            "--benchmarkListTests",
            dest="benchmark_list_tests",
            action="store_true",
            # metavar="BENCHMARK_LIST_TESTS",
            help=("Lists all Google benchmark test configurations in each test file."),
        )

        benchmark_min_time_help = (
            "Minimum time to run each benchmark/benchrun test for. Use this option instead of "
            "--benchmarkRepetitions to make a test run for a longer or shorter duration."
        )
        benchmark_options.add_argument(
            "--benchmarkMinTimeSecs",
            type=int,
            dest="benchmark_min_time_secs",
            metavar="BENCHMARK_MIN_TIME",
            help=benchmark_min_time_help,
        )

        benchmark_repetitions_help = (
            "Set --benchmarkRepetitions=1 if you'd like to run the benchmark/benchrun tests only once."
            " By default, each test is run multiple times to provide statistics on the variance"
            " between runs; use --benchmarkMinTimeSecs if you'd like to run a test for a longer or"
            " shorter duration."
        )
        benchmark_options.add_argument(
            "--benchmarkRepetitions",
            type=int,
            dest="benchmark_repetitions",
            metavar="BENCHMARK_REPETITIONS",
            help=benchmark_repetitions_help,
        )

    @classmethod
    def _add_list_suites(cls, subparsers: argparse._SubParsersAction):
        """Create and add the parser for the list-suites subcommand."""
        parser = subparsers.add_parser(
            "list-suites", help="Lists the names of the suites available to execute."
        )

        parser.add_argument(
            "--log",
            dest="logger_file",
            metavar="LOGGER",
            help=(
                "A YAML file that specifies the logging configuration. If the file is"
                " located in the resmokeconfig/suites/ directory, then the basename"
                " without the .yml extension can be specified, e.g. 'console'."
            ),
        )
        parser.set_defaults(logger_file="console")

    @classmethod
    def _add_generate(cls, subparsers: argparse._SubParsersAction):
        """Create and add the parser for the generate subcommand."""
        subparsers.add_parser(
            "generate-matrix-suites",
            help="Generate matrix suite config files from the mapping files.",
        )

    @classmethod
    def _add_find_suites(cls, subparsers: argparse._SubParsersAction):
        """Create and add the parser for the find-suites subcommand."""
        parser = subparsers.add_parser(
            "find-suites",
            help="Lists the names of the suites that will execute the specified tests.",
        )

        # find-suites shares a lot of code with 'run' (for now), and this option needs be specified,
        # though it is not used.
        parser.set_defaults(logger_file="console")

        parser.add_argument(
            "test_files", metavar="TEST_FILES", nargs="*", help="Explicit test files to run"
        )

    @classmethod
    def _add_list_tags(cls, subparsers: argparse._SubParsersAction):
        """Create and add the parser for the list-tags subcommand."""
        parser = subparsers.add_parser(
            "list-tags", help="Lists the tags and their documentation available in the suites."
        )
        parser.set_defaults(logger_file="console")
        parser.add_argument(
            "--suites",
            dest="suite_files",
            metavar="SUITE1,SUITE2",
            help=(
                "Comma separated list of suite names to get tags from."
                " All suites are used if unspecified."
            ),
        )

    @classmethod
    def _add_generate_multiversion_exclude_tags(cls, subparser: argparse._SubParsersAction):
        """Create and add the parser for the generate-multiversion-exclude-tags subcommand."""
        parser = subparser.add_parser(
            "generate-multiversion-exclude-tags",
            help="Create a tag file associating multiversion tests to tags for exclusion."
            " Compares the BACKPORTS_REQUIRED_FILE on the current branch with the same file on the"
            " last-lts and/or last-continuous branch to determine which tests should be denylisted.",
        )
        parser.set_defaults(logger_file="console")
        parser.add_argument(
            "--oldBinVersion",
            type=str,
            dest="old_bin_version",
            choices=config.MultiversionOptions.all_options(),
            help="Choose the multiversion binary version as last-lts or last-continuous.",
        )
        parser.add_argument(
            "--excludeTagsFilePath",
            type=str,
            dest="exclude_tags_file_path",
            help="Where to output the generated tags.",
        )
        parser.add_argument(
            "--multiversionDir",
            dest="multiversion_dirs",
            action="append",
            metavar="MULTIVERSION_DIR",
            help="Directory to search for multiversion binaries. Can be specified multiple times.",
        )


def to_local_args(
    input_args: Optional[list[str]] = None, additional_skipped_args: Optional[list[str]] = None
):
    """
    Return a command line invocation for resmoke.py suitable for being run outside of Evergreen.

    This function parses the 'args' list of command line arguments, removes any Evergreen-centric
    options, and returns a new list of command line arguments.

    Args:
        input_args: If provided, uses these args instead of sys.argv[1:].
        additional_skipped_args: Additional argument destination names to skip (e.g., ["mongod_set_parameters"]).
                                 These are added to the default skipped args set for this invocation.
    """

    if input_args is None:
        input_args = sys.argv[1:]

    (parser, parsed_args) = main_parser.parse(input_args)

    if parsed_args["command"] != "run":
        raise TypeError(
            f"to_local_args can only be called for the 'run' subcommand. Instead was called on '{parsed_args.command}'"
        )

    # If --originSuite was specified, then we replace the value of --suites with it. This is done to
    # avoid needing to have engineers learn about the test suites generated by the
    # evergreen_generate_resmoke_tasks.py script.
    origin_suite = parsed_args.get("origin_suite", None)
    if origin_suite is not None:
        parsed_args["suite_files"] = origin_suite

    # The top-level parser has one subparser that contains all subcommand parsers.
    command_subparser = [action for action in parser._actions if action.dest == "command"][0]

    run_parser = command_subparser.choices.get("run")

    # Arguments that we don't want to include in the local invocation
    skipped_args = {"install_dir", "tag_files", "skip_symbolization"}
    if additional_skipped_args:
        skipped_args.update(additional_skipped_args)

    suites_arg = None
    storage_engine_arg = None
    other_local_args = []
    positional_args = []

    def format_option(option_name, option_value):
        """
        Return <option_name>=<option_value>.

        This function assumes that 'option_name' is always "--" prefix and isn't "-" prefixed.
        """
        if " " not in str(option_value):
            return f"{option_name}={option_value}"
        else:
            return f"'{option_name}={option_value}'"

    # Trim the argument namespace of any args we don't want to return.
    for group in run_parser._action_groups:
        arg_dests_visited = set()
        for action in group._group_actions:
            arg_dest = action.dest
            arg_value = parsed_args.get(arg_dest, None)

            # Some arguments, such as --shuffle and --shuffleMode, update the same dest variable.
            # To not print out multiple arguments that will update the same dest, we will skip once
            # one such argument has been visited.
            if arg_dest in arg_dests_visited:
                continue
            else:
                arg_dests_visited.add(arg_dest)

            # If the arg doesn't exist in the parsed namespace, skip.
            # This is mainly for "--help".
            if arg_dest not in parsed_args:
                continue
            # Skip any evergreen centric args.
            elif group.title in [
                _INTERNAL_OPTIONS_TITLE,
                _EVERGREEN_ARGUMENT_TITLE,
                _CEDAR_ARGUMENT_TITLE,
            ]:
                continue
            elif arg_dest in skipped_args:
                continue
            elif group.title == "positional arguments":
                positional_args.extend(arg_value)
            # Keep all remaining args.
            else:
                arg_name = action.option_strings[-1]

                # If an option has the same value as the default, we don't need to specify it.
                if parsed_args.get(arg_dest, None) == action.default:
                    continue
                # These are arguments that take no value.
                elif action.nargs == 0:
                    other_local_args.append(arg_name)
                elif isinstance(action, argparse._AppendAction):
                    args = [format_option(arg_name, elem) for elem in arg_value]
                    other_local_args.extend(args)
                else:
                    arg = format_option(arg_name, arg_value)

                    # We track the value for the --suites and --storageEngine command line options
                    # separately in order to more easily sort them to the front.
                    if arg_dest == "suite_files":
                        suites_arg = arg
                    elif arg_dest == "storage_engine":
                        storage_engine_arg = arg
                    else:
                        other_local_args.append(arg)

    return (
        ["run"]
        + [arg for arg in (suites_arg, storage_engine_arg) if arg is not None]
        + other_local_args
        + positional_args
    )


def strip_fuzz_config_params(input_args: list[str]):
    """Delete fuzz related command line args because we have to add the seed manually."""

    ret = []
    for arg in input_args:
        if not arg.startswith(("--fuzzMongodConfigs", "--fuzzMongosConfigs", "--configFuzzSeed")):
            ret.append(arg)

    return ret
