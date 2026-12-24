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
    local haystack="$1"
    local needle="$2"
    local message="$3"

    if [[ "$haystack" != *"$needle"* ]]; then
        fail "${message}: expected output to contain '${needle}'"
    fi
}

assert_not_contains() {
    local haystack="$1"
    local needle="$2"
    local message="$3"

    if [[ "$haystack" == *"$needle"* ]]; then
        fail "${message}: expected output not to contain '${needle}'"
    fi
}

# Replaces a function for the duration of one test. Saves the previous definition (if any) so
# restore_stubbed_functions can put it back -- `unset -f` would delete the production function.
STUBBED_FUNCTION_DEFS=()
STUBBED_FUNCTION_NAMES=()

stub_function() {
    local name="$1"
    local body="$2"

    if declare -F "$name" >/dev/null 2>&1; then
        STUBBED_FUNCTION_DEFS+=("$(declare -f "$name")")
    else
        STUBBED_FUNCTION_NAMES+=("$name")
    fi
    eval "${name}() { ${body} }"
}

restore_stubbed_functions() {
    local name
    # Re-eval saved definitions verbatim; iterate by index to keep multi-line bodies intact.
    local i
    for ((i = 0; i < ${#STUBBED_FUNCTION_DEFS[@]}; i++)); do
        eval "${STUBBED_FUNCTION_DEFS[$i]}"
    done
    for name in ${STUBBED_FUNCTION_NAMES+"${STUBBED_FUNCTION_NAMES[@]}"}; do
        unset -f "$name"
    done
    STUBBED_FUNCTION_DEFS=()
    STUBBED_FUNCTION_NAMES=()
}

count_log_lines() {
    local log_file="$1"
    local pattern="$2"

    awk -v pattern="$pattern" 'index($0, pattern) { count++ } END { print count + 0 }' "$log_file"
}

count_exact_log_lines() {
    local log_file="$1"
    local expected="$2"

    awk -v expected="$expected" '$0 == expected { count++ } END { print count + 0 }' "$log_file"
}

# Avoid the production retry delay in these focused unit tests while recording whether
# the retry loop requested a delay.
sleep() {
    if [[ -n "${FAKE_BAZEL_SLEEP_LOG:-}" ]]; then
        printf '%s\n' "$*" >>"$FAKE_BAZEL_SLEEP_LOG"
    else
        command sleep "$@"
    fi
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
    "info")
        if [[ -n "${FAKE_BAZEL_PIDFILE:-}" ]]; then
            mkdir -p "$(dirname "$FAKE_BAZEL_PIDFILE")"
            printf '%s\n' "$FAKE_BAZEL_SERVER_PID" >"$FAKE_BAZEL_PIDFILE"
        fi
        ;;
    cquery*)
        [[ "$*" == *"--build_tag_filters=resmoke_config"* ]] || {
            echo "resmoke config cquery must filter by tag: $*" >&2
            exit 96
        }
        printf '%s\n' "//buildscripts/resmokeconfig:fake_config bazel-out/fake/config.yml"
        ;;
    "shutdown")
        if [[ -n "${FAKE_BAZEL_PIDFILE:-}" ]]; then
            rm -f "$FAKE_BAZEL_PIDFILE"
        fi
        ;;
    "build //evergreen:fake_target"*)
        attempt=1
        if [[ -n "${FAKE_BAZEL_BUILD_COUNT_FILE:-}" ]]; then
            if [[ -f "$FAKE_BAZEL_BUILD_COUNT_FILE" ]]; then
                attempt=$(<"$FAKE_BAZEL_BUILD_COUNT_FILE")
                attempt=$((attempt + 1))
            fi
            printf '%s\n' "$attempt" >"$FAKE_BAZEL_BUILD_COUNT_FILE"
        fi

        case "${FAKE_BAZEL_BUILD_MODE:-success}" in
            success)
                exit 0
                ;;
            fail_once)
                [[ "$attempt" -eq 1 ]] && exit 7
                exit 0
                ;;
            timeout_once)
                if [[ "$attempt" -eq 1 ]]; then
                    if [[ -n "${FAKE_BAZEL_REPLACEMENT_PID:-}" ]]; then
                        printf '%s\n' "$FAKE_BAZEL_REPLACEMENT_PID" >"$FAKE_BAZEL_PIDFILE"
                    fi
                    exit 124
                fi
                exit 0
                ;;
            server_dies_once)
                if [[ "$attempt" -eq 1 ]]; then
                    rm -f "$FAKE_BAZEL_PIDFILE"
                    exit 7
                fi
                exit 0
                ;;
            always_fail)
                exit 7
                ;;
            *)
                echo "unexpected fake build mode: $FAKE_BAZEL_BUILD_MODE" >&2
                exit 97
                ;;
        esac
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

setup_retry_test() {
    local initial_server_state="${1:-running}"

    RETRY_TMPDIR="$(new_tmpdir)"
    export FAKE_BAZEL_LOG="${RETRY_TMPDIR}/invocations.log"
    export FAKE_BAZEL_OUTPUT_BASE="${RETRY_TMPDIR}/output-base"
    export FAKE_BAZEL_COMMAND_LOG="${RETRY_TMPDIR}/command.log"
    export FAKE_BAZEL_PIDFILE="${FAKE_BAZEL_OUTPUT_BASE}/server/server.pid.txt"
    export FAKE_BAZEL_SERVER_PID="$$"
    export FAKE_BAZEL_BUILD_COUNT_FILE="${RETRY_TMPDIR}/build-count.txt"
    export FAKE_BAZEL_BUILD_MODE="success"
    export FAKE_BAZEL_SLEEP_LOG="${RETRY_TMPDIR}/sleep.log"
    : >"$FAKE_BAZEL_LOG"
    : >"$FAKE_BAZEL_COMMAND_LOG"
    : >"$FAKE_BAZEL_SLEEP_LOG"
    mkdir -p "$(dirname "$FAKE_BAZEL_PIDFILE")"
    if [[ "$initial_server_state" == "running" ]]; then
        printf '%s\n' "$FAKE_BAZEL_SERVER_PID" >"$FAKE_BAZEL_PIDFILE"
    fi
    RETRY_FAKE_BAZEL="$(make_fake_bazel "$RETRY_TMPDIR")"

    BAZEL_EVERGREEN_OUTPUT_BASE=""
    RETRY_ON_FAIL=0
    evergreen_remote_exec=""
    build_timeout_seconds=""
    last_command_log_path=""
    env=""
    RETRY_OUTPUT=""
    RETRY_STATUS=0
}

