"""Ask Evergreen test selection which of the built unit tests a task should run.

USAGE
  unit_test_selection.py --build-events build_events.build.json --output selected.txt
"""

import argparse
import os
import pathlib
import sys
import threading
import traceback
from collections.abc import Callable
from typing import Any

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.append(str(REPO_ROOT))

from buildscripts.bazel_test_groups import built_tests
from buildscripts.util.expansions import get_expansions

# Seconds to wait on the Evergreen select-tests endpoint before giving up and running all test targets.
_SELECT_TESTS_TIMEOUT = 60

# The same patch parameter resmoke reads. When it is empty, resmoke's own default strategies apply.
_STRATEGY_PARAMETER = "test_selection_strategies_array"


def label_to_test_name(label: str, windows: bool) -> str:
    """Return the name Evergreen records for a unit test target's result."""
    package, _, name = label.lstrip("@").removeprefix("//").partition(":")
    path = f"{package}/{name}" if package else name
    if windows:
        return path.replace("/", "\\") + ".exe"
    return path


def _on_windows() -> bool:
    return os.name == "nt"


def selection_enabled(expansions: dict[str, Any]) -> bool:
    """Return whether this task should ask test selection which unit tests to run."""
    enabled = (
        str(expansions.get("enable_evergreen_api_test_selection") or "")
        or str(expansions.get("is_test_selection_enabled") or "")
    ).lower()
    return str(expansions.get("is_patch", "")).lower() == "true" and enabled == "true"


def _strategies(expansions: dict[str, Any]) -> list[str]:
    raw = str(expansions.get(_STRATEGY_PARAMETER) or "")
    strategies = [s.strip() for s in raw.split(",") if s.strip()]
    if strategies:
        return strategies
    # Imported lazily: the resmoke library is only needed when selection is actually enabled.
    from buildscripts.resmokelib.config import DEFAULT_EVERGREEN_TEST_SELECTION_STRATEGY

    return list(DEFAULT_EVERGREEN_TEST_SELECTION_STRATEGY)


def _get_evergreen_api():
    # Imported lazily: the Evergreen client is only needed when selection is actually enabled.
    from buildscripts.resmokelib.utils import evergreen_conn

    return evergreen_conn.get_evergreen_api()


def select_labels(
    labels: list[str],
    expansions: dict[str, Any],
    *,
    windows: bool,
    get_api: Callable[[], Any] | None = None,
) -> list[str]:
    """Return the labels test selection keeps."""
    # Imported lazily: the resmoke library is only needed when selection is actually enabled.
    from buildscripts.resmokelib.utils import test_selection

    bypass = test_selection.parse_bypass_tests(
        expansions.get(test_selection.BYPASS_PARAMETER) or ""
    )
    task_id = expansions.get("task_id") or ""
    task_name = expansions.get("task_name") or ""
    if not task_id or not task_name:
        raise RuntimeError("task_id and task_name expansions are required for test selection")

    names = {label: label_to_test_name(label, windows) for label in labels}
    request = {
        "project_id": str(expansions.get("project", "")),
        "build_variant": str(expansions.get("build_variant", "")),
        "requester": str(expansions.get("requester", "")),
        "task_id": str(task_id),
        "task_name": str(task_name),
        "tests": list(names.values()),
        "strategies": _strategies(expansions),
    }
    evg_api = (get_api or _get_evergreen_api)()

    outcome: dict[str, Any] = {}

    def request_selection():
        try:
            outcome["result"] = evg_api.select_tests(**request)
        except BaseException as exc:
            outcome["error"] = exc

    worker = threading.Thread(target=request_selection, daemon=True)
    worker.start()
    worker.join(_SELECT_TESTS_TIMEOUT)

    if worker.is_alive():
        raise TimeoutError(f"test selection did not answer within {_SELECT_TESTS_TIMEOUT}s")
    if "error" in outcome:
        raise outcome["error"]
    result = outcome["result"]
    if not isinstance(result, dict) or not isinstance(result.get("tests"), list):
        raise RuntimeError(f"test selection returned an unexpected response: {result!r}")

    kept, _ = test_selection.merge_selected_tests(list(names.values()), result["tests"], bypass)
    kept_names = set(kept)
    return [label for label in labels if names[label] in kept_names]


def main(argv: list[str] | None = None) -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "--build-events",
        required=True,
        type=pathlib.Path,
        help="Build event JSON file of the build phase, listing the tests that were built.",
    )
    parser.add_argument(
        "--output",
        required=True,
        type=pathlib.Path,
        help="File to write the selected labels to. Only written if selection was applied.",
    )
    parser.add_argument(
        "--skipped-output",
        type=pathlib.Path,
        help="File to write the Evergreen test names of excluded tests to, for the test report.",
    )
    args = parser.parse_args(argv)

    # A task group may reuse the directory; a stale list must never stand in for this task's.
    args.output.unlink(missing_ok=True)
    if args.skipped_output:
        args.skipped_output.unlink(missing_ok=True)

    expansions = get_expansions()
    if not expansions:
        print("Unit test selection: not running in Evergreen; running all tests.")
        return
    if not selection_enabled(expansions):
        print("Unit test selection: not enabled for this task; running all tests.")
        return

    try:
        labels = list(built_tests(args.build_events))
        if not labels:
            print("Unit test selection: no tests were built; nothing to select.")
            return
        windows = _on_windows()
        kept = select_labels(labels, expansions, windows=windows)
    except Exception:
        # Fail open: test selection is an optimization, so a failure must cost time, not coverage.
        traceback.print_exc()
        print("Unit test selection failed; running all tests.")
        return

    kept_set = set(kept)
    excluded = [label for label in labels if label not in kept_set]
    print(f"Unit test selection kept {len(kept)} of {len(labels)} tests.")
    if excluded:
        print("Excluded by test selection (e.g. quarantined):")
        for label in excluded:
            print(f"  {label}")
    if args.skipped_output:
        args.skipped_output.write_text(
            "".join(label_to_test_name(label, windows) + "\n" for label in excluded),
            encoding="utf-8",
        )
    args.output.write_text("".join(label + "\n" for label in kept), encoding="utf-8")


if __name__ == "__main__":
    main()
