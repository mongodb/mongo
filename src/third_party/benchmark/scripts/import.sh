#!/bin/bash
# This script downloads and imports Google Benchmark.
#
# Turn on strict error checking, like perl use 'strict'
set -xeuo pipefail
IFS=$'\n\t'

NAME="benchmark"

VERSION="mongo/v1.5.3"

LIB_GIT_URL="https://github.com/mongodb-forks/benchmark.git"
LIB_GIT_DIR=$(mktemp -d /tmp/import-benchmark.XXXXXX)

trap 'rm -rf "$LIB_GIT_DIR"' EXIT

DEST_DIR=$(git rev-parse --show-toplevel)/src/third_party/$NAME
DIST=$DEST_DIR/dist
git clone --depth 1 --branch "$VERSION" "$LIB_GIT_URL" "$LIB_GIT_DIR"

SUBDIR_WHITELIST=(
    src
    include/benchmark
    LICENSE
    README.md
)

for subdir in ${SUBDIR_WHITELIST[@]}
do
    parent="$(dirname "$subdir")"
    mkdir -p "$DIST/$parent"
    cp -Rp "$LIB_GIT_DIR/$subdir" "$DIST/$parent/"
done

find "$DIST" -name CMakeLists.txt -delete
