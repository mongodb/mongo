"""The unittest.TestCase for C++ unit tests."""

import os
from typing import Optional

from buildscripts.resmokelib import core, logging, utils
from buildscripts.resmokelib.testing.testcases import interface


class CPPUnitTestCase(interface.ProcessTestCase):
    """A C++ unit test to execute."""

    REGISTERED_NAME = "cpp_unit_test"

    def __init__(
        self,
        logger: logging.Logger,
        program_executables: list[str],
        program_options: Optional[dict] = None,
        **kwargs,
    ):
        """Initialize the CPPUnitTestCase with the executable to run."""

        assert len(program_executables) == 1
        interface.ProcessTestCase.__init__(
            self, logger, "C++ unit test", program_executables[0], **kwargs
        )

        self.program_executable = program_executables[0]
        self.program_options = utils.default_if_none(program_options, {}).copy()

        interface.append_process_tracking_options(self.program_options, self._id)

    def _make_process(self):
        # Merge test and fixture environment variables into program_options
        program_options = self.program_options.copy()
        self._merge_environment_variables(program_options)

        executable = self.program_executable
        if cwd := os.environ.get("RESMOKE_CPP_UNIT_TEST_CWD"):
            program_options["cwd"] = cwd
            # Paths in the suite's test list are relative to resmoke's working directory.
            if os.path.dirname(executable):
                executable = os.path.abspath(executable)

        return core.programs.make_process(
            self.logger,
            [executable, "--enhancedReporter=false"],
            **program_options,
        )
