# Common helpers for CI Bazel scripts (build/run/test)

set -o errexit
set -o pipefail

# Cache the current workspace's output_base in-process so retry and timeout handlers
# can inspect Bazel state without re-entering the server.
BAZEL_EVERGREEN_OUTPUT_BASE="${BAZEL_EVERGREEN_OUTPUT_BASE:-}"

# --- Pre-flight (assumes prelude.sh already sourced by caller) -------------

bazel_evergreen_shutils::activate_and_cd_src() {
    cd src
    set -o verbose
    bazel_evergreen_shutils::enable_windows_cross_container_rbe
    activate_venv
}

# Windows compilation runs on Linux RBE; Windows test actions remain on the host.
# Preserve explicit native-build policies when diagnosing the cross toolchain.
bazel_evergreen_shutils::enable_windows_cross_container_rbe() {
    case "${MONGO_WINDOWS_CROSS_DEFAULT_CONFIG:-}" in
    0 | false | no | off) return 0 ;;
    esac
    case "${MONGO_BAZEL_USE_HERMETIC_CONTAINER:-}" in
    0 | false | no | off) return 0 ;;
    esac
    if bazel_evergreen_shutils::is_windows; then
        export evergreen_remote_exec=on
        if [[ "${is_patch:-}" == "true" && "${windows_cross_arm_rbe:-}" == "true" ]]; then
            export MONGO_WINDOWS_CROSS_EVERGREEN_ARM_RBE=1
            echo "Windows cross RBE: Linux Arm64 workers (EngFlow Pool=default), native Windows tests"
        fi
    fi
}

# --- Distro quirks -----------------------------------------------------

bazel_evergreen_shutils::export_ssl_paths_if_needed() {
    if [[ -f /etc/os-release ]]; then
        local DISTRO
        DISTRO=$(awk -F '[="]*' '/^PRETTY_NAME/ { print $2 }' </etc/os-release)
        if [[ "$DISTRO" == "Amazon Linux 2" ]]; then
            export SSL_CERT_DIR=/etc/pki/tls/certs
            export SSL_CERT_FILE=/etc/pki/tls/certs/ca-bundle.crt
        elif [[ "$DISTRO" == "Red Hat Enterprise Linux"* ]]; then
            export SSL_CERT_DIR=/etc/pki/ca-trust/extracted/pem
            export SSL_CERT_FILE=/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem
        fi
    fi
}

bazel_evergreen_shutils::is_macos() {
    local -r os="$(uname -s | tr '[:upper:]' '[:lower:]')"
    [[ "${os}" == "darwin" ]] && return 0 || return 1
}

# Evergreen's Windows hosts run these scripts under a Cygwin/MSYS bash, but the Bazel server
# they talk to is a native Win32 process. That mismatch matters for any PID handling: see
# bazel_evergreen_shutils::pid_is_live.
bazel_evergreen_shutils::is_windows() {
    if [[ "${distro_id:-}" == windows-* || "${distro_id:-}" == release-windows-* ]]; then
        return 0
    fi
    local -r os="$(uname -s | tr '[:upper:]' '[:lower:]')"
    case "${os}" in
    cygwin* | mingw* | msys*) return 0 ;;
    *) return 1 ;;
    esac
}

bazel_evergreen_shutils::is_ppc64le() {
    local -r arch="$(uname -m)"
    [[ "${arch}" == "ppc64le" || "${arch}" == "ppc64" || "${arch}" == "ppc" ]] && return 0 || return 1
}

bazel_evergreen_shutils::is_s390x() {
    local -r arch="$(uname -m)"
    [[ "${arch}" == "s390x" || "${arch}" == "s390" ]] && return 0 || return 1
}

bazel_evergreen_shutils::is_s390x_or_ppc64le() {
    if bazel_evergreen_shutils::is_ppc64le || bazel_evergreen_shutils::is_s390x; then
        return 0
    else
        return 1
    fi
}

bazel_evergreen_shutils::bazel_get_binary_path() {
    if bazel_evergreen_shutils::is_macos; then
        echo "bazel"
    elif bazel_evergreen_shutils::is_s390x_or_ppc64le ||
        grep -q "ID=debian" /etc/os-release ||
        grep -q 'ID="sles"' /etc/os-release; then
        echo "bazel/bazelisk.py"
    else
        echo "bazel"
    fi
}

# Run outside Bazel's Python runtime: a nested build can re-fetch that runtime
# while the collector still holds its DLLs open on Windows. Retain the task's
# Bazelisk entry point so diagnostic builds use the same cross-build wrapper.
bazel_evergreen_shutils::gather_failed_tests() {
    local bazel_binary
    bazel_binary="$(realpath "$(command -v "$BAZEL_BINARY")")" || return
    if bazel_evergreen_shutils::is_windows; then
        bazel_binary="$(cygpath -m "$bazel_binary")" || return
    fi
    BAZEL_BINARY="$bazel_binary" PYTHONDONTWRITEBYTECODE=1 \
        "$python" buildscripts/gather_failed_tests.py "$@"
}

# --- RBE/local flags + arch tuning ----------------------------------------

bazel_evergreen_shutils::bazel_rbe_supported() {

    local OS ARCH
    OS="$(uname)"
    ARCH="$(uname -m)"

    if [ "$ARCH" == "aarch64" ] || [ "$ARCH" == "arm64" ] || [ "$ARCH" == "x86_64" ]; then
        return 0
    else
        return 1
    fi
}

# All invocations of bazel_compile.sh are Evergreen CI builds. Keep this policy
# in the wrapper so task, patch, and profile flags cannot re-enable the
# expensive GDB index actions in CI.
bazel_evergreen_shutils::should_disable_gdb_index() {
    return 0
}

# Return the invocation file used to create release binary provenance for a task. The ordinary
# invocation file is still written for every Bazel compile, but provenance must retain the command
# from the task's primary build instead of whichever compile ran last.
bazel_evergreen_shutils::get_provenance_build_invocation_file() {
    local task_name_to_check="${1:-}"
    case "${task_name_to_check}" in
    archive_dist_test | archive_dist_test_future_git_tag_multiversion | package | build_macos_release_archives)
        echo ".bazel_provenance_build_invocation"
        ;;
    crypt_create_lib | build_macos_release_crypt)
        echo ".bazel_crypt_build_invocation"
        ;;
    esac
}