run_retry_test_command() {
    local attempts="$1"

    RETRY_STATUS=0
    RETRY_OUTPUT="$(bazel_evergreen_shutils::retry_bazel_cmd "$attempts" "$RETRY_FAKE_BAZEL" build //evergreen:fake_target 2>&1)" || RETRY_STATUS=$?
}

test_windows_timeout_retries_only_after_the_native_server_stops() (
    setup_retry_test
    FAKE_BAZEL_BUILD_MODE=timeout_once
    FAKE_BAZEL_SERVER_PID=12345
    printf '%s\n' "$FAKE_BAZEL_SERVER_PID" >"$FAKE_BAZEL_PIDFILE"
    printf '%s\n' 134098848000000000 >"$FAKE_BAZEL_OUTPUT_BASE/server/server.starttime"
    stub_function bazel_evergreen_shutils::is_windows 'return 0;'
    stub_function bazel_evergreen_shutils::timeout_prefix 'return 0;'
    stub_function bazel_evergreen_shutils::pid_is_live '[[ -f "$FAKE_BAZEL_PIDFILE" ]];'
    stub_function cygpath 'printf "%s\n" "$2";'
    stub_function powershell.exe '
        printf "powershell.exe %s\n" "$*" >>"$FAKE_BAZEL_LOG"
        [[ "$FAKE_BAZEL_CAN_STOP" == "yes" ]] || return 1
        rm "$FAKE_BAZEL_PIDFILE"
    '

    FAKE_BAZEL_CAN_STOP=no
    run_retry_test_command 2
    assert_eq 124 "$RETRY_STATUS" "a still-running timed-out server must prevent a retry"
    assert_eq 1 "$(cat "$FAKE_BAZEL_BUILD_COUNT_FILE")" "only the timed-out invocation should run"

    : >"$FAKE_BAZEL_LOG"
    printf '0\n' >"$FAKE_BAZEL_BUILD_COUNT_FILE"
    FAKE_BAZEL_CAN_STOP=yes
    run_retry_test_command 2
    assert_eq 0 "$RETRY_STATUS" "retry should succeed after stopping the old server"
    assert_eq 2 "$(cat "$FAKE_BAZEL_BUILD_COUNT_FILE")" "run exactly one retry"
    assert_contains "$(cat "$FAKE_BAZEL_LOG")" \
        "bazel_windows_server_cleanup.ps1 -ServerPid 12345 -ServerStartTime 134098848000000000" \
        "pass the captured PID and creation time to Windows cleanup"
)

test_windows_timeout_does_not_retry_on_a_replacement_server() (
    setup_retry_test
    FAKE_BAZEL_BUILD_MODE=timeout_once
    export FAKE_BAZEL_REPLACEMENT_PID=54321
    printf '%s\n' 12345 >"$FAKE_BAZEL_PIDFILE"
    printf '%s\n' 134098848000000000 >"$FAKE_BAZEL_OUTPUT_BASE/server/server.starttime"
    stub_function bazel_evergreen_shutils::is_windows 'return 0;'
    stub_function bazel_evergreen_shutils::timeout_prefix 'return 0;'
    stub_function bazel_evergreen_shutils::pid_is_live '[[ "$1" == "$(cat "$FAKE_BAZEL_PIDFILE")" ]];'
    stub_function cygpath 'printf "%s\n" "$2";'
    stub_function powershell.exe 'fail "must not try to kill the replacement server";'

    run_retry_test_command 2
    assert_eq 124 "$RETRY_STATUS" "a live replacement server must preserve the timeout"
    assert_eq 1 "$(cat "$FAKE_BAZEL_BUILD_COUNT_FILE")" "do not retry against the replacement server"
)

test_windows_timeout_does_not_kill_a_replacement_or_unverified_server() (
    setup_retry_test
    BAZEL_EVERGREEN_OUTPUT_BASE="$FAKE_BAZEL_OUTPUT_BASE"
    printf '%s\n' 54321 >"$FAKE_BAZEL_PIDFILE"
    stub_function bazel_evergreen_shutils::pid_is_live 'return "$server_status";'
    stub_function cygpath 'printf "%s\n" "$2";'
    stub_function powershell.exe 'printf "%s\n" "cleanup invoked" >>"$FAKE_BAZEL_LOG";'

    server_status=0
    if bazel_evergreen_shutils::terminate_windows_bazel_server 12345 134098848000000000 >/dev/null 2>&1; then
        fail "a changed pidfile must prevent retrying while the old server is still live"
    fi
    server_status=2
    if bazel_evergreen_shutils::terminate_windows_bazel_server 54321 134098848000000000 >/dev/null 2>&1; then
        fail "unknown server liveness must prevent retrying"
    fi
    server_status=0
    if bazel_evergreen_shutils::terminate_windows_bazel_server 54321 "" >/dev/null 2>&1; then
        fail "missing server creation time must prevent retrying"
    fi
    assert_eq "" "$(cat "$FAKE_BAZEL_LOG")" "do not kill a replacement or an unverified server"
)

