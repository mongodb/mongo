#!/usr/bin/env python3
"""Check or fix the formatting of ASPIO's Java sources with google-java-format."""

import argparse
import os
import subprocess
import sys
from pathlib import Path

ASPIO_DIR = "src/mongo/db/modules/enterprise/src/streams/aspio/"
FORMAT_OPTIONS = ("--skip-reflowing-long-strings",)


def is_aspio_java_file(path: str) -> bool:
    return path.startswith(ASPIO_DIR) and path.endswith(".java")


def aspio_java_files(repo_root: Path, paths: list[str]) -> list[str]:
    """Return the ASPIO Java files among `paths`, or every one in the checkout if none is given."""
    if not paths:
        output = subprocess.run(
            [
                "git",
                "ls-files",
                "-z",
                "--cached",
                "--others",
                "--exclude-standard",
                "--",
                ASPIO_DIR,
            ],
            cwd=repo_root,
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        paths = output.split("\0")
    return sorted(
        {path for path in paths if is_aspio_java_file(path) and (repo_root / path).is_file()}
    )


def format_command(formatter: Path, files: list[str], *, fix: bool) -> list[str]:
    mode = ["--replace"] if fix else ["--dry-run", "--set-exit-if-changed"]
    return [str(formatter), *mode, *FORMAT_OPTIONS, *files]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--google-java-format", required=True, type=Path)
    parser.add_argument("--fix", action="store_true", help="Format the files in place.")
    parser.add_argument("files", nargs="*", help="Files to check. Defaults to all of ASPIO.")
    args = parser.parse_args(argv)

    workspace = os.environ.get("BUILD_WORKSPACE_DIRECTORY")
    if not workspace:
        print("Run this through Bazel: bazel run lint --fix", file=sys.stderr)
        return 1
    formatter = args.google_java_format.resolve()
    repo_root = Path(workspace)

    files = aspio_java_files(repo_root, args.files)
    if not files:
        print("No ASPIO Java files to check.")
        return 0

    result = subprocess.run(
        format_command(formatter, files, fix=args.fix),
        cwd=repo_root,
        capture_output=True,
        text=True,
    )
    if result.returncode == 0:
        print(f"{'Formatted' if args.fix else 'Checked'} {len(files)} ASPIO Java files.")
        return 0
    if not args.fix and result.stdout.strip():
        print("These ASPIO Java files are not formatted with google-java-format:")
        print(result.stdout.rstrip())
        print("\nRun `bazel run lint --fix` to format them.")
    sys.stderr.write(result.stderr)
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
