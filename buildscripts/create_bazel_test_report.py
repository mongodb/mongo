import json
import time
from glob import glob
from pathlib import Path
from typing import Annotated, Optional

import typer
from typing_extensions import TypedDict

from buildscripts.parse_test_xml import parse_test_xml
from buildscripts.util.expansions import get_expansion


class Result(TypedDict):
    """A single test result"""

    status: str
    test_file: str
    log_raw: str
    start: float
    end: float


class Report(TypedDict):
    """Test report for Evergreen"""

    results: list[Result]


def main(
    testlog_dir: str,
    skipped: Annotated[
        Optional[str],
        typer.Option(
            help="File listing tests that test selection excluded, one per line, to report as skipped."
        ),
    ] = None,
):
    """Create an report.json for Evergreen from bazel test logs."""

    if not get_expansion("create_bazel_test_report"):
        print(
            "Expansion create_bazel_test_report is not set, skipping creating a report from Bazel test logs."
        )
        return

    report = Report({"results": []})
    for test_xml in glob(f"{testlog_dir}/**/test.xml", recursive=True):
        testsuite = parse_test_xml(test_xml).find("testsuite")
        testcase = testsuite.find("testcase")

        # Replace part of the name added by the remote test wrapper script
        test_file = testcase.attrib["name"]

        if testcase.find("error") is not None:
            status = "fail"
        else:
            status = "pass"

        # Bazel writes test logs as UTF-8. Pass the encoding explicitly: the default
        # on Windows is the ANSI code page, and non-ASCII test output would raise
        # UnicodeDecodeError, losing the entire report.
        log_raw = Path(test_xml).with_suffix(".log").read_text(encoding="utf-8", errors="replace")

        # Bazel gives just a duration, while Evergreen expects a start and end
        # time to calculate the duration. Evergreen itself does something similar
        # for when only a duration is known. The duration may be fractional.
        duration = testcase.attrib["time"]
        start = time.time()
        end = start + float(duration)

        report["results"].append(
            Result(
                {
                    "test_file": test_file,
                    "status": status,
                    "start": start,
                    "end": end,
                    "log_raw": log_raw,
                }
            )
        )

    if skipped and Path(skipped).is_file():
        now = time.time()
        for test_file in Path(skipped).read_text(encoding="utf-8").splitlines():
            if test_file:
                report["results"].append(
                    Result(
                        {
                            "test_file": test_file,
                            "status": "skip",
                            "start": now,
                            "end": now,
                            "log_raw": "Excluded by Evergreen test selection (e.g. quarantined).",
                        }
                    )
                )

    if report["results"]:
        with open("report.json", "wt") as fh:
            json.dump(report, fh)
    else:
        print(f"No test.xml found within {testlog_dir}. Not creating a report.")


app = typer.Typer(pretty_exceptions_show_locals=False)
app.command()(main)

if __name__ == "__main__":
    app()
