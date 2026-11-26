"""Shared process runner for the SDAM and server selection JSON tests."""

import os
import shutil
from typing import TYPE_CHECKING, Any

from buildscripts.resmokelib import config, core, errors, logging, utils
from buildscripts.resmokelib.testing.testcases import interface
from buildscripts.resmokelib.utils import registry

if TYPE_CHECKING:
    from buildscripts.resmokelib.core.process import Process


class JsonTestCase(interface.ProcessTestCase):
    """Run one JSON spec file with the binary named by the registered test kind."""

    REGISTERED_NAME = registry.LEAVE_UNREGISTERED
    TEST_KIND: str
    TEST_DIR: str

    def __init__(
        self,
        logger: logging.Logger,
        json_test_files: list[str],
        program_executable: str | None = None,
        program_options: dict[str, Any] | None = None,
        **kwargs: Any,
    ) -> None:
        """Initialize the test case with the spec file and executable to run."""
        assert len(json_test_files) == 1
        super().__init__(logger, self.TEST_KIND, json_test_files[0], **kwargs)

        self.program_executable = program_executable or self._find_executable()
        self.json_test_file = os.path.normpath(json_test_files[0])
        self.program_options = utils.default_if_none(program_options, {}).copy()
        interface.append_process_tracking_options(self.program_options, self._id)

    def _find_executable(self) -> str:
        suffix = ".exe" if os.name == "nt" else ""
        binary_name = f"{self.REGISTERED_NAME}{suffix}"
        if config.INSTALL_DIR:
            binary = os.path.join(config.INSTALL_DIR, binary_name)
            if os.path.isfile(binary):
                return binary

        binary = shutil.which(binary_name)
        if binary:
            return binary

        raise errors.StopExecution(f"Failed to locate {binary_name} binary")

    def _make_process(self) -> "Process":
        args = [self.program_executable, "--source-dir", self.TEST_DIR, "-f", self.json_test_file]
        program_options = self.program_options.copy()
        self._merge_environment_variables(program_options)
        return core.programs.make_process(self.logger, args, **program_options)
