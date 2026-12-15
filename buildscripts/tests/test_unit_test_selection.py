"""Tests for asking Evergreen test selection which unit tests to run."""

import json
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import MagicMock, patch

from buildscripts import unit_test_selection as under_test

ENABLED = {
    "is_patch": "true",
    "is_test_selection_enabled": "true",
    "project": "mongodb-mongo-master",
    "build_variant": "enterprise-rhel-8-64-bit",
    "requester": "github_pull_request",
    "task_id": "mongodb_mongo_master_enterprise_rhel_8_64_bit_unit_tests_patch_abc",
    "task_name": "unit_tests",
}

A = "//src/mongo/db:a_test"
B = "//src/mongo/db/query:b_test"
C = "//src/mongo/util:c_test"


def api_returning(result):
    api = MagicMock()
    api.select_tests.return_value = result
    return api


class LabelToTestNameTest(unittest.TestCase):
    def test_linux_name_is_the_binary_path(self):
        self.assertEqual("src/mongo/db/a_test", under_test.label_to_test_name(A, windows=False))

    def test_windows_name_uses_backslashes_and_exe_suffix(self):
        self.assertEqual(
            r"src\mongo\base\base_test.exe",
            under_test.label_to_test_name("//src/mongo/base:base_test", windows=True),
        )

    def test_root_package(self):
        self.assertEqual("a_test", under_test.label_to_test_name("//:a_test", windows=False))

    def test_main_repo_prefix(self):
        self.assertEqual(
            "src/mongo/db/a_test", under_test.label_to_test_name("@@//src/mongo/db:a_test", False)
        )


class SelectionEnabledTest(unittest.TestCase):
    def test_enabled(self):
        self.assertTrue(under_test.selection_enabled(ENABLED))

    def test_disabled_outside_patches(self):
        self.assertFalse(under_test.selection_enabled(ENABLED | {"is_patch": ""}))

    def test_disabled_unless_project_enables_selection(self):
        self.assertFalse(under_test.selection_enabled(ENABLED | {"is_test_selection_enabled": ""}))

    def test_patch_override_takes_precedence(self):
        self.assertTrue(
            under_test.selection_enabled(
                ENABLED
                | {"is_test_selection_enabled": "", "enable_evergreen_api_test_selection": "true"}
            )
        )
        self.assertFalse(
            under_test.selection_enabled(ENABLED | {"enable_evergreen_api_test_selection": "false"})
        )


class SelectLabelsTest(unittest.TestCase):
    def select(self, labels, api, expansions=ENABLED, windows=False):
        return under_test.select_labels(labels, expansions, windows=windows, get_api=lambda: api)

    def test_sends_test_names_for_this_task_and_maps_back(self):
        api = api_returning({"tests": ["src/mongo/util/c_test", "src/mongo/db/a_test"]})

        self.assertEqual([A, C], self.select([A, B, C], api))

        api.select_tests.assert_called_once_with(
            project_id="mongodb-mongo-master",
            build_variant="enterprise-rhel-8-64-bit",
            requester="github_pull_request",
            task_id=ENABLED["task_id"],
            task_name="unit_tests",
            tests=["src/mongo/db/a_test", "src/mongo/db/query/b_test", "src/mongo/util/c_test"],
            strategies=["ExcludeManuallyQuarantined"],
        )

    def test_strategies_come_from_patch_parameter(self):
        api = api_returning({"tests": []})
        self.select(
            [A], api, ENABLED | {"test_selection_strategies_array": "NotFailing, Optimistic"}
        )
        self.assertEqual(
            ["NotFailing", "Optimistic"], api.select_tests.call_args.kwargs["strategies"]
        )

    def test_windows_names(self):
        api = api_returning({"tests": [r"src\mongo\db\a_test.exe"]})
        self.assertEqual([A], self.select([A, B], api, windows=True))

    def test_selection_can_only_narrow(self):
        api = api_returning({"tests": ["src/mongo/db/a_test", "src/mongo/other/unknown_test"]})
        self.assertEqual([A], self.select([A, B], api))

    def test_everything_excluded(self):
        self.assertEqual([], self.select([A, B], api_returning({"tests": []})))

    def test_bypass_keeps_quarantined_tests(self):
        api = api_returning({"tests": []})
        expansions = ENABLED | {"test_selection_bypass_quarantine": '["src/mongo/db/query/b_test"]'}
        self.assertEqual([B], self.select([A, B], api, expansions))

    def test_malformed_bypass_raises(self):
        api = api_returning({"tests": []})
        with self.assertRaises(ValueError):
            self.select([A], api, ENABLED | {"test_selection_bypass_quarantine": "b_test"})

    def test_malformed_response_raises(self):
        for result in (None, [], {"tests": "src/mongo/db/a_test"}, {}):
            with self.subTest(result=result), self.assertRaises(RuntimeError):
                self.select([A], api_returning(result))

    def test_missing_task_identity_raises(self):
        with self.assertRaises(RuntimeError):
            self.select([A], api_returning({"tests": []}), ENABLED | {"task_id": ""})

    def test_api_error_propagates(self):
        api = MagicMock()
        api.select_tests.side_effect = ConnectionError("down")
        with self.assertRaises(ConnectionError):
            self.select([A], api)

    def test_stalled_request_times_out(self):
        release = threading.Event()
        api = MagicMock()
        api.select_tests.side_effect = lambda **_: release.wait(5)
        try:
            with patch.object(under_test, "_SELECT_TESTS_TIMEOUT", 0.05):
                with self.assertRaises(TimeoutError):
                    self.select([A], api)
        finally:
            release.set()