# The compiler/linker version probe supports Linux and macOS targets.
bazel_evergreen_shutils::should_capture_toolchain_provenance() {
    if [[ -n "${windows_cross_flags:-}" ]] || bazel_evergreen_shutils::is_windows; then
        return 1
    fi
    local option
    local previous=""
    # Match the repository rule: any nonempty value selects the noop toolchain.
    # Explicit --repo_env overrides take precedence over the inherited value.
    local inherited_skip_toolchain
    inherited_skip_toolchain="$(printenv 'no_c++_toolchain' || true)"
    local skip_toolchain="$inherited_skip_toolchain"
    for option in "$@"; do
        case "$option" in
        compiledb | :compiledb | //:compiledb | compiledb_only | :compiledb_only | //:compiledb_only | --config=compiledb | --config=compiledb-aspect)
            return 1
            ;;
        --repo_env=no_c++_toolchain=*)
            skip_toolchain="${option#--repo_env=no_c++_toolchain=}"
            ;;
        --repo_env=no_c++_toolchain)
            skip_toolchain="$inherited_skip_toolchain"
            ;;
        esac
        if [[ "$previous" == "--config" && ("$option" == "compiledb" || "$option" == "compiledb-aspect") ]]; then
            return 1
        fi
        if [[ "$previous" == "--repo_env" ]]; then
            case "$option" in
            no_c++_toolchain=*) skip_toolchain="${option#no_c++_toolchain=}" ;;
            no_c++_toolchain) skip_toolchain="$inherited_skip_toolchain" ;;
            esac
        fi
        previous="$option"
    done
    [[ -z "$skip_toolchain" ]]
}

# Requires: evergreen_remote_exec, task_name (for tests), bazel_args vars optionally.
bazel_evergreen_shutils::compute_local_arg() {
    local mode="${1:-build}" # build|test|run
    local local_arg=""
    if [[ "${evergreen_remote_exec:-}" != "on" ]]; then
        local_arg+=" --jobs=auto"
    elif [[ "$mode" == "test" && "${task_name:-}" == "unit_tests" ]] &&
        ! bazel_evergreen_shutils::is_windows; then
        local_arg+=" --config=remote_test"
        local_arg+=" --test_timeout=660" # Allow extra 60s for coredump on abort

        # Don't cache test results for merge queue and waterfall tasks initially
        if [[ "${is_commit_queue:-}" != "true" && "${requester:-}" != "commit" ]]; then
            local_arg+=" --cache_test_results=auto"
        fi
    fi

    if bazel_evergreen_shutils::is_ppc64le; then
        # Keep local links/tests bounded without overriding the common --jobs=300
        # limit used to feed remote execution.
        local_arg+=" --local_resources=cpu=48"
    fi
    if bazel_evergreen_shutils::is_s390x; then
        local_arg+=" --local_resources=cpu=16"
    fi

    # Run locally when remote execution is disabled or unsupported, while retaining
    # the EngFlow asset downloader, remote cache, and credentials configured by CI.
    # --config=local disables those too, exposing repository fetches to upstream outages.
    if [[ "$mode" == "run" ]]; then
        if [[ "${evergreen_remote_exec:-}" != "on" ]]; then
            local_arg+=" --config=no-remote-exec"
        elif ! bazel_evergreen_shutils::bazel_rbe_supported &&
            ! bazel_evergreen_shutils::is_s390x_or_ppc64le; then
            local_arg+=" --config=no-remote-exec"
        fi
    fi

    echo "$local_arg"
}

# Keeps only --config flags from a flag string (used to persist consistency)
bazel_evergreen_shutils::extract_config_flags() {
    local all="$*"
    awk '{
    for (i=1;i<=NF;i++) if ($i ~ /^--config(=|$)/) printf "%s ", $i
  }' <<<"$all"
}

# Select release profiles for nightly/release builds and explicit release invocations.
bazel_evergreen_shutils::maybe_release_flag() {
    local local_arg="$1"
    if [[ -n "${MONGO_VERSION_OVERRIDE:-}" ]]; then
        echo "$local_arg --config=public-release"
    elif [[ "${compiling_for_test:-}" == "true" ]]; then
        echo "$local_arg"
    elif [[ "${project:-}" == "mongodb-mongo-master" && "${is_release:-false}" != "true" ]]; then
        echo "$local_arg"
    elif [[ "${release_rbe:-}" == "true" ]]; then
        echo "$local_arg --config=public-release-rbe" # release with RBE (Remote Build Execution)
    elif [[ "${is_patch:-}" == "true" || -z "${push_bucket:-}" ]]; then
        echo "$local_arg" # non-release
    else
        echo "$local_arg --config=public-release-local" # release without RBE (Remote Build Execution)
    fi
}

# --- Timeouts --------------------------------------------------------------

# Use the wrapper's RC resolver so imported/default configurations and aliases
# obey the same policy as explicit flags. prelude.sh loads expansions into shell
# variables, so pass the executing distro explicitly to the Python helper.
bazel_evergreen_shutils::check_release_distro() {
    distro_id="${distro_id:-}" "${python}" -m bazel.wrapper_hook.release_distro --evergreen -- "$@"
}

