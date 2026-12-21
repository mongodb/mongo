#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL Unit Test runner.

Generates a file called results.xml in the XUnit format.
"""

import sys
import unittest
from pathlib import Path

from xmlrunner import XMLTestRunner


def run_tests() -> None:
    """Run all the tests."""

    tests_dir = Path(__file__).resolve().parent / "tests"
    repo_root = tests_dir.parent.parent.parent

    # The top level directory is the repo root so that the tests under `tests/plugins/` can import
    # the shared harness relatively, as part of the `buildscripts.idl.tests` package.
    #
    # my-py's typeshed does not have defaultTestLoader and TestLoader type information so suppresss
    # my-py type information.
    all_tests = unittest.defaultTestLoader.discover(  # type: ignore
        start_dir=str(tests_dir), top_level_dir=str(repo_root)
    )

    runner = XMLTestRunner(verbosity=2, failfast=False, output="results")
    result = runner.run(all_tests)

    sys.exit(not result.wasSuccessful())


if __name__ == "__main__":
    run_tests()