class MainTest(unittest.TestCase):
    def run_main(self, labels: list[str], expansions: dict | None, api) -> Path:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        events = directory / "build_events.json"
        lines = []
        for label in labels:
            lines.append(
                {
                    "id": {"targetConfigured": {"label": label}},
                    "configured": {"testSize": "SMALL"},
                }
            )
            lines.append(
                {"id": {"targetCompleted": {"label": label}}, "completed": {"success": True}}
            )
        events.write_text("".join(json.dumps(line) + "\n" for line in lines), encoding="utf-8")
        output = directory / "selected.txt"
        with (
            patch.object(under_test, "get_expansions", return_value=expansions),
            patch.object(under_test, "_get_evergreen_api", return_value=api),
            patch.object(under_test, "_on_windows", return_value=False),
        ):
            under_test.main(
                [
                    "--build-events",
                    str(events),
                    "--output",
                    str(output),
                    "--skipped-output",
                    str(directory / "skipped.txt"),
                ]
            )
        return output

    def test_writes_selected_labels(self):
        output = self.run_main([A, B], ENABLED, api_returning({"tests": ["src/mongo/db/a_test"]}))
        self.assertEqual(A + "\n", output.read_text(encoding="utf-8"))

    def test_writes_excluded_test_names_for_the_report(self):
        output = self.run_main(
            [A, B, C], ENABLED, api_returning({"tests": ["src/mongo/db/query/b_test"]})
        )
        self.assertEqual(
            "src/mongo/db/a_test\nsrc/mongo/util/c_test\n",
            output.with_name("skipped.txt").read_text(encoding="utf-8"),
        )

    def test_writes_empty_file_when_everything_is_excluded(self):
        output = self.run_main([A], ENABLED, api_returning({"tests": []}))
        self.assertEqual("", output.read_text(encoding="utf-8"))

    def test_no_output_when_disabled(self):
        api = api_returning({"tests": []})
        output = self.run_main([A], ENABLED | {"is_patch": "false"}, api)
        self.assertFalse(output.exists())
        api.select_tests.assert_not_called()

    def test_no_output_outside_evergreen(self):
        self.assertFalse(self.run_main([A], None, api_returning({"tests": []})).exists())

    def test_no_output_without_tests(self):
        api = api_returning({"tests": []})
        self.assertFalse(self.run_main([], ENABLED, api).exists())
        api.select_tests.assert_not_called()

    def test_fails_open_on_error(self):
        api = MagicMock()
        api.select_tests.side_effect = ConnectionError("down")
        self.assertFalse(self.run_main([A], ENABLED, api).exists())

    def test_removes_stale_output(self):
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        output = directory / "selected.txt"
        output.write_text("//stale:test\n", encoding="utf-8")
        events = directory / "build_events.json"
        events.write_text("", encoding="utf-8")
        with patch.object(under_test, "get_expansions", return_value=None):
            under_test.main(["--build-events", str(events), "--output", str(output)])
        self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
