#!/usr/bin/env bash

# Run extracted IBM unit tests with the environment they normally get from Bazel.
set -o errexit

export RUNFILES_DIR="$PWD/bazel-bin/install/bin"
export TEST_SRCDIR="$RUNFILES_DIR"
export TEST_WORKSPACE="_main"
# Some tests open data using paths relative to the Bazel test working directory.
export RESMOKE_CPP_UNIT_TEST_CWD="$RUNFILES_DIR/$TEST_WORKSPACE"
# An archive with no workspace fixtures may not contain this directory.
mkdir -p "$RESMOKE_CPP_UNIT_TEST_CWD"

# Golden files include timestamps rendered in UTC.
export TZ=UTC

# Keep paths short enough for UNIX sockets. This directory is shared by the
# tests in one resmoke invocation and is removed when that invocation exits.
short_tmpdir="$(mktemp -d /tmp/mongo-test.XXXXXX)"
trap 'rm -rf -- "$short_tmpdir"' EXIT
export TMPDIR="$short_tmpdir" TMP="$short_tmpdir" TEMP="$short_tmpdir"

"$@"