test_pid_is_live_detects_live_and_dead_pids_on_posix() {
    stub_function bazel_evergreen_shutils::is_windows "return 1;"

    local status=0
    bazel_evergreen_shutils::pid_is_live "$$" || status=$?
    assert_eq "0" "$status" "the current process should be reported as live"

    status=0
    bazel_evergreen_shutils::pid_is_live "notapid" || status=$?
    assert_eq "1" "$status" "a non-numeric PID should be reported as dead"

    restore_stubbed_functions
}

test_pid_is_live_uses_tasklist_on_windows() {
    stub_function bazel_evergreen_shutils::is_windows "return 0;"
    # Emulate the Win32 tool: it lists the PID when the process exists and prints an INFO line
    # otherwise. A bash function satisfies the `command -v tasklist` probe.
    stub_function tasklist '
        if [[ "$*" == *"PID eq 4242"* ]]; then
            echo "java.exe                      4242 Services                   0    2,000,000 K"
        else
            echo "INFO: No tasks are running which match the specified criteria."
        fi
    '

    local status=0
    bazel_evergreen_shutils::pid_is_live 4242 || status=$?
    assert_eq "0" "$status" "tasklist hit should report the server as live"

    status=0
    bazel_evergreen_shutils::pid_is_live 5353 || status=$?
    assert_eq "1" "$status" "tasklist miss should report the server as dead"

    restore_stubbed_functions
}

test_pid_is_live_reports_unknown_when_tasklist_fails() {
    stub_function bazel_evergreen_shutils::is_windows "return 0;"
    # tasklist is present but errors out (access denied, a wedged WMI service, ...). Its own exit
    # status must be consulted: piping into grep would silently turn this into "no match", i.e.
    # a positively dead verdict, and shut down a healthy server.
    stub_function tasklist '
        echo "ERROR: The RPC server is unavailable." >&2
        return 1
    '

    local status=0
    bazel_evergreen_shutils::pid_is_live 4242 || status=$?
    assert_eq "2" "$status" "a failing tasklist should report liveness as undetermined"

    restore_stubbed_functions
}

test_pid_is_live_reports_unknown_when_it_cannot_check() {
    stub_function bazel_evergreen_shutils::is_windows "return 0;"
    # No tasklist available: liveness is undeterminable and must not be reported as death.
    stub_function command '
        if [[ "$*" == "-v tasklist" ]]; then
            return 1
        fi
        builtin command "$@"
    '

    local status=0
    bazel_evergreen_shutils::pid_is_live 4242 || status=$?
    assert_eq "2" "$status" "an unavailable tasklist should report liveness as undetermined"

    restore_stubbed_functions
}

# Regression test for the Windows failure where server.pid.txt holds a native Win32 PID that
# `kill -0` cannot see. The retry loop used to read that as a server death, run `bazel shutdown`
# on a healthy server, and corrupt in-flight external repository fetches (py_host), which then
# failed with "libcrypto-3-x64.dll (Permission denied)" on the next attempt.
test_retry_bazel_cmd_does_not_shutdown_server_when_liveness_is_undetermined() {
    setup_retry_test running
    export FAKE_BAZEL_BUILD_MODE="fail_once"
    RETRY_ON_FAIL=1
    stub_function bazel_evergreen_shutils::pid_is_live "return 2;"

    run_retry_test_command 2

    restore_stubbed_functions

    assert_eq "0" "$RETRY_STATUS" "undetermined liveness should still retry to success"
    assert_eq "0" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "shutdown")" "undetermined liveness must not shut down a possibly-healthy server"
    assert_eq "0" "$(count_log_lines "$FAKE_BAZEL_LOG" "--local_resources=cpu=HOST_CPUS*.5")" "undetermined liveness must not apply the OOM guard"
    assert_not_contains "$RETRY_OUTPUT" "OOM/killed" "undetermined liveness must not be diagnosed as an OOM"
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

test_should_disable_gdb_index_for_all_ci_builds() {
    for task_name_to_check in archive_dist_test archive_dist_test_debug unit_tests; do
        if ! bazel_evergreen_shutils::should_disable_gdb_index "$task_name_to_check"; then
            fail "${task_name_to_check} should disable GDB index generation in CI"
        fi
    done
}

test_remote_unittest_wrapper_is_test_scoped() {
    local bazelrc="${TEST_SRCDIR}/${TEST_WORKSPACE}/.bazelrc"
    local common_run_under
    local test_run_under

    [[ -f "$bazelrc" ]] || fail "the repository .bazelrc should be available to this test"

    common_run_under="$(awk '$1 == "common:remote_unittest" && $2 ~ /^--run_under=/ { print }' "$bazelrc")"
    test_run_under="$(awk '$1 == "test:remote_unittest" && $2 ~ /^--run_under=/ { print }' "$bazelrc")"

    assert_eq "" "$common_run_under" "the test wrapper should not apply to bazel run"
    assert_eq \
        "test:remote_unittest --run_under=//bazel:test_wrapper" \
        "$test_run_under" \
        "the test wrapper should still apply to bazel test"
}