# Timeout helper: returns a "timeout <secs>" prefix or empty string.
#
# Arguments:
#   $1: "on" when remote execution is enabled
#   $2: Bazel command name (only "build" receives the local fallback timeout)
# Prints a one-time warning to stderr if a timeout was requested but no
# timeout binary is available. Supports macOS 'gtimeout' if installed.
# SIGQUIT triggers Bazel/Bazelisk diagnostics but does not reliably stop the
# full process tree, so follow it with a short kill-after window.
bazel_evergreen_shutils::timeout_prefix() {
    local fallback_remote="${1:-}" # "on" = use the remote-build fallback
    local bazel_command="${2:-}"
    local need_timeout="" # "explicit" | "fallback"
    local timeout_bin=""
    local timeout_kill_after_seconds="${BAZEL_EVG_TIMEOUT_KILL_AFTER_SECONDS:-15}"
    local fallback_timeout_seconds=7200 # Local builds get two hours per attempt.
    local fallback_timeout_label="local-build"

    # Do we want a timeout?
    if [[ -n "${build_timeout_seconds:-}" ]]; then
        need_timeout="explicit"
    elif [[ "$fallback_remote" == "on" ]]; then
        need_timeout="fallback"
        fallback_timeout_seconds=3600
        fallback_timeout_label="remote-build"
    elif [[ "$bazel_command" == "build" ]]; then
        need_timeout="fallback"
    fi

    # Find a timeout binary (GNU coreutils 'timeout' or macOS 'gtimeout')
    if command -v timeout >/dev/null 2>&1; then
        timeout_bin="timeout"
    elif command -v gtimeout >/dev/null 2>&1; then
        timeout_bin="gtimeout"
    fi

    # If needed but unavailable, warn once and return empty
    if [[ -n "$need_timeout" && -z "$timeout_bin" ]]; then
        if [[ -z "${_BAZEL_EVG_TIMEOUT_WARNED:-}" ]]; then
            if [[ "$need_timeout" == "explicit" ]]; then
                echo "[warn] 'timeout' not found; requested ${build_timeout_seconds}s timeout will be ignored." >&2
            else
                echo "[warn] 'timeout' not found; ${fallback_timeout_label} fallback timeout (${fallback_timeout_seconds}s) will be ignored." >&2
            fi
            # Helpful hint for macOS users
            if bazel_evergreen_shutils::is_macos; then
                echo "[hint] On macOS, install coreutils: 'brew install coreutils' (provides 'gtimeout')." >&2
            fi
            _BAZEL_EVG_TIMEOUT_WARNED=1
        fi
        echo "" # no timeout prefix
        return 0
    fi

    # Produce the prefix if we have a binary
    if [[ -n "$timeout_bin" ]]; then
        if [[ "$need_timeout" == "explicit" ]]; then
            echo "$timeout_bin -s QUIT -k ${timeout_kill_after_seconds}s ${build_timeout_seconds}"
        elif [[ "$need_timeout" == "fallback" ]]; then
            echo "$timeout_bin -s QUIT -k ${timeout_kill_after_seconds}s ${fallback_timeout_seconds}"
        else
            echo ""
        fi
    else
        echo ""
    fi
}

# Release artifact commands on IBM waterfall variants use the host-native
# ``public-release-local`` policy.  Those variants intentionally keep the
# Evergreen remote-exec expansion enabled for test/compile tasks, but must not
# inherit the one-hour remote-build fallback timeout while a native release
# link or package is running.
bazel_evergreen_shutils::command_uses_local_release() {
    local arg
    local next
    while [[ "$#" -gt 0 ]]; do
        arg="$1"
        shift
        case "$arg" in
        --config=public-release-local | --remote_executor=)
            return 0
            ;;
        --config | --remote_executor)
            if [[ "$#" -gt 0 ]]; then
                next="$1"
                shift
                [[ "$next" == "public-release-local" || -z "$next" ]] && return 0
            fi
            ;;
        esac
    done
    return 1
}

bazel_evergreen_shutils::is_timeout_exit_code() {
    local ret="$1"
    local timeout_str="${2:-}"
    local timeout_duration="${3:-}"
    local attempt_elapsed_seconds="${4:-0}"

    if [[ "$ret" -eq 124 ]]; then
        return 0
    fi

    # GNU timeout returns 137 when -k escalates from SIGQUIT to SIGKILL.
    if [[ -n "$timeout_str" &&
        "$timeout_str" == *" -k "* &&
        -n "$timeout_duration" &&
        "$ret" -eq 137 &&
        "$attempt_elapsed_seconds" -ge "$timeout_duration" ]]; then
        return 0
    fi

    return 1
}

# --- Bazel server lifecycle & OOM-detect retry -----------------------------

bazel_evergreen_shutils::cache_bazel_output_base() {
    local BAZEL_BINARY="$1"
    local output_base=""

    if [[ -n "${BAZEL_EVERGREEN_OUTPUT_BASE:-}" ]]; then
        return 0
    fi

    # `bazel --batch info output_base` kills a live server because the startup
    # options differ. Cache the normal output_base once while the server is healthy.
    output_base="$("$BAZEL_BINARY" info output_base 2>/dev/null)" || return 1
    [[ -n "$output_base" ]] || return 1
    BAZEL_EVERGREEN_OUTPUT_BASE="$output_base"
}

bazel_evergreen_shutils::bazel_output_base() {
    local BAZEL_BINARY="$1"
    bazel_evergreen_shutils::cache_bazel_output_base "$BAZEL_BINARY" || return 1
    echo "$BAZEL_EVERGREEN_OUTPUT_BASE"
}

bazel_evergreen_shutils::bazel_pidfile_path() {
    local BAZEL_BINARY="$1"
    local ob
    ob="$(bazel_evergreen_shutils::bazel_output_base "$BAZEL_BINARY")" || return 1
    echo "${ob}/server/server.pid.txt"
}

# Answers "is this PID alive?" in a way that works on every platform we build on.
#
# server.pid.txt holds a *native* PID. On Windows that is a Win32 PID with no entry in the
# Cygwin/MSYS PID table, so `kill -0` fails for a perfectly healthy server -- which used to make
# the retry loop diagnose a phantom server death, shut the live server down mid-build, and corrupt
# in-flight external repository fetches. Use tasklist there instead.
#
# Return codes are deliberately three-valued:
#   0 - positively alive
#   1 - positively dead
#   2 - could not determine
# Callers must not treat 2 as death; killing or restarting on an unknown is what caused the
# original bug.
bazel_evergreen_shutils::pid_is_live() {
    local pid="$1"

    [[ "$pid" =~ ^[0-9]+$ ]] || return 1

    if bazel_evergreen_shutils::is_windows; then
        if ! command -v tasklist >/dev/null 2>&1; then
            return 2
        fi
        # Capture tasklist's own status rather than the pipeline's: piping straight into grep
        # would report a *failed* tasklist as "no match", i.e. positively dead, which is exactly
        # the false negative this helper exists to prevent.
        local listing listing_status
        listing="$(MSYS2_ARG_CONV_EXCL='*' tasklist /FI "PID eq ${pid}" /NH 2>/dev/null)"
        listing_status=$?
        if [[ "$listing_status" -ne 0 ]]; then
            return 2
        fi
        # /NH drops the column header; a missing PID yields "INFO: No tasks are running...".
        if grep -q "\b${pid}\b" <<<"$listing"; then
            return 0
        fi
        return 1
    fi

    if kill -0 "$pid" 2>/dev/null; then
        return 0
    fi
    return 1
}

