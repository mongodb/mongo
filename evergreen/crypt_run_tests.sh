#!/bin/bash

# This script verifies that specific symbols, and specific symbols only are
# exported in mongo_crypt_v1.so

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
. "$DIR/prelude.sh"
. "$DIR/bazel_evergreen_shutils.sh"

cd src

set -o errexit
set -o verbose

if [[ "$(uname)" != "Linux" || "${multiversion_platform:-}" == "windows" ]]; then
    echo "Skipping test, this is for linux only"
    exit 0
fi

symbols_only=false
require_unittests=false
skip_debuggability_test=false
for arg in "$@"; do
    case "$arg" in
    --symbols-only) symbols_only=true ;;
    --require-unittests) require_unittests=true ;;
    --skip-debuggability-test) skip_debuggability_test=true ;;
    "") ;;
    *)
        echo "Error: unknown crypt test option: $arg"
        exit 1
        ;;
    esac
done

EXTRACT_DIR="bazel-bin/install"
# EXTRACT_DIR is typically a Bazel symlink tree; dereference to the real path up front.
if command -v realpath >/dev/null 2>&1; then
    EXTRACT_DIR="$(realpath "$EXTRACT_DIR")" || {
        echo "Error: can not resolve real path for extract dir: $EXTRACT_DIR"
        exit 1
    }
else
    EXTRACT_DIR="$(readlink -f "$EXTRACT_DIR")" || {
        echo "Error: can not resolve real path for extract dir: $EXTRACT_DIR"
        exit 1
    }
fi

SOPATH="${EXTRACT_DIR}/lib/mongo_crypt_v1.so"
UNITTEST_PATH="${EXTRACT_DIR}/bin/mongo_crypt_shlib_test"

# dump the contents of the extract dir to log
find "$EXTRACT_DIR"

if [ ! -f "$SOPATH" ]; then
    echo "Error: can not find library at: $SOPATH"
    exit 1
fi

#
# Check the set of exported symbols match the expected set of symbols
#
echo "Running Mongo Crypt Shared Library exported symbols test"

expect='mongo_crypt_v1_analyze_query@@MONGO_CRYPT_1.0
mongo_crypt_v1_bson_free@@MONGO_CRYPT_1.0
mongo_crypt_v1_get_version@@MONGO_CRYPT_1.0
mongo_crypt_v1_get_version_str@@MONGO_CRYPT_1.0
mongo_crypt_v1_lib_create@@MONGO_CRYPT_1.0
mongo_crypt_v1_lib_destroy@@MONGO_CRYPT_1.0
mongo_crypt_v1_query_analyzer_create@@MONGO_CRYPT_1.0
mongo_crypt_v1_query_analyzer_destroy@@MONGO_CRYPT_1.0
mongo_crypt_v1_status_create@@MONGO_CRYPT_1.0
mongo_crypt_v1_status_destroy@@MONGO_CRYPT_1.0
mongo_crypt_v1_status_get_code@@MONGO_CRYPT_1.0
mongo_crypt_v1_status_get_error@@MONGO_CRYPT_1.0
mongo_crypt_v1_status_get_explanation@@MONGO_CRYPT_1.0'

actual="$(readelf -W --dyn-syms "$SOPATH" | awk '{ sub(/\[<localentry>: [0-9]+\]/, "") } $5 == "GLOBAL" && $7 != "UND" && $7 != "ABS" { print $8 }' | sort)"

if [ "$actual" != "$expect" ]; then
    echo "Error: symbols are not as expected in: $SOPATH"
    echo "Diff:"
    diff <(echo "$actual") <(echo "$expect")
    exit 1
fi

echo "Mongo Crypt Shared Library exported symbols test succeeded!"

if [[ "$symbols_only" == true ]]; then
    exit 0
fi

#
# If the shared library version of the unit tests exists, run it,
# and the verify it can be debugged with gdb
#
if [ ! -f "$UNITTEST_PATH" ]; then
    if [[ "$require_unittests" == true ]]; then
        echo "Error: can not find required unit test at: $UNITTEST_PATH"
        exit 1
    fi
    echo "Skipping Mongo Crypt Shared Library unit test. Test not found at $UNITTEST_PATH"
    exit 0
fi

echo "Running Mongo Crypt Shared Library unit test"
# The test loads the library by name. Prefer the transferred release library to
# a copy linked into the test archive or installed elsewhere on the host.
LD_LIBRARY_PATH="${EXTRACT_DIR}/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" "$UNITTEST_PATH"
echo "Mongo Crypt Shared Library unit test succeeded!"

if [[ "$skip_debuggability_test" == true ]]; then
    exit 0
fi

echo "Running Mongo Crypt Shared Library debuggability test"
BAZEL_BINARY="$(bazel_evergreen_shutils::bazel_get_binary_path)"
MONGO_WRAPPER_OUTPUT_ALL=1 "$BAZEL_BINARY" run gdb -- "$UNITTEST_PATH" --batch -ex "source ${EXTRACT_DIR}/crypt_debuggability_test.py"
echo "Mongo Crypt Shared Library shared library debuggability test succeeded!"