test_query_resmoke_configs_filters_target_universe() {
    local tmpdir
    local fake_bazel
    local output_file

    tmpdir="$(new_tmpdir)"
    export FAKE_BAZEL_LOG="${tmpdir}/invocations.log"
    export FAKE_BAZEL_OUTPUT_BASE="${tmpdir}/output-base"
    export FAKE_BAZEL_COMMAND_LOG="${tmpdir}/command.log"
    : >"$FAKE_BAZEL_LOG"
    : >"$FAKE_BAZEL_COMMAND_LOG"
    fake_bazel="$(make_fake_bazel "$tmpdir")"
    output_file="${tmpdir}/resmoke_suite_configs.yml"

    bazel_evergreen_shutils::query_resmoke_configs "$fake_bazel" "" "$output_file"

    assert_contains "$(<"$FAKE_BAZEL_LOG")" "--build_tag_filters=resmoke_config" \
        "resmoke config discovery should filter cquery's target universe"
    assert_eq \
        "//buildscripts/resmokeconfig:fake_config bazel-out/fake/config.yml" \
        "$(<"$output_file")" \
        "resmoke config discovery should preserve cquery output"
}

test_provenance_build_invocation_file_selection() {
    assert_eq \
        ".bazel_provenance_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file archive_dist_test_future_git_tag_multiversion mongodb-mongo-v8.3-staging)" \
        "future-tag archive task should capture its own provenance invocation"
    assert_eq \
        ".bazel_provenance_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file archive_dist_test mongodb-mongo-v8.3-staging)" \
        "archive_dist_test should create the provenance invocation file"
    assert_eq \
        ".bazel_provenance_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file package mongo-release)" \
        "release package should create the provenance invocation file"
    assert_eq \
        ".bazel_provenance_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file package mongodb-mongo-v8.3-staging)" \
        "release branch package should create the provenance invocation file"
    assert_eq \
        ".bazel_provenance_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file package mongodb-mongo-master-nightly)" \
        "nightly package should create the provenance invocation file"
    assert_eq \
        ".bazel_crypt_build_invocation" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file crypt_create_lib mongo-release)" \
        "crypt_create_lib should create its dedicated invocation file"
    assert_eq \
        "" \
        "$(bazel_evergreen_shutils::get_provenance_build_invocation_file unit_tests mongo-release)" \
        "unrelated tasks should not create a provenance invocation file"
}

test_timeout_prefix_uses_the_expected_fallback_for_each_execution_mode() {
    local tmpdir
    local timeout_bin
    local old_path
    local local_timeout
    local local_test_timeout
    local remote_timeout
    local explicit_timeout
    local kill_after_seconds="${BAZEL_EVG_TIMEOUT_KILL_AFTER_SECONDS:-15}"

    tmpdir="$(new_tmpdir)"
    timeout_bin="${tmpdir}/timeout"
    printf '%s\n' '#!/usr/bin/env bash' 'exit 0' >"$timeout_bin"
    chmod +x "$timeout_bin"

    old_path="$PATH"
    PATH="${tmpdir}:${PATH}"

    local evergreen_remote_exec=""
    local build_timeout_seconds=""
    local_timeout="$(bazel_evergreen_shutils::timeout_prefix "$evergreen_remote_exec" "build")"
    assert_eq \
        "timeout -s QUIT -k ${kill_after_seconds}s 7200" \
        "$local_timeout" \
        "local execution should use a two-hour fallback timeout"

    local_test_timeout="$(bazel_evergreen_shutils::timeout_prefix "$evergreen_remote_exec" "test")"
    assert_eq \
        "" \
        "$local_test_timeout" \
        "local test execution should not use the build fallback timeout"

    evergreen_remote_exec="on"
    remote_timeout="$(bazel_evergreen_shutils::timeout_prefix "$evergreen_remote_exec" "build")"
    assert_eq \
        "timeout -s QUIT -k ${kill_after_seconds}s 3600" \
        "$remote_timeout" \
        "remote execution should retain its one-hour fallback timeout"

    evergreen_remote_exec=""
    build_timeout_seconds="1234"
    explicit_timeout="$(bazel_evergreen_shutils::timeout_prefix "$evergreen_remote_exec" "test")"
    assert_eq \
        "timeout -s QUIT -k ${kill_after_seconds}s 1234" \
        "$explicit_timeout" \
        "an explicit timeout should override the execution-mode fallback"

    PATH="$old_path"
}

test_retry_bazel_cmd_does_not_retry_test_timeouts() {
    local tmpdir
    local fake_bazel
    local timeout_bin
    local old_path

    setup_retry_test running
    tmpdir="$RETRY_TMPDIR"
    fake_bazel="$RETRY_FAKE_BAZEL"
    timeout_bin="${tmpdir}/timeout"
    export FAKE_TIMEOUT_LOG="${tmpdir}/timeout.log"
    : >"$FAKE_TIMEOUT_LOG"
    printf '%s\n' '#!/usr/bin/env bash' 'printf "%s\\n" "$*" >>"$FAKE_TIMEOUT_LOG"' 'exit 124' >"$timeout_bin"
    chmod +x "$timeout_bin"

    old_path="$PATH"
    PATH="${tmpdir}:${PATH}"
    build_timeout_seconds="1"

    RETRY_OUTPUT="$(bazel_evergreen_shutils::retry_bazel_cmd 3 "$fake_bazel" test //evergreen:fake_target 2>&1)" || RETRY_STATUS=$?

    assert_eq "124" "$RETRY_STATUS" "a test timeout should retain its timeout status"
    assert_eq "1" "$(awk 'END {print NR}' "$FAKE_TIMEOUT_LOG")" "a test timeout should not start another attempt"
    assert_not_contains "$RETRY_OUTPUT" "Attempt 2/3" "a test timeout should not retry"

    PATH="$old_path"
}