bazel_evergreen_shutils::bazel_server_pid() {
    local BAZEL_BINARY="$1"
    local pf pid
    pf="$(bazel_evergreen_shutils::bazel_pidfile_path "$BAZEL_BINARY")" || return 1
    [[ -f "$pf" ]] || return 1
    pid="$(cat "$pf" 2>/dev/null || true)"
    [[ "$pid" =~ ^[0-9]+$ ]] || return 1
    echo "$pid"
}

bazel_evergreen_shutils::is_bazel_server_running() {
    local BAZEL_BINARY="$1"
    local pid
    pid="$(bazel_evergreen_shutils::bazel_server_pid "$BAZEL_BINARY" 2>/dev/null || true)"
    [[ -n "$pid" ]] || return 1
    bazel_evergreen_shutils::pid_is_live "$pid"
    case "$?" in
    0) return 0 ;;
    # Undetermined: assume the server is up. A false "dead" here triggers a shutdown of a
    # healthy server, which is far more destructive than skipping a restart we did not need.
    2) return 0 ;;
    *) return 1 ;;
    esac
}

bazel_evergreen_shutils::print_bazel_server_pid() {
    local BAZEL_BINARY="$1"
    local pf pid
    pf="$(bazel_evergreen_shutils::bazel_pidfile_path "$BAZEL_BINARY")" || {
        echo "Bazel server pidfile not found (output_base: $(bazel_evergreen_shutils::bazel_output_base "$BAZEL_BINARY" 2>/dev/null || true))"
        return 0
    }
    if [[ -f "$pf" ]]; then
        pid="$(cat "$pf" 2>/dev/null || true)"
        echo "Bazel server pidfile: $pf (PID=${pid:-unknown})"
    else
        echo "Bazel server pidfile not found yet (output_base: $(bazel_evergreen_shutils::bazel_output_base "$BAZEL_BINARY" 2>/dev/null || true))"
    fi
}

# Emits candidate server PIDs by scanning the process table. `pgrep -f "java.*bazel"` only works
# where the server is a child of this PID namespace; on Windows it never matches the native server,
# so this yields nothing there and callers fall back to the pidfile.
bazel_evergreen_shutils::scan_server_pids() {
    if bazel_evergreen_shutils::is_windows; then
        return 0
    fi
    pgrep -f "java.*bazel" 2>/dev/null || true
}

# Keeps a PID if it is alive or if liveness could not be determined; see pid_is_live for why
# "unknown" must not be read as dead.
bazel_evergreen_shutils::_keep_if_not_dead() {
    local pid="$1"
    bazel_evergreen_shutils::pid_is_live "$pid"
    [[ "$?" -ne 1 ]]
}

