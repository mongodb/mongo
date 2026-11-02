#!/usr/bin/env bash

set -euo pipefail

source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

assert_eq() {
    local expected="$1"
    local actual="$2"
    local message="$3"

    if [[ "$expected" != "$actual" ]]; then
        fail "${message}: expected '${expected}', got '${actual}'"
    fi
}

assert_contains() {
    [[ "$1" == *"$2"* ]] || fail "$3: '$1' does not contain '$2'"
}

assert_not_contains() {
    [[ "$1" != *"$2"* ]] || fail "$3: '$1' contains '$2'"
}

new_tmpdir() {
    mktemp -d "${TEST_TMPDIR}/bazel_evergreen_shutils.XXXXXX"
}

make_fake_bazel() {
    local tmpdir="$1"
    local fake_bazel="${tmpdir}/fake_bazel.sh"

    cat >"$fake_bazel" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

printf '%s\n' "$*" >>"$FAKE_BAZEL_LOG"

case "$*" in
    "--batch info output_base")
        echo "unexpected --batch invocation" >&2
        exit 98
        ;;
    "info output_base")
        printf '%s\n' "$FAKE_BAZEL_OUTPUT_BASE"
        ;;
    "info command_log")
        printf '%s\n' "$FAKE_BAZEL_COMMAND_LOG"
        ;;
    "build //evergreen:fake_target")
        exit 0
        ;;
    *)
        echo "unexpected bazel args: $*" >&2
        exit 99
        ;;
esac
EOF

    chmod +x "$fake_bazel"
    printf '%s\n' "$fake_bazel"
}

test_cache_bazel_output_base_uses_plain_info_once() {
    local tmpdir
    local fake_bazel
    local first_output_base
    local second_output_base
    local -a invocations=()

    tmpdir="$(new_tmpdir)"
    export FAKE_BAZEL_LOG="${tmpdir}/invocations.log"
    export FAKE_BAZEL_OUTPUT_BASE="${tmpdir}/output-base"
    export FAKE_BAZEL_COMMAND_LOG="${tmpdir}/command.log"
    : >"$FAKE_BAZEL_LOG"
    : >"$FAKE_BAZEL_COMMAND_LOG"
    fake_bazel="$(make_fake_bazel "$tmpdir")"

    BAZEL_EVERGREEN_OUTPUT_BASE=""
    bazel_evergreen_shutils::cache_bazel_output_base "$fake_bazel"

    first_output_base="$(bazel_evergreen_shutils::bazel_output_base "$fake_bazel")"
    second_output_base="$(bazel_evergreen_shutils::bazel_output_base "$fake_bazel")"

    assert_eq "$FAKE_BAZEL_OUTPUT_BASE" "$BAZEL_EVERGREEN_OUTPUT_BASE" "cache helper should populate the shared output_base"
    assert_eq "$FAKE_BAZEL_OUTPUT_BASE" "$first_output_base" "first output_base lookup should use the cached value"
    assert_eq "$FAKE_BAZEL_OUTPUT_BASE" "$second_output_base" "second output_base lookup should use the cached value"

    mapfile -t invocations <"$FAKE_BAZEL_LOG"
    assert_eq "1" "${#invocations[@]}" "cache helper should only invoke bazel once"
    assert_eq "info output_base" "${invocations[0]}" "output_base lookup should use plain bazel info"
}

test_provenance_build_invocation_file_selection() {
    assert_eq \
        ".bazel_provenance_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file archive_dist_test mongodb-mongo-v8.3-staging)" \
        "archive_dist_test should create the provenance invocation file"
    assert_eq \
        ".bazel_provenance_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file package mongo-release)" \
        "release package should create the provenance invocation file"
    assert_eq \
        "" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file package mongodb-mongo-v8.3-staging)" \
        "non-server-release package should not create the provenance invocation file"
    assert_eq \
        ".bazel_crypt_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file crypt_create_lib mongo-release)" \
        "crypt_create_lib should create its dedicated invocation file"
    assert_eq \
        "" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file unit_tests mongo-release)" \
        "unrelated tasks should not create a provenance invocation file"
}

test_retry_bazel_cmd_primes_output_base_before_running_bazel() {
    local tmpdir
    local fake_bazel
    local -a invocations=()

    tmpdir="$(new_tmpdir)"
    export FAKE_BAZEL_LOG="${tmpdir}/invocations.log"
    export FAKE_BAZEL_OUTPUT_BASE="${tmpdir}/output-base"
    export FAKE_BAZEL_COMMAND_LOG="${tmpdir}/command.log"
    : >"$FAKE_BAZEL_LOG"
    : >"$FAKE_BAZEL_COMMAND_LOG"
    mkdir -p "${FAKE_BAZEL_OUTPUT_BASE}/server"
    printf '%s\n' "$$" >"${FAKE_BAZEL_OUTPUT_BASE}/server/server.pid.txt"
    fake_bazel="$(make_fake_bazel "$tmpdir")"

    BAZEL_EVERGREEN_OUTPUT_BASE=""
    RETRY_ON_FAIL=0
    evergreen_remote_exec=""
    build_timeout_seconds=""
    last_command_log_path=""
    env=""

    bazel_evergreen_shutils::retry_bazel_cmd 1 "$fake_bazel" build //evergreen:fake_target

    assert_eq "$FAKE_BAZEL_OUTPUT_BASE" "$BAZEL_EVERGREEN_OUTPUT_BASE" "retry wrapper should cache output_base up front"

    mapfile -t invocations <"$FAKE_BAZEL_LOG"
    assert_eq "3" "${#invocations[@]}" "retry wrapper should only query output_base, command_log, and the build"
    assert_eq "info output_base" "${invocations[0]}" "retry wrapper should cache output_base before other bazel calls"
    assert_eq "info command_log" "${invocations[1]}" "retry wrapper should still record the command log path"
    assert_eq "build //evergreen:fake_target" "${invocations[2]}" "retry wrapper should run the requested bazel command"
}