test_retry_bazel_cmd_reports_a_force_killed_timeout_as_a_timeout() {
    local old_path="$PATH"
    local seconds

    # Only a kill after the full timeout is a timeout. An earlier one is e.g. an OOM kill.
    for seconds in 1 0; do
        setup_retry_test running
        printf '%s\n' '#!/usr/bin/env bash' "sleep $seconds" 'exit 137' >"${RETRY_TMPDIR}/timeout"
        chmod +x "${RETRY_TMPDIR}/timeout"
        PATH="${RETRY_TMPDIR}:${old_path}"
        build_timeout_seconds=$((seconds == 1 ? 1 : 100))

        RETRY_STATUS=0
        RETRY_OUTPUT="$(bazel_evergreen_shutils::retry_bazel_cmd 1 "$RETRY_FAKE_BAZEL" test //evergreen:fake_target 2>&1)" || RETRY_STATUS=$?
        PATH="$old_path"

        if [[ "$seconds" == 1 ]]; then
            assert_eq "124" "$RETRY_STATUS" "a force-killed timeout should be reported as a timeout"
        else
            assert_eq "137" "$RETRY_STATUS" "a kill before the timeout should keep its exit code"
        fi
    done
}

test_windows_cross_rbe_enablement_preserves_other_hosts_and_rollback() {
    local actual
    actual=$(
        source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"
        distro_id=windows-2022-wsl2-xxlarge
        evergreen_remote_exec=off
        bazel_evergreen_shutils::enable_windows_cross_container_rbe
        echo "$evergreen_remote_exec"
    )
    assert_eq "on" "$actual" "Windows compilation should use cross RBE"
    actual=$(
        source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"
        distro_id=release-windows-2022-xxlarge
        evergreen_remote_exec=off
        unset MONGO_WINDOWS_CROSS_DEFAULT_CONFIG
        bazel_evergreen_shutils::enable_windows_cross_container_rbe
        echo "$evergreen_remote_exec ${MONGO_WINDOWS_CROSS_DEFAULT_CONFIG:-unset}"
    )
    assert_eq "on unset" "$actual" "release hosts must not implicitly select MSVC"
    actual=$(
        source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"
        distro_id=release-windows-2022-xxlarge
        evergreen_remote_exec=off
        windows_native_build_tasks="archive_dist_test package crypt_create_lib"
        task_name=package
        bazel_evergreen_shutils::enable_windows_cross_container_rbe
        echo "$evergreen_remote_exec"
    )
    assert_eq "on" "$actual" "release packaging must use the cross toolchain even with stale native metadata"
    actual=$(
        source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"
        distro_id=windows-2022-wsl2-xxlarge
        evergreen_remote_exec=off
        windows_native_build_tasks="archive_dist_test package crypt_create_lib"
        task_name=unit_tests
        bazel_evergreen_shutils::enable_windows_cross_container_rbe
        echo "$evergreen_remote_exec"
    )
    assert_eq "on" "$actual" "release variant unit tests retain cross compilation"
    local original
    for original in on off; do
        actual=$(
            stub_function bazel_evergreen_shutils::is_windows 'return 1;'
            evergreen_remote_exec="$original"
            bazel_evergreen_shutils::enable_windows_cross_container_rbe
            echo "$evergreen_remote_exec"
        )
        assert_eq "$original" "$actual" "other hosts should retain their execution policy"
    done
    local setting value
    for setting in MONGO_WINDOWS_CROSS_DEFAULT_CONFIG MONGO_BAZEL_USE_HERMETIC_CONTAINER; do
        for value in 0 false no off; do
            actual=$(
                stub_function bazel_evergreen_shutils::is_windows 'return 0;'
                export "$setting=$value"
                evergreen_remote_exec=off
                bazel_evergreen_shutils::enable_windows_cross_container_rbe
                echo "$evergreen_remote_exec"
            )
            assert_eq "off" "$actual" "native rollback must preserve disabled RBE"
        done
    done
}

test_windows_unittests_do_not_use_linux_remote_test_runner() {
    local flags
    flags=$(
        source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"
        distro_id=windows-2022-wsl2-xxlarge
        evergreen_remote_exec=on
        task_name=unit_tests
        bazel_evergreen_shutils::compute_local_arg test
    )
    assert_not_contains "$flags" "--config=remote_test" "Windows binaries execute on the host"
    flags=$(
        source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"
        stub_function bazel_evergreen_shutils::is_windows 'return 1;'
        evergreen_remote_exec=on
        task_name=unit_tests
        bazel_evergreen_shutils::compute_local_arg test
    )
    assert_contains "$flags" "--config=remote_test" "Linux remote tests retain their policy"
}

test_compute_local_arg_keeps_cross_rbe_for_ibm_run_mode() {
    local ppc_args
    local s390x_args

    ppc_args="$({
        evergreen_remote_exec="on"
        bazel_evergreen_shutils::bazel_rbe_supported() { return 1; }
        bazel_evergreen_shutils::is_ppc64le() { return 0; }
        bazel_evergreen_shutils::is_s390x() { return 1; }
        bazel_evergreen_shutils::compute_local_arg run
    })"
    assert_contains "$ppc_args" "--local_resources=cpu=48" "PPC run mode should retain its local CPU limit"
    assert_not_contains "$ppc_args" "--jobs=" "PPC cross-RBE should retain the common remote job limit"
    assert_not_contains "$ppc_args" "--config=local" "PPC run mode should retain cross-RBE configuration"

    s390x_args="$({
        evergreen_remote_exec="on"
        bazel_evergreen_shutils::bazel_rbe_supported() { return 1; }
        bazel_evergreen_shutils::is_ppc64le() { return 1; }
        bazel_evergreen_shutils::is_s390x() { return 0; }
        bazel_evergreen_shutils::compute_local_arg run
    })"
    assert_contains "$s390x_args" "--local_resources=cpu=16" "s390x run mode should retain its local CPU limit"
    assert_not_contains "$s390x_args" "--jobs=" "s390x cross-RBE should retain the common remote job limit"
    assert_not_contains "$s390x_args" "--config=local" "s390x run mode should retain cross-RBE configuration"
}

