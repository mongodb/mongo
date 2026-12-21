# This script is used as a workspace status command
#    bazel build --workspace_status_command="python bazel/workspace_status.py" ...
# to populate key-value pairs in bazel-out/volatile-status.txt and stable-status.txt.
# These files and the key-values can be consumed by bazel rules, but bazel
# pretends volatile-status never changes when deciding what to rebuild.
#
# Note on imports and python versions:
#   This file is executed by Bazel prior to the build. Expect no plugins to
#   be available except those installed by wrapper_hook.py
import os
import pathlib
import sys
from datetime import UTC, datetime

# Prepend repository root to path, to avoid shadowing from bazel runfiles.
REPO_ROOT = str(pathlib.Path(__file__).parent.parent)
sys.path.insert(0, REPO_ROOT)
from bazel.wrapper_hook.install_modules import setup_python_path


def print_stable_key(key: str, value: str):
    """Prints a stable workspace status key-value pair."""
    print(f"STABLE_{key} {value}")


def print_volatile_key(key: str, value: str):
    """Prints a volatile workspace status key-value pair."""
    print(f"{key} {value}")


def print_feature_flag_status():
    setup_python_path()
    try:
        from buildscripts.idl import lib as idl_lib
    except ModuleNotFoundError:
        # Modules will not be installed by wrapper_hook.py during the
        # builds it performs internally (lint, compiledb). In these
        # situations, these volatile keys can simply be skipped.
        return
    groups = idl_lib.get_feature_flag_groups(idl_lib.get_all_feature_flags())
    for group, names in groups.items():
        print_stable_key(group, " ".join(names))


def print_evergreen_expansions():
    for expansion in [
        "build_id",
        "build_variant",
        "distro_id",
        "execution",
        "otel_parent_id",
        "otel_trace_id",
        "project",
        "requester",
        "revision",
        "revision_order_id",
        "task_id",
        "task_name",
        "version_id",
    ]:
        value = os.environ.get(expansion, "")
        if value:
            print_volatile_key(expansion, value)


def main():
    print_evergreen_expansions()
    print_feature_flag_status()
    print_stable_key("CURRENT_YEAR", str(datetime.now(UTC).year))


if __name__ == "__main__":
    main()
