"""Partition the tests selected by a successful build without changing task filters."""

import argparse
import json
from pathlib import Path


def built_tests(build_events: Path) -> dict[str, list[str]]:
    """Return the tests that Bazel successfully built, sorted by label, mapped to their tags."""
    configured_tests: dict[str, list[str]] = {}
    built_targets: set[str] = set()
    with build_events.open(encoding="utf-8") as events:
        for line in events:
            event = json.loads(line)
            event_id = event.get("id", {})
            configured = event.get("configured", {})
            if "testSize" in configured:
                label = event_id["targetConfigured"]["label"]
                configured_tests[label] = configured.get("tag", [])
            if event.get("completed", {}).get("success"):
                built_targets.add(event_id["targetCompleted"]["label"])

    return {
        label: configured_tests[label] for label in sorted(configured_tests.keys() & built_targets)
    }


def partition_tests(
    build_events: Path, keep: set[str] | None = None
) -> tuple[list[str], list[str]]:
    """Return regular and timing-sensitive tests that Bazel successfully built.

    If keep is given, only tests in it are returned.
    """
    regular: list[str] = []
    timing_sensitive: list[str] = []
    for label, tags in built_tests(build_events).items():
        if keep is not None and label not in keep:
            continue
        group = timing_sensitive if "windows_timing_sensitive" in tags else regular
        group.append(label)
    return regular, timing_sensitive


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_events", type=Path)
    parser.add_argument("regular_targets", type=Path)
    parser.add_argument("timing_sensitive_targets", type=Path)
    parser.add_argument(
        "--keep",
        type=Path,
        help="File of labels, one per line, to restrict the groups to (e.g. test selection's).",
    )
    args = parser.parse_args()

    keep = None
    if args.keep:
        keep = set(args.keep.read_text(encoding="utf-8").split())
    regular, timing_sensitive = partition_tests(args.build_events, keep)
    for path, labels in (
        (args.regular_targets, regular),
        (args.timing_sensitive_targets, timing_sensitive),
    ):
        path.write_text("".join(label + "\n" for label in labels), encoding="utf-8")
    print(f"Selected {len(regular)} regular and {len(timing_sensitive)} timing-sensitive tests.")


if __name__ == "__main__":
    main()