test_compute_local_arg_keeps_engflow_cache_for_non_rbe_run_mode() {
    local remote_unsupported_args
    local remote_disabled_args

    remote_unsupported_args="$({
        evergreen_remote_exec="on"
        bazel_evergreen_shutils::bazel_rbe_supported() { return 1; }
        bazel_evergreen_shutils::is_ppc64le() { return 1; }
        bazel_evergreen_shutils::is_s390x() { return 1; }
        bazel_evergreen_shutils::compute_local_arg run
    })"
    assert_contains "$remote_unsupported_args" "--config=no-remote-exec" "unsupported run hosts should retain the EngFlow asset downloader and cache"
    assert_not_contains "$remote_unsupported_args" "--config=local" "unsupported run hosts should not disable EngFlow access"

    remote_disabled_args="$({
        evergreen_remote_exec="off"
        bazel_evergreen_shutils::bazel_rbe_supported() { return 0; }
        bazel_evergreen_shutils::is_ppc64le() { return 1; }
        bazel_evergreen_shutils::is_s390x() { return 1; }
        bazel_evergreen_shutils::compute_local_arg run
    })"
    assert_contains "$remote_disabled_args" "--config=no-remote-exec" "disabling remote execution should retain the EngFlow asset downloader and cache"
    assert_not_contains "$remote_disabled_args" "--config=local" "disabling remote execution should not disable EngFlow access"
}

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

test_local_release_command_disables_remote_fallback_timeout() {
    if ! bazel_evergreen_shutils::command_uses_local_release \
        build //evergreen:fake_target --config=public-release-local; then
        fail "public-release-local should disable the remote fallback timeout"
    fi
    if ! bazel_evergreen_shutils::command_uses_local_release \
        build //evergreen:fake_target --remote_executor=; then
        fail "an empty remote executor should disable the remote fallback timeout"
    fi
    if bazel_evergreen_shutils::command_uses_local_release \
        build //evergreen:fake_target --config=evg; then
        fail "ordinary test commands should retain the remote fallback timeout"
    fi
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

test_retry_bazel_cmd_reuses_healthy_server_after_regular_failure() {
    setup_retry_test running
    export FAKE_BAZEL_BUILD_MODE="fail_once"
    RETRY_ON_FAIL=1

    run_retry_test_command 2

    assert_eq "0" "$RETRY_STATUS" "regular failure should be retried successfully"
    assert_eq "2" "$(count_log_lines "$FAKE_BAZEL_LOG" "build //evergreen:fake_target")" "regular failure should run the build twice"
    assert_eq "0" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "shutdown")" "regular failure should reuse the healthy server"
    assert_eq "1" "$(count_log_lines "$FAKE_BAZEL_SLEEP_LOG" "60")" "regular failure should retain the retry backoff"
    assert_contains "$RETRY_OUTPUT" "Bazel failed (exit=7); retrying with existing server..." "regular failure should explain that the server is reused"
    assert_not_contains "$RETRY_OUTPUT" "OOM/killed" "regular failure should not be diagnosed as an OOM"
}

test_retry_bazel_cmd_starts_missing_server_with_neutral_message() {
    setup_retry_test missing

    run_retry_test_command 1

    assert_eq "0" "$RETRY_STATUS" "build should succeed after starting a missing server"
    assert_eq "1" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "info")" "missing server should be started once"
    assert_contains "$RETRY_OUTPUT" "Bazel server not running; starting…" "pre-attempt server startup should use neutral logging"
    assert_not_contains "$RETRY_OUTPUT" "likely OOM/killed" "missing pre-attempt server should not be diagnosed as an OOM"
}

test_retry_bazel_cmd_restarts_server_after_unexpected_death() {
    setup_retry_test running
    export FAKE_BAZEL_BUILD_MODE="server_dies_once"
    RETRY_ON_FAIL=1

    run_retry_test_command 2

    assert_eq "0" "$RETRY_STATUS" "server death should be recovered on the next attempt"
    assert_eq "1" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "shutdown")" "server death should clean up the old server state"
    assert_eq "1" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "info")" "server death should restart the server"
    assert_eq "1" "$(count_log_lines "$FAKE_BAZEL_LOG" "--local_resources=cpu=HOST_CPUS*.5")" "server death should apply the OOM guard"
    assert_contains "$RETRY_OUTPUT" "Bazel server exited unexpectedly (possibly OOM/killed). Enabling OOM guard for next attempt and restarting…" "unexpected server death should be diagnosed after the attempt"
}

test_retry_bazel_cmd_fails_fast_when_regular_retries_are_disabled() {
    setup_retry_test running
    export FAKE_BAZEL_BUILD_MODE="always_fail"
    RETRY_ON_FAIL=0

    run_retry_test_command 3

    assert_eq "7" "$RETRY_STATUS" "regular failure should retain its exit status"
    assert_eq "1" "$(count_log_lines "$FAKE_BAZEL_LOG" "build //evergreen:fake_target")" "disabled retries should run the build once"
    assert_eq "0" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "shutdown")" "disabled retries should not restart the server"
    assert_eq "0" "$(count_log_lines "$FAKE_BAZEL_SLEEP_LOG" "60")" "disabled retries should not sleep"
}