bazel_evergreen_shutils::fast_bazel_server_pids() {
    local pid
    local -a live_pids=()
    local -A seen_pids=()

    while IFS= read -r pid; do
        if [[ ! "$pid" =~ ^[0-9]+$ ]] || [[ -n "${seen_pids[$pid]:-}" ]]; then
            continue
        fi
        seen_pids["$pid"]=1
        if bazel_evergreen_shutils::_keep_if_not_dead "$pid"; then
            live_pids+=("$pid")
        fi
    done < <(bazel_evergreen_shutils::scan_server_pids)

    if [[ ${#live_pids[@]} -eq 0 ]]; then
        return 1
    fi

    printf '%s\n' "${live_pids[@]}"
}

bazel_evergreen_shutils::bazel_server_pids() {
    local BAZEL_BINARY="$1"
    local pf pid
    local -a candidate_pids=()
    local -a live_pids=()
    local -A seen_pids=()

    pf="$(bazel_evergreen_shutils::bazel_pidfile_path "$BAZEL_BINARY" 2>/dev/null)" || true
    if [[ -f "$pf" ]]; then
        pid="$(cat "$pf" 2>/dev/null || true)"
        if [[ "$pid" =~ ^[0-9]+$ ]]; then
            candidate_pids+=("$pid")
        fi
    fi

    while IFS= read -r pid; do
        if [[ "$pid" =~ ^[0-9]+$ ]]; then
            candidate_pids+=("$pid")
        fi
    done < <(bazel_evergreen_shutils::scan_server_pids)

    for pid in "${candidate_pids[@]}"; do
        if [[ -n "${seen_pids[$pid]:-}" ]]; then
            continue
        fi
        seen_pids["$pid"]=1
        if bazel_evergreen_shutils::_keep_if_not_dead "$pid"; then
            live_pids+=("$pid")
        fi
    done

    if [[ ${#live_pids[@]} -eq 0 ]]; then
        return 1
    fi

    printf '%s\n' "${live_pids[@]}"
}

bazel_evergreen_shutils::bazel_cache_pidfiles() {
    local pattern pidfile
    local -a patterns=(
        "${HOME}/.cache/bazel/_bazel_*/*/server/server.pid.txt"
        "/private/var/tmp/_bazel_*/*/server/server.pid.txt"
        "/var/tmp/_bazel_*/*/server/server.pid.txt"
    )

    shopt -s nullglob
    for pattern in "${patterns[@]}"; do
        for pidfile in $pattern; do
            [[ -f "$pidfile" ]] && echo "$pidfile"
        done
    done
    shopt -u nullglob
}

bazel_evergreen_shutils::bazel_pidfile_path_for_pid() {
    local server_pid="$1"
    local pidfile candidate_pid

    [[ "$server_pid" =~ ^[0-9]+$ ]] || return 1

    while IFS= read -r pidfile; do
        candidate_pid="$(cat "$pidfile" 2>/dev/null || true)"
        if [[ "$candidate_pid" == "$server_pid" ]]; then
            echo "$pidfile"
            return 0
        fi
    done < <(bazel_evergreen_shutils::bazel_cache_pidfiles)

    return 1
}

bazel_evergreen_shutils::request_bazel_jvm_dump() {
    local BAZEL_BINARY="$1"
    local pid
    local signaled_pid=0

    echo "Scanning for bazel server processes to signal." >&2

    while IFS= read -r pid; do
        [[ -z "$pid" ]] && continue
        echo "Sending SIGQUIT to bazel process ${pid}" >&2
        if kill -QUIT "$pid" 2>/dev/null; then
            signaled_pid=1
        else
            echo "Failed to send SIGQUIT to bazel process ${pid}" >&2
        fi
    done < <(bazel_evergreen_shutils::fast_bazel_server_pids || true)

    if [[ "$signaled_pid" -eq 0 ]]; then
        echo "No bazel process found to signal." >&2
        return 1
    fi

    # Bazel's JVM writes thread dumps asynchronously after SIGQUIT.
    sleep 5
}

bazel_evergreen_shutils::terminate_windows_bazel_server() {
    local pid="$1"
    local start_time="$2"
    local current_pid="" status=0
    if [[ ! "$pid" =~ ^[1-9][0-9]*$ ]]; then
        echo "Could not identify the timed-out Windows Bazel server." >&2
        return 1
    fi
    bazel_evergreen_shutils::pid_is_live "$pid" || status=$?

    # Read only the task's cached output base. Querying Bazel here can block
    # behind the timed-out build. It may have started a replacement server.
    if [[ -n "${BAZEL_EVERGREEN_OUTPUT_BASE:-}" ]]; then
        current_pid="$(cat "${BAZEL_EVERGREEN_OUTPUT_BASE}/server/server.pid.txt" 2>/dev/null || true)"
    fi
    if [[ "$status" -eq 1 && (-z "$current_pid" || "$current_pid" == "$pid") ]]; then
        return 0
    fi
    if [[ "$status" -ne 0 || "$current_pid" != "$pid" || ! "$start_time" =~ ^[1-9][0-9]*$ ]]; then
        echo "Could not confirm that PID $pid is the timed-out Windows Bazel server." >&2
        return 1
    fi

    local cleanup_script
    cleanup_script="$(cygpath -aw "$(dirname "${BASH_SOURCE[0]}")/bazel_windows_server_cleanup.ps1")" || return 1
    MSYS2_ARG_CONV_EXCL='*' powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$cleanup_script" \
        -ServerPid "$pid" -ServerStartTime "$start_time" >&2
}

bazel_evergreen_shutils::terminate_bazel_servers() {
    local pid
    local -a bazel_server_pids=()
    local -a stubborn_pids=()

    while IFS= read -r pid; do
        [[ "$pid" =~ ^[0-9]+$ ]] || continue
        bazel_server_pids+=("$pid")
    done < <(bazel_evergreen_shutils::fast_bazel_server_pids || true)

    if [[ ${#bazel_server_pids[@]} -eq 0 ]]; then
        echo "No bazel server processes found to terminate." >&2
        return 0
    fi

    echo "Stopping bazel server processes: ${bazel_server_pids[*]}" >&2
    kill -TERM "${bazel_server_pids[@]}" 2>/dev/null || true
    sleep 5

    for pid in "${bazel_server_pids[@]}"; do
        if kill -0 "$pid" 2>/dev/null; then
            stubborn_pids+=("$pid")
        fi
    done

    if [[ ${#stubborn_pids[@]} -eq 0 ]]; then
        return 0
    fi

    echo "Force killing bazel server processes: ${stubborn_pids[*]}" >&2
    kill -KILL "${stubborn_pids[@]}" 2>/dev/null || true
    sleep 1
}

bazel_evergreen_shutils::bazel_jvm_out_snapshot_dir() {
    echo "bazel_jvm_outs"
}

bazel_evergreen_shutils::bazel_jvm_out_path_for_pid() {
    local server_pid="$1"
    local pidfile output_base candidate

    pidfile="$(bazel_evergreen_shutils::bazel_pidfile_path_for_pid "$server_pid")" || return 1
    output_base="$(dirname "$(dirname "$pidfile")")"

    for candidate in "${output_base}/server/jvm.out" "${output_base}/jvm.out"; do
        if [[ -f "$candidate" ]]; then
            echo "$candidate"
            return 0
        fi
    done

    echo "No bazel jvm.out file found for pid ${server_pid} under ${output_base}" >&2
    return 1
}

bazel_evergreen_shutils::bazel_jvm_out_path() {
    local BAZEL_BINARY="$1"
    local output_base jvm_out_path=""
    local candidate

    output_base="$(bazel_evergreen_shutils::bazel_output_base "$BAZEL_BINARY")" || {
        echo "Unable to determine bazel output_base" >&2
        return 1
    }

    for candidate in "${output_base}/server/jvm.out" "${output_base}/jvm.out"; do
        if [[ -f "$candidate" ]]; then
            jvm_out_path="$candidate"
            break
        fi
    done

    if [[ -z "$jvm_out_path" ]]; then
        echo "No bazel jvm.out file found under ${output_base}" >&2
        return 1
    fi

    echo "$jvm_out_path"
}

bazel_evergreen_shutils::capture_bazel_jvm_out() {
    local BAZEL_BINARY="$1"
    local server_pid="${2:-}"
    local jvm_out_path snapshot_dir timestamp output_prefix output_file
    local capture_index=1

    if [[ -z "$server_pid" ]]; then
        server_pid="$(bazel_evergreen_shutils::bazel_server_pid "$BAZEL_BINARY" 2>/dev/null || true)"
    fi
    if [[ -z "$server_pid" ]]; then
        while IFS= read -r server_pid; do
            [[ -n "$server_pid" ]] && break
        done < <(bazel_evergreen_shutils::fast_bazel_server_pids || true)
    fi

    if [[ -n "$server_pid" ]]; then
        jvm_out_path="$(bazel_evergreen_shutils::bazel_jvm_out_path_for_pid "$server_pid" 2>/dev/null || true)"
    fi
    if [[ -z "$jvm_out_path" ]]; then
        jvm_out_path="$(bazel_evergreen_shutils::bazel_jvm_out_path "$BAZEL_BINARY" 2>/dev/null || true)"
    fi
    [[ -n "$jvm_out_path" ]] || return 1

    snapshot_dir="$(bazel_evergreen_shutils::bazel_jvm_out_snapshot_dir)"
    mkdir -p "$snapshot_dir"

    timestamp=$(date +%Y%m%d_%H%M%S)
    if [[ -n "$server_pid" ]]; then
        output_prefix="${snapshot_dir}/bazel_jvm_out_pid${server_pid}_${timestamp}"
    else
        output_prefix="${snapshot_dir}/bazel_jvm_out_pidunknown_${timestamp}"
    fi

    output_file="${output_prefix}.txt"
    while [[ -e "$output_file" ]]; do
        output_file="${output_prefix}_${capture_index}.txt"
        ((capture_index++))
    done

    cp "$jvm_out_path" "$output_file"
    echo "Captured bazel jvm.out from ${jvm_out_path} to $(pwd)/${output_file}" >&2
    echo "$output_file"
}

bazel_evergreen_shutils::package_bazel_jvm_out() {
    local BAZEL_BINARY="$1"
    local archive_path="${2:-jvm.out.tar.gz}"
    local snapshot_dir live_server_pid=""
    local -a snapshots=()

    snapshot_dir="$(bazel_evergreen_shutils::bazel_jvm_out_snapshot_dir)"
    mkdir -p "$snapshot_dir"

    shopt -s nullglob
    snapshots=("${snapshot_dir}"/*)
    shopt -u nullglob

    while IFS= read -r live_server_pid; do
        [[ -n "$live_server_pid" ]] && break
    done < <(bazel_evergreen_shutils::fast_bazel_server_pids || true)

    if [[ -n "$live_server_pid" || ${#snapshots[@]} -eq 0 ]]; then
        bazel_evergreen_shutils::capture_bazel_jvm_out "$BAZEL_BINARY" "$live_server_pid" >/dev/null || {
            if [[ ${#snapshots[@]} -eq 0 ]]; then
                return 1
            fi
        }
        shopt -s nullglob
        snapshots=("${snapshot_dir}"/*)
        shopt -u nullglob
    fi

    if [[ ${#snapshots[@]} -eq 0 ]]; then
        echo "No captured bazel jvm.out files found under $(pwd)/${snapshot_dir}" >&2
        return 1
    fi

    rm -f "$archive_path"
    tar -czf "$archive_path" -C "$(dirname "$snapshot_dir")" "$(basename "$snapshot_dir")"
    echo "Archived ${#snapshots[@]} bazel jvm dump file(s) from $(pwd)/${snapshot_dir} to $(pwd)/${archive_path}" >&2
}

bazel_evergreen_shutils::jstack_bazel() {
    # Find all bazel processes (Java processes with "bazel" in command line)
    local pids
    pids=$(bazel_evergreen_shutils::fast_bazel_server_pids || true)
    if [[ -z "$pids" ]]; then
        return 1
    fi

    # Skip if jstack is not available
    if ! command -v jstack >/dev/null 2>&1; then
        return 1
    fi

    local timestamp
    timestamp=$(date +%Y%m%d_%H%M%S)

    for pid in $pids; do
        local output_file="bazel_jstack_${timestamp}_pid${pid}.txt"
        jstack "$pid" >"$output_file" 2>&1
    done
}

# Starts server (if needed) and prints PID. Safe to call multiple times.
bazel_evergreen_shutils::ensure_server_and_print_pid() {
    local BAZEL_BINARY="$1"
    _IGN=$("$BAZEL_BINARY" info >/dev/null 2>&1 || true)
    bazel_evergreen_shutils::cache_bazel_output_base "$BAZEL_BINARY" || true
    bazel_evergreen_shutils::print_bazel_server_pid "$BAZEL_BINARY"
}

bazel_evergreen_shutils::write_last_engflow_link() {
    engflow_link=$(grep -Eo 'https://[a-zA-Z0-9./?_=-]+' ${last_command_log_path} | grep 'sodalite\.cluster\.engflow\.com' | tail -n 1)
    echo ${engflow_link} >.engflow_link
}

# The packet capture and the task's cost reporter both run from the workspace.
_ENGFLOW_TRANSFER_COST_DIR=".engflow-transfer-cost"

# Reports estimated EngFlow compute and any priced ELB transfer to the task's EngFlow cost row.
# Takes the invocations' BEP files; files
# that are missing or empty are skipped. A retried bazel command only has its last attempt priced,
# since each attempt overwrites the BEP file. Evergreen replaces the task's cost with every report,
# so the script keeps what the task has reported so far and reports the total: a task can call this
# once per bazel command. Best-effort: failing to price the task must not fail it. Must run from
# the src directory, with the venv active and the task's expansions set.
bazel_evergreen_shutils::report_remote_execution_cost() {
    if [[ -z "${task_id:-}" ]]; then
        return 0
    fi
    local bep
    local bep_args=()
    for bep in "$@"; do
        if [[ -s "$bep" ]]; then
            bep_args+=(--build-events-file "$bep")
        fi
    done
    if [[ -n "${engflow_elb_usd_per_gb:-}" && -d "${_ENGFLOW_TRANSFER_COST_DIR}" ]]; then
        bep_args+=(--elb-captures-dir "${_ENGFLOW_TRANSFER_COST_DIR}" --elb-usd-per-gb "${engflow_elb_usd_per_gb}")
    fi
    if [[ "${#bep_args[@]}" -eq 0 ]]; then
        return 0
    fi
    python buildscripts/engflow_invocation_cost.py "${bep_args[@]}" \
        --report-to-evergreen --task-id "${task_id}" --execution "${execution:-0}" ||
        echo "WARNING: could not report the EngFlow spend of this task to Evergreen."
    return 0
}

# Use the reserved trace directory via the capture script instead of sending telemetry from Bazel.
bazel_evergreen_shutils::_engflow_transfer() {
    local cost_dir=""
    if [[ -n "${engflow_elb_usd_per_gb:-}" ]]; then
        cost_dir="${_ENGFLOW_TRANSFER_COST_DIR}"
    fi
    ENGFLOW_TRANSFER_PROJECT="${project:-}" \
        ENGFLOW_TRANSFER_VARIANT="${build_variant:-}" \
        ENGFLOW_TRANSFER_TASK_NAME="${task_name:-}" \
        ENGFLOW_TRANSFER_TASK_ID="${task_id:-}" \
        ENGFLOW_TRANSFER_EXECUTION="${execution:-0}" \
        ENGFLOW_TRANSFER_REQUESTER="${requester:-}" \
        ENGFLOW_TRANSFER_DISTRO="${distro_id:-}" \
        ENGFLOW_TRANSFER_VERIFIED_DISTROS="${engflow_transfer_verified_distros:-}" \
        ENGFLOW_TRANSFER_TRACE_ID="${OTEL_TRACE_ID:-${otel_trace_id:-}}" \
        ENGFLOW_TRANSFER_PARENT_ID="${OTEL_PARENT_ID:-${otel_parent_id:-}}" \
        ENGFLOW_TRANSFER_COST_DIR="${cost_dir}" \
        "$python" evergreen/engflow_transfer.py "$@"
}

# Measure a Bazel phase without changing the command's retry policy or exit code.
bazel_evergreen_shutils::capture_bazel_phase() {
    local phase="$1"
    shift
    local default_percent=0
    if [[ "$phase" == build ]]; then
        default_percent="${engflow_transfer_build_sample_percent:-0}"
    fi
    local percent="${engflow_transfer_sample_percent:-$default_percent}"
    local capture_dir
    if [[ -n "${task_id:-}" && "$percent" != 0 && "$phase" =~ ^(build|test|run)$ ]] &&
        capture_dir=$(mktemp -d ../.engflow-transfer.XXXXXX); then
        if bazel_evergreen_shutils::_engflow_transfer start "$capture_dir" "$phase" "$percent" \
            --owner-pid "${BASHPID:-$$}"; then
            local status=0
            "$@" || status=$?
            bazel_evergreen_shutils::_engflow_transfer finish "$capture_dir" "$phase" "$percent" --exit-code "$status" ||
                echo "WARNING: could not publish the EngFlow transfer trace."
            return "$status"
        fi
        rmdir "$capture_dir" 2>/dev/null || true
    fi
    "$@"
}

# Include all attempts in one capture when the caller requests retries.
bazel_evergreen_shutils::retry_bazel_cmd() {
    bazel_evergreen_shutils::capture_bazel_phase "${3:-}" bazel_evergreen_shutils::_retry_bazel_cmd "$@"
}

# Generic retry implementation:
#   $1: attempts
#   $3: bazel binary
#   $4..: full bazel subcommand + args (e.g. "build --verbose_failures ...")
# Special handling:
#   - exit 124/137 -> timeout, returned as 124; only build commands retry after a timeout
#   - server death (pid missing) -> restart, then retry
# Returns with global RET set.
bazel_evergreen_shutils::_retry_bazel_cmd() {
    local attempts="$1"
    shift
    local BAZEL_BINARY="$1"
    shift

    # Keep explicit build_timeout_seconds intact, but suppress the remote-mode
    # fallback for host-native release commands. Their Evergreen execution
    # timeout (6h PPC / 24h s390x) is the appropriate upper bound.
    local bazel_command="${1:-}"
    local timeout_remote_exec="${evergreen_remote_exec:-}"
    local raw_rest=("$@")
    if bazel_evergreen_shutils::command_uses_local_release "${raw_rest[@]}"; then
        timeout_remote_exec=""
    fi
    local timeout_str="$(bazel_evergreen_shutils::timeout_prefix "$timeout_remote_exec" "$bazel_command")"
    local timeout_duration=""
    if [[ -n "$timeout_str" ]]; then
        timeout_duration=$(echo "$timeout_str" | awk '{print $NF}')
    fi

    # Cache output_base before the main Bazel command runs so later retry and
    # timeout handling can read pidfiles and JVM logs without invoking Bazel again.
    bazel_evergreen_shutils::cache_bazel_output_base "$BAZEL_BINARY" || true

    # Get command log path for usage afterwards
    # Use the selected Bazel binary so PPC/s390x don't fall back to a different
    # bazel on PATH with different JDK behavior.
    last_command_log_path=$("$BAZEL_BINARY" info command_log 2>/dev/null || true)

    # Everything else is the Bazel subcommand + flags (and possibly redirections/pipes).
    # We *intentionally* keep it as raw words and reassemble to a single string for eval.
    # Once we detect an OOM/server-death, we enable the guard for subsequent attempts.
    local use_oom_guard=false
    local -r OOM_GUARD_FLAG='--local_resources=cpu=HOST_CPUS*.5'

    # Helper: does the current command string already include a local_resources flag?
    _cmd_has_local_resources() {
        [[ "$1" == *"--local_cpu_resources"* ]] || [[ "$1" == *"--local_ram_resources"* ]] || [[ "$1" == *"--local_resources"* ]]
    }

    local RET=1

    for i in $(seq 1 "$attempts"); do
        echo "Attempt ${i}/${attempts}…" >&2

        # Ensure/refresh server & pid before we run (helps produce a fresh pidfile too).
        if ! bazel_evergreen_shutils::is_bazel_server_running "$BAZEL_BINARY"; then
            echo "[retry ${i}] Bazel server not running; starting…" >&2
            "$BAZEL_BINARY" info >/dev/null 2>&1 || true
            bazel_evergreen_shutils::print_bazel_server_pid "$BAZEL_BINARY" >&2
        fi

        local attempt_bazel_server_pid=""
        attempt_bazel_server_pid="$(bazel_evergreen_shutils::bazel_server_pid "$BAZEL_BINARY" 2>/dev/null || true)"
        local attempt_windows_server_start_time=""
        if bazel_evergreen_shutils::is_windows && [[ -n "${BAZEL_EVERGREEN_OUTPUT_BASE:-}" ]]; then
            attempt_windows_server_start_time="$(cat "${BAZEL_EVERGREEN_OUTPUT_BASE}/server/server.starttime" 2>/dev/null || true)"
        fi

        # Reassemble the caller’s words into a single command string for eval.
        # We deliberately do *not* try to be clever here—this restores legacy behavior
        # where quoted pieces inside variables (e.g., --base_dir="..") are honored by the shell.
        local cmd="\"$BAZEL_BINARY\""
        local w
        for w in "${raw_rest[@]}"; do
            cmd+=" $w"
        done

        # If OOM guard is enabled and not already present, append it.
        # (Safe with eval; if the caller added redirections earlier, this is still just an arg.)
        if $use_oom_guard && ! _cmd_has_local_resources "$cmd"; then
            echo "[retry ${i}] Applying OOM guard: ${OOM_GUARD_FLAG}" >&2
            cmd+=" ${OOM_GUARD_FLAG}"
        fi

        local jstack_dumper_pid=""

        # Prefix timeout, if any.
        if [[ -n "$timeout_str" ]]; then
            cmd="${timeout_str} ${cmd}"

            # Start a background monitor to run jstack 5 seconds before the timeout will expire.
            # This is useful information for debugging a rare hang in bazel where the build gets
            # stuck.
            if [[ $timeout_duration -gt 5 ]]; then
                set -m # Enable job control to create a process group
                (
                    sleep $((timeout_duration - 5))
                    bazel_evergreen_shutils::jstack_bazel "$BAZEL_BINARY" || true
                ) &
                jstack_dumper_pid=$!
                set +m # Disable job control
            fi
        fi

        # Run it.
        # NOTE: We *do not* add any redirections here; caller controls logging completely.
        local attempt_start_epoch
        local attempt_elapsed_seconds=0
        attempt_start_epoch=$(date +%s)
        if eval $env "$cmd"; then
            RET=0
            # Kill the jstack dumper if still running
            if [[ -n "$jstack_dumper_pid" ]]; then
                kill -- -$jstack_dumper_pid 2>/dev/null || true
                wait $jstack_dumper_pid 2>/dev/null || true
            fi
            break
        else
            RET=$?
            attempt_elapsed_seconds=$(($(date +%s) - attempt_start_epoch))
            # Kill the jstack dumper if still running
            if [[ -n "$jstack_dumper_pid" ]]; then
                kill -- -$jstack_dumper_pid 2>/dev/null || true
                wait $jstack_dumper_pid 2>/dev/null || true
            fi
        fi

        local has_next_attempt=false
        if [[ "$i" -lt "$attempts" ]]; then
            has_next_attempt=true
        fi

        if bazel_evergreen_shutils::is_timeout_exit_code "$RET" "$timeout_str" "$timeout_duration" "$attempt_elapsed_seconds"; then
            if [[ $RET -eq 137 ]]; then
                echo "Bazel timed out and was force-killed after SIGQUIT." >&2
                # Callers can't tell this from an OOM kill, so report it like any other timeout.
                RET=124
            else
                echo "Bazel timed out." >&2
                if ! bazel_evergreen_shutils::is_windows; then
                    bazel_evergreen_shutils::request_bazel_jvm_dump "$BAZEL_BINARY" || true
                fi
            fi
            # Without the cached output base, capturing the log would query the unresponsive server.
            if ! bazel_evergreen_shutils::is_windows || [[ -n "${BAZEL_EVERGREEN_OUTPUT_BASE:-}" ]]; then
                bazel_evergreen_shutils::capture_bazel_jvm_out "$BAZEL_BINARY" "$attempt_bazel_server_pid" >/dev/null || true
            fi
            if bazel_evergreen_shutils::is_windows; then
                if ! bazel_evergreen_shutils::terminate_windows_bazel_server \
                    "$attempt_bazel_server_pid" "$attempt_windows_server_start_time"; then
                    echo "Skipping the retry because the timed-out Windows build may still be running." >&2
                    break
                fi
            else
                bazel_evergreen_shutils::terminate_bazel_servers || true
            fi
            if [[ "$bazel_command" != "build" ]]; then
                break
            fi
        elif ! bazel_evergreen_shutils::is_bazel_server_running "$BAZEL_BINARY"; then
            if $has_next_attempt; then
                echo "[retry ${i}] Bazel server exited unexpectedly (possibly OOM/killed). Enabling OOM guard for next attempt and restarting…" >&2
                use_oom_guard=true
                "$BAZEL_BINARY" shutdown || true
                "$BAZEL_BINARY" info >/dev/null 2>&1 || true
                bazel_evergreen_shutils::print_bazel_server_pid "$BAZEL_BINARY" >&2
            else
                echo "[retry ${i}] Bazel server exited unexpectedly (possibly OOM/killed)." >&2
            fi
        else
            if [[ ${RETRY_ON_FAIL:-0} -ne 1 ]] || ! $has_next_attempt; then
                break
            fi
            echo "Bazel failed (exit=$RET); retrying with existing server..." >&2
        fi

        if ! $has_next_attempt; then
            break
        fi

        sleep 60
    done

    return "$RET"

}

# --- Test helpers ----------------------------------------------------------

# Multiplies test timeout on slow arches and appends to bazel_args
bazel_evergreen_shutils::maybe_scale_test_timeout_and_append() {
    if [[ -n "${test_timeout_sec:-}" ]]; then
        local scaled="$test_timeout_sec"
        if bazel_evergreen_shutils::is_s390x_or_ppc64le; then
            scaled=$((test_timeout_sec * 4))
        fi
        bazel_args="${bazel_args:-} --test_timeout=${scaled}"
    fi
}

# Queries all resmoke_config targets and outputs YAML key-value pairs.
# Usage: bazel_evergreen_shutils::query_resmoke_configs <bazel_binary> <flags> <output_file>
#   example: bazel_evergreen_shutils::query_resmoke_configs "$BAZEL_BINARY" "${CONFIG_FLAGS}" "resmoke_suite_configs.yml"
# Outputs YAML entries like:
#   //buildscripts/resmokeconfig:core_config: bazel-out/k8-fastbuild/bin/buildscripts/resmokeconfig/core.yml
bazel_evergreen_shutils::query_resmoke_configs() {
    local BAZEL_BINARY="$1"
    local FLAGS="$2"
    local OUTPUT_FILE="$3"

    # Restrict cquery's target universe before analysis. Without this filter, cquery analyzes
    # every target matched by //..., including manual analysis-test fixtures whose expected
    # analysis failures are not caught by their wrapper tests.
    ${BAZEL_BINARY} cquery ${FLAGS} --build_tag_filters=resmoke_config 'kind(resmoke_config, //...)' \
        --output=starlark \
        --starlark:expr='": ".join([str(target.label).replace("@@","")] + [f.path for f in target.files.to_list()]) if target.files.to_list() else ""' \
        >"${OUTPUT_FILE}"
}
