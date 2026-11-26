"""The unittest.TestCase for Server Discovery and Monitoring JSON tests."""

import os.path

from buildscripts.resmokelib.testing.testcases.json_test import JsonTestCase


class SDAMJsonTestCase(JsonTestCase):
    """Server Discovery and Monitoring JSON test case."""

    REGISTERED_NAME = "sdam_json_test"
    TEST_KIND = "SDAM Json Test"
    TEST_DIR = os.path.normpath("src/mongo/client/sdam/json_tests/sdam_tests")