test_retry_bazel_cmd_does_not_retry_or_sleep_after_final_failure() {
    setup_retry_test running
    export FAKE_BAZEL_BUILD_MODE="always_fail"
    RETRY_ON_FAIL=1

    run_retry_test_command 1

    assert_eq "7" "$RETRY_STATUS" "final failure should retain its exit status"
    assert_eq "1" "$(count_log_lines "$FAKE_BAZEL_LOG" "build //evergreen:fake_target")" "final failure should run the build once"
    assert_eq "0" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "shutdown")" "final failure should not restart the server"
    assert_eq "0" "$(count_log_lines "$FAKE_BAZEL_SLEEP_LOG" "60")" "final failure should not sleep"
    assert_not_contains "$RETRY_OUTPUT" "retrying" "final failure should not claim that another retry will run"

    setup_retry_test running
    export FAKE_BAZEL_BUILD_MODE="server_dies_once"
    RETRY_ON_FAIL=1

    run_retry_test_command 1

    assert_eq "7" "$RETRY_STATUS" "final server-death failure should retain its exit status"
    assert_eq "0" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "shutdown")" "final server-death failure should not clean up for a nonexistent retry"
    assert_eq "0" "$(count_exact_log_lines "$FAKE_BAZEL_LOG" "info")" "final server-death failure should not restart the server"
    assert_eq "0" "$(count_log_lines "$FAKE_BAZEL_SLEEP_LOG" "60")" "final server-death failure should not sleep"
    assert_not_contains "$RETRY_OUTPUT" "next attempt" "final server-death failure should not claim that another retry will run"
}

test_toolchain_capture_preserves_analysis_only_target_modes() {
    stub_function bazel_evergreen_shutils::is_windows 'return 1;'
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
    stub_function bazel_evergreen_shutils::is_windows 'return 0;'
    if bazel_evergreen_shutils::should_capture_toolchain_provenance archive-dist-stripped; then
        fail "Windows capture remains deferred"
    fi
    restore_stubbed_functions
}

test_gather_failed_tests_uses_task_python_and_absolute_bazel() (
    local tmpdir
    tmpdir="$(new_tmpdir)"
    mkdir -p "$tmpdir/task bin" "$tmpdir/bazel"
    cat >"$tmpdir/task bin/python" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "$*" "$BAZEL_BINARY" "$PYTHONDONTWRITEBYTECODE" >"$GATHER_LAUNCH_LOG"
EOF
    chmod +x "$tmpdir/task bin/python"
    touch "$tmpdir/task bin/bazel" "$tmpdir/bazel/bazelisk.py"
    chmod +x "$tmpdir/task bin/bazel" "$tmpdir/bazel/bazelisk.py"
    export GATHER_LAUNCH_LOG="$tmpdir/launch.log"
    export PATH="$tmpdir/task bin:$PATH"
    local python="$tmpdir/task bin/python"
    cd "$tmpdir"

    stub_function bazel_evergreen_shutils::is_windows 'return 1;'
    local BAZEL_BINARY=bazel
    bazel_evergreen_shutils::gather_failed_tests
    local expected_bazel
    expected_bazel="$(realpath 'task bin/bazel')"
    assert_eq "$(printf '%s\n' buildscripts/gather_failed_tests.py "$expected_bazel" 1)" "$(cat "$GATHER_LAUNCH_LOG")" "collector should use task Python and an absolute Bazelisk path"
    assert_eq bazel "$BAZEL_BINARY" "diagnostics should not change the caller's Bazel path"

    BAZEL_BINARY=bazel/bazelisk.py
    bazel_evergreen_shutils::gather_failed_tests --no-rerun
    expected_bazel="$(realpath bazel/bazelisk.py)"
    assert_contains "$(cat "$GATHER_LAUNCH_LOG")" "$expected_bazel" "relative Bazelisk entry points should also be absolute"
    assert_eq "$(printf '%s\n' 'buildscripts/gather_failed_tests.py --no-rerun' "$expected_bazel" 1)" "$(cat "$GATHER_LAUNCH_LOG")" "collector should forward the resmoke no-rerun policy"

    stub_function bazel_evergreen_shutils::is_windows 'return 0;'
    stub_function cygpath '[[ "$1" == "-m" && "$2" == "$(realpath bazel/bazelisk.py)" ]] || fail "cygpath should receive the absolute entry point"; printf "%s\n" "C:/task bin/bazelisk.py";'
    bazel_evergreen_shutils::gather_failed_tests
    assert_contains "$(cat "$GATHER_LAUNCH_LOG")" 'C:/task bin/bazelisk.py' "native Windows Python should receive a native Bazel path"
)

test_report_remote_execution_cost_reports_existing_beps_and_never_fails() (
    local dir
    dir="$(new_tmpdir)"
    cd "$dir"
    echo '{}' >bep.json
    : >empty.json
    PYTHON_LOG="$dir/python.log"
    stub_function python 'printf "%s\n" "$*" >>"$PYTHON_LOG"; return 1;'
    export task_id=task_1 execution=2

    bazel_evergreen_shutils::report_remote_execution_cost missing.json empty.json bep.json \
        >output.log || fail "a failed report should not fail the task"
    assert_eq \
        "buildscripts/engflow_invocation_cost.py --build-events-file bep.json --report-to-evergreen --task-id task_1 --execution 2" \
        "$(cat "$PYTHON_LOG")" "only the non-empty BEP files should be priced, for this task and execution"
    assert_contains "$(cat output.log)" "WARNING" "a failed report should be called out"

    : >"$PYTHON_LOG"
    bazel_evergreen_shutils::report_remote_execution_cost missing.json empty.json
    assert_eq "" "$(cat "$PYTHON_LOG")" "a task without BEP files has nothing to price"

    mkdir "$_ENGFLOW_TRANSFER_COST_DIR"
    engflow_elb_usd_per_gb=0.006
    bazel_evergreen_shutils::report_remote_execution_cost
    assert_contains "$(cat "$PYTHON_LOG")" "--elb-captures-dir $_ENGFLOW_TRANSFER_COST_DIR --elb-usd-per-gb 0.006" \
        "a task can price transfer even without a BEP"

    : >"$PYTHON_LOG"
    unset task_id
    bazel_evergreen_shutils::report_remote_execution_cost bep.json
    assert_eq "" "$(cat "$PYTHON_LOG")" "there is no task to report to without a task id"
)

