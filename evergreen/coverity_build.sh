#!/bin/env bash
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
. "$DIR/prelude.sh"
. "$DIR/bazel_evergreen_shutils.sh"

cd src

set -eo pipefail

covIdir="$workdir/covIdir"
if [ -d "$covIdir" ]; then
    echo "covIdir already exists, meaning idir extracted after download from S3"
else
    mkdir $workdir/covIdir
fi

activate_venv
export MONGO_WRAPPER_OUTPUT_ALL=1
BAZEL_BINARY="$(bazel_evergreen_shutils::bazel_get_binary_path)"
export BAZEL_BINARY
# number of parallel jobs to use for build.
# Even with scale=0 (the default), bc command adds decimal digits in case of multiplication. Division by 1 gives us a whole number with scale=0
coverity_config_dir="$workdir/coverity/config"
coverity_config_file="$coverity_config_dir/coverity_config.xml"

build_config="--config=local --build_atlas=True --compiler_type=gcc --opt=off --dbg=False --allocator=system --define=MONGO_VERSION=${version}"
bazel_cache="--output_user_root=$workdir/bazel_cache"
compiledb_candidate_pattern_file="$(mktemp "$workdir/install-core-compiledb-candidates.XXXXXX")"
compiledb_target_pattern_file="$(mktemp "$workdir/install-core-compiledb-targets.XXXXXX")"
compatibility_query_file="$(mktemp "$workdir/install-core-compiledb-compat-query.XXXXXX")"
query_stderr_file="$(mktemp "$workdir/install-core-compiledb-query-stderr.XXXXXX")"
trap 'rm -f "$compiledb_candidate_pattern_file" "$compiledb_target_pattern_file" "$compatibility_query_file" "$query_stderr_file"' EXIT

echo "Generating compile_commands.json for Coverity capture"
echo "Resolving mongo_compiledb targets under //:install-core"
query_command=(
    "$BAZEL_BINARY"
    $bazel_cache
    cquery
    $build_config
    'attr("tags", ".*mongo_compiledb.*", deps(//:install-core))'
)
printf ' %q' "${query_command[@]}"
echo
if ! "${query_command[@]}" \
    2>"$query_stderr_file" | grep "//src/mongo" |
    awk '{print $1}' | sort -u >"$compiledb_candidate_pattern_file"; then
    echo "Failed to resolve mongo_compiledb targets under //:install-core"
    cat "$query_stderr_file"
    exit 1
fi

if [ ! -s "$compiledb_candidate_pattern_file" ]; then
    echo "No mongo_compiledb targets found under //:install-core"
    exit 1
fi

echo "Filtering platform-incompatible compiledb targets"
printf 'set(' >"$compatibility_query_file"
tr '\n' ' ' <"$compiledb_candidate_pattern_file" >>"$compatibility_query_file"
printf ')\n' >>"$compatibility_query_file"
compatibility_query_command=(
    "$BAZEL_BINARY"
    $bazel_cache
    cquery
    $build_config
    --config=compiledb
    --query_file="$compatibility_query_file"
    --output=starlark
    --starlark:expr='"%s %s" % (target.label, "INCOMPATIBLE" if "IncompatiblePlatformProvider" in providers(target) else "COMPATIBLE")'
)
printf ' %q' "${compatibility_query_command[@]}"
echo
if ! "${compatibility_query_command[@]}" 2>"$query_stderr_file" |
    awk '
        $1 ~ /^(@@)?\/\// && $2 == "COMPATIBLE" {
            label = $1
            sub(/^@@/, "", label)
            compatible[label] = 1
        }
        $1 ~ /^(@@)?\/\// && $2 == "INCOMPATIBLE" {
            label = $1
            sub(/^@@/, "", label)
            incompatible[label] = 1
        }
        END {
            for (label in compatible) {
                if (!(label in incompatible)) {
                    print label
                }
            }
        }
    ' | sort -u >"$compiledb_target_pattern_file"; then
    echo "Failed to filter platform-compatible mongo_compiledb targets under //:install-core"
    cat "$query_stderr_file"
    exit 1
fi

echo "Contents of $compiledb_target_pattern_file"
cat "$compiledb_target_pattern_file"

if [ ! -s "$compiledb_target_pattern_file" ]; then
    echo "No mongo_compiledb targets found under //:install-core"
    exit 1
