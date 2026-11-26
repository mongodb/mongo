"""The unittest.TestCase for Server Selection JSON tests."""

import os.path

from buildscripts.resmokelib.testing.testcases.json_test import JsonTestCase


class ServerSelectionJsonTestCase(JsonTestCase):
    """Server Selection JSON test case."""

    REGISTERED_NAME = "server_selection_json_test"
    TEST_KIND = "Server Selection Json Test"
    TEST_DIR = os.path.normpath("src/mongo/client/sdam/json_tests/server_selection_tests")