test_engflow_measurement_preserves_bazel_exit_code() (
    cd "$(new_tmpdir)"
    local task_id=task_1
    local engflow_transfer_build_sample_percent=100
    unset engflow_transfer_sample_percent
    stub_function bazel_evergreen_shutils::is_windows 'return 1;'
    stub_function bazel_evergreen_shutils::_retry_bazel_cmd 'echo "Bazel invoked"; return 9;'
    stub_function bazel_evergreen_shutils::_engflow_transfer '
        printf "%s\n" "$*"
        if [[ "$1" == finish ]]; then
            rmdir -- "$2"
            return 25
        fi
    '
    local output status=0
    output="$(bazel_evergreen_shutils::retry_bazel_cmd 3 bazel build //evergreen:target)" || status=$?
    assert_eq 9 "$status" "Bazel's exit status survives a failed telemetry export"
    assert_contains "$output" 'build 100 --exit-code 9' "a failed Bazel command still finishes the capture"

    output="$(bazel_evergreen_shutils::retry_bazel_cmd 1 bazel test //evergreen:target)" || status=$?
    assert_eq "Bazel invoked" "$output" "the build default does not sample the test phase"

    stub_function bazel_evergreen_shutils::_engflow_transfer 'echo capture unavailable; return 1;'
    output="$(bazel_evergreen_shutils::retry_bazel_cmd 3 bazel build //evergreen:target)" || status=$?
    assert_contains "$output" 'Bazel invoked' "Bazel still runs if packet capture cannot start"
    assert_eq 9 "$status" "a failed capture does not shadow Bazel's exit status"

    engflow_transfer_sample_percent=0
    status=0
    output="$(bazel_evergreen_shutils::retry_bazel_cmd 3 bazel build //evergreen:target)" || status=$?
    assert_eq 9 "$status" "Bazel's exit status is unchanged with sampling off"
    assert_eq "Bazel invoked" "$output" "a task with sampling off does not start a capture"
)

test_engflow_measurement_wraps_a_direct_build_without_retrying() (
    local workdir
    workdir="$(new_tmpdir)"
    mkdir "$workdir/src"
    cd "$workdir/src"
    local task_id=task_1 engflow_transfer_build_sample_percent=100
    unset engflow_transfer_sample_percent
    stub_function bazel_evergreen_shutils::_engflow_transfer '
        case "$1" in
            start) [[ "$2" == ../.engflow-transfer.* ]] || return 8; echo start ;;
            finish) echo "finish $6"; rmdir -- "$2" ;;
        esac
    '
    stub_function direct_bazel 'echo "$*"; return 7;'

    local output status=0
    output="$(bazel_evergreen_shutils::capture_bazel_phase build direct_bazel build --config=evg)" || status=$?
    assert_eq 7 "$status" "the direct build's failure is preserved"
    assert_eq $'start\nbuild --config=evg\nfinish 7' "$output" "capture must wrap exactly one build"
)

test_gather_failed_tests_uses_task_python_and_absolute_bazel
test_pid_is_live_detects_live_and_dead_pids_on_posix
test_pid_is_live_uses_tasklist_on_windows
test_pid_is_live_reports_unknown_when_it_cannot_check
test_pid_is_live_reports_unknown_when_tasklist_fails
test_retry_bazel_cmd_does_not_shutdown_server_when_liveness_is_undetermined
test_windows_timeout_retries_only_after_the_native_server_stops
test_windows_timeout_does_not_retry_on_a_replacement_server
test_windows_timeout_does_not_kill_a_replacement_or_unverified_server
test_cache_bazel_output_base_uses_plain_info_once
test_should_disable_gdb_index_for_all_ci_builds
test_remote_unittest_wrapper_is_test_scoped
test_query_resmoke_configs_filters_target_universe
test_provenance_build_invocation_file_selection
test_toolchain_capture_preserves_analysis_only_target_modes
test_timeout_prefix_uses_the_expected_fallback_for_each_execution_mode
test_retry_bazel_cmd_does_not_retry_test_timeouts
test_retry_bazel_cmd_reports_a_force_killed_timeout_as_a_timeout
test_compute_local_arg_keeps_cross_rbe_for_ibm_run_mode
test_windows_unittests_do_not_use_linux_remote_test_runner
test_windows_cross_rbe_enablement_preserves_other_hosts_and_rollback
test_compute_local_arg_keeps_engflow_cache_for_non_rbe_run_mode
test_maybe_release_flag_classifies_patch_test_and_release_tasks
test_local_release_command_disables_remote_fallback_timeout
test_retry_bazel_cmd_primes_output_base_before_running_bazel
test_retry_bazel_cmd_reuses_healthy_server_after_regular_failure
test_retry_bazel_cmd_starts_missing_server_with_neutral_message
test_retry_bazel_cmd_restarts_server_after_unexpected_death
test_retry_bazel_cmd_fails_fast_when_regular_retries_are_disabled
test_retry_bazel_cmd_does_not_retry_or_sleep_after_final_failure
test_report_remote_execution_cost_reports_existing_beps_and_never_fails
test_engflow_measurement_preserves_bazel_exit_code
test_engflow_measurement_wraps_a_direct_build_without_retrying