test_cache_bazel_output_base_uses_plain_info_once
test_provenance_build_invocation_file_selection
test_maybe_release_flag_classifies_patch_test_and_release_tasks() {
    local output
    local project="mongodb-mongo-master-nightly"

    output="$({
        MONGO_VERSION_OVERRIDE=""
        is_patch="true"
        release_rbe="false"
        push_bucket="downloads.example.invalid"
        compiling_for_test="false"
        bazel_evergreen_shutils::maybe_release_flag "--config=evg"
    })"
    assert_not_contains "$output" "public-release" "patch builds should not select a release config"

    output="$({
        MONGO_VERSION_OVERRIDE=""
        is_patch="false"
        release_rbe="false"
        push_bucket="downloads.example.invalid"
        compiling_for_test="true"
        bazel_evergreen_shutils::maybe_release_flag "--config=evg"
    })"
    assert_not_contains "$output" "public-release" "test tasks should not select a release config"

    output="$({
        MONGO_VERSION_OVERRIDE=""
        is_patch="false"
        release_rbe="true"
        push_bucket="downloads.example.invalid"
        compiling_for_test="true"
        bazel_evergreen_shutils::maybe_release_flag "--config=evg"
    })"
    assert_not_contains "$output" "public-release" "test tasks should not select the automatic release RBE config"

    output="$({
        MONGO_VERSION_OVERRIDE="9.0.0"
        compiling_for_test="true"
        bazel_evergreen_shutils::maybe_release_flag "--config=evg"
    })"
    assert_contains "$output" "--config=public-release" "explicit release versions should remain enforced"

    output="$({
        MONGO_VERSION_OVERRIDE=""
        is_patch="false"
        release_rbe="false"
        push_bucket="downloads.example.invalid"
        compiling_for_test="false"
        bazel_evergreen_shutils::maybe_release_flag "--config=evg"
    })"
    assert_contains "$output" "--config=public-release-local" "release artifacts should use local release mode"

    output="$({
        MONGO_VERSION_OVERRIDE=""
        is_patch="false"
        release_rbe="true"
        push_bucket="downloads.example.invalid"
        compiling_for_test="false"
        bazel_evergreen_shutils::maybe_release_flag "--config=evg"
    })"
    assert_contains "$output" "--config=public-release-rbe" "explicit release RBE should remain enabled"
}

test_maybe_release_flag_classifies_patch_test_and_release_tasks
test_retry_bazel_cmd_primes_output_base_before_running_bazel

test_toolchain_capture_preserves_analysis_only_target_modes() (
    bazel_evergreen_shutils::is_windows() { return 1; }
    local target
    for target in compiledb :compiledb //:compiledb compiledb_only :compiledb_only //:compiledb_only; do
        if bazel_evergreen_shutils::should_capture_toolchain_provenance "$target"; then
            fail "${target} must not trigger toolchain capture"
        fi
    done
    if bazel_evergreen_shutils::should_capture_toolchain_provenance //src/... --config=compiledb; then
        fail "compiledb configuration must not trigger toolchain capture"
    fi
    if bazel_evergreen_shutils::should_capture_toolchain_provenance //src/... --config compiledb-aspect; then
        fail "compiledb-aspect configuration must not trigger toolchain capture"
    fi
    local value
    for value in 1 true 0; do
        if bazel_evergreen_shutils::should_capture_toolchain_provenance //buildscripts/resmokeconfig/... "--repo_env=no_c++_toolchain=${value}"; then
            fail "a nonempty no_c++_toolchain value must skip toolchain capture"
        fi
        if bazel_evergreen_shutils::should_capture_toolchain_provenance //buildscripts/resmokeconfig/... --repo_env "no_c++_toolchain=${value}"; then
            fail "split --repo_env syntax must skip toolchain capture"
        fi
    done
    if ! bazel_evergreen_shutils::should_capture_toolchain_provenance //src/... --repo_env=no_c++_toolchain=; then
        fail "an empty no_c++_toolchain value leaves the C++ toolchain enabled"
    fi
    if ! bazel_evergreen_shutils::should_capture_toolchain_provenance //src/... --repo_env=no_c++_toolchain=1 --repo_env no_c++_toolchain=; then
        fail "the final repository environment override should determine capture"
    fi
    if env 'no_c++_toolchain=1' bash -c 'source "$1"; bazel_evergreen_shutils::should_capture_toolchain_provenance //src/...' bash "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"; then
        fail "an inherited no_c++_toolchain value must skip toolchain capture"
    fi
    local config
    for config in opt clang-tidy symbol-checker public-release-local; do
        if ! bazel_evergreen_shutils::should_capture_toolchain_provenance //src/... "--config=${config}"; then
            fail "${config} should capture tools separately from the primary build"
        fi
    done
    bazel_evergreen_shutils::is_windows() { return 0; }
    if bazel_evergreen_shutils::should_capture_toolchain_provenance archive-dist-stripped; then
        fail "Windows capture remains deferred"
    fi
)

test_toolchain_capture_preserves_analysis_only_target_modes