fi

build_compiledb_command=(
    "$BAZEL_BINARY"
    $bazel_cache
    build
    $build_config
    --config=compiledb
    --target_pattern_file="$compiledb_target_pattern_file"
)
printf ' %q' "${build_compiledb_command[@]}"
echo
"${build_compiledb_command[@]}"

echo "Setting up clang-tidy IDE files"
"$BAZEL_BINARY" $bazel_cache run $build_config //:setup_clang_tidy

compiledb_output_base="$("$BAZEL_BINARY" $bazel_cache info output_base)"

echo "Writing Bazel execution root for Coverity path normalization"
"$BAZEL_BINARY" $bazel_cache info execution_root >"$workdir/coverity_execroot.txt"
echo "Bazel execution root: $(cat "$workdir/coverity_execroot.txt")"
repo_python=""
# Bazel 9 mangles canonical repo names with "+" and an empty main-repo segment; Bazel 7
# used "~" and prefixed "_main". Try both before falling back to the glob below.
python_candidates=(
    "$compiledb_output_base/external/+setup_mongo_python_toolchains+py_host/dist/bin/python3"
    "$compiledb_output_base/external/_main~setup_mongo_python_toolchains~py_host/dist/bin/python3"
    "$compiledb_output_base/external/py_host/dist/bin/python3"
    "$compiledb_output_base/external/+setup_mongo_python_toolchains+py_host/dist/python.exe"
    "$compiledb_output_base/external/_main~setup_mongo_python_toolchains~py_host/dist/python.exe"
    "$compiledb_output_base/external/py_host/dist/python.exe"
)
for candidate in "${python_candidates[@]}"; do
    if [ -x "$candidate" ]; then
        repo_python="$candidate"
        break
    fi
done
if [ -z "$repo_python" ]; then
    for candidate in "$compiledb_output_base"/external/*py_host*/dist/bin/python3 \
        "$compiledb_output_base"/external/*py_host*/dist/python.exe; do
        if [ -x "$candidate" ]; then
            repo_python="$candidate"
            break
        fi
    done
fi
echo "Resolved repo-rule python: $repo_python"
if [ -z "$repo_python" ] || [ ! -x "$repo_python" ]; then
    echo "Failed to resolve repo-rule python in Bazel output tree"
    exit 1
fi

mkdir -p "$coverity_config_dir"
if [ ! -f "$coverity_config_file" ]; then
    echo "Configuring Coverity compiler capture with default gcc template"
    "$workdir/coverity/bin/cov-configure" --gcc --config "$coverity_config_file"
fi

capture_command=(
    env
    "BUILD_WORKSPACE_DIRECTORY=$PWD"
    "VALIDATE_COMPILE_COMMANDS_RUN_ALL=1"
    "VALIDATE_COMPILE_COMMANDS_OUT_DIR=$workdir/validate_compile_commands_out"
    "$repo_python"
    evergreen/validate_compile_commands.py
)

echo "Running Coverity capture via compile_commands.json replay"
printf ' %q' "${capture_command[@]}"
echo
if $workdir/coverity/bin/cov-build --dir "$covIdir" --config "$coverity_config_file" --verbose 0 --return-emit-failures --parse-error-threshold=99 \
    "${capture_command[@]}"; then
    echo "cov-build was successful"
else
    ret=$?
    echo "cov-build failed with exit code $ret"
    if [ -f "$covIdir/replay-log.txt" ]; then
        cat "$covIdir/replay-log.txt"
    fi
    exit $ret
fi

echo "Compiling user model file into Coverity xmldb format"
# cov-analyze picks up the xmldb from <covIdir>/config/user_models.xmldb automatically
# as its default model location, so no --model-file flag is needed in coverity.yml.
# --concurrency is required because the model file declares concurrency primitives.
model_file="$covIdir/config/user_models.xmldb"
if "$workdir/coverity/bin/cov-make-library" \
    --concurrency \
    --output-file "$model_file" \
    "etc/coverity_models/mongo_models.cpp"; then
    if [ ! -s "$model_file" ]; then
        echo "cov-make-library did not produce a non-empty model file: $model_file" >&2
        exit 1
    fi
    echo "cov-make-library was successful: $model_file"
else
    ret=$?
    echo "cov-make-library failed with exit code $ret" >&2
    exit "$ret"
fi
