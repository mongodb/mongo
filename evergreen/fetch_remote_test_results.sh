# Downloads bazel test results from remote executions and prepares them for Evergreen ingestion.
#
# Usage:
#   bash fetch_remote_test_results.sh
#
# Assumes the following files exist:
#  ./src/"build_events.json" (or set path in $BEP_FILE)      Build events JSON containing the records of remote test executions
#  engflow.cert and engflow.key located in either ${workdir}/src or ${HOME}/.engflow/creds
#
# Required environment variables:
# * ${test_label} - The resmoke bazel target to get results for, like //buildscripts/resmokeconfig:core
# * ${workdir} - The Evergreen workdir to use for test log and OTel trace ingestion.

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
. "$DIR/bazel_test_results_shutils.sh"
. "$DIR/engflow_links_shutils.sh"

if [[ "${resmoke_rbe_mirror_reenabled}" != "true" && "${build_variant}" == "enterprise-amazon-linux2023-arm64-all-feature-flags-rbe" ]]; then
    echo "Skipping: the RBE mirror variant is disabled. Set the resmoke_rbe_mirror_reenabled project variable to true to enable it. Report to #ask-devprod-test-infrastructure if you have any issues."
    exit 0
fi

# Enumerates test results for each execution of ${test_label}. Shards/retries are individual executions with their own results.
function enumerate_test_results() {
    jq --raw-output --compact-output --arg test_label "${test_label}" 'select(.testResult.testActionOutput != null) |
        .id.testResult as $id |
        select($id.label == $test_label)' "$BEP_FILE"
}

# Checks if a test result record indicates that the test failed.
function is_failure() {
    jq --exit-status '.testResult | select(.status != "PASSED")' <<<$1 >/dev/null
}

# Checks if a test result record indicates that the test timed out.
function is_timeout() {
    jq --exit-status '.testResult | select(.status == "TIMEOUT")' <<<$1 >/dev/null
}

# Returns a file-path safe prefix for an individual test execution.
function target_prefix() {
    jq --raw-output '.id.testResult as $id | .testResult | "\(($id.label | ltrimstr("//") | gsub(":";"\/")))/shard_\($id.shard)"' <<<$1
}

# Downloads one blob from EngFlow, retrying on any curl failure.
#
# A single transient network error (e.g. "curl: (35) Send failure: Connection reset by peer") would
# otherwise leave the shard without its test.outputs zip and report, so the shard is recorded as
# NO_REPORT and the target's result task fails even though every test passed. curl's own --retry
# does not cover connection resets, and --retry-all-errors needs curl >= 7.71 (RHEL 8 has 7.61),
# so retry in bash instead.
function download_with_retry() {
    local output=$1
    local uri=$2
    local max_attempts=5
    local attempt=1
    local delay=2

    while true; do
        # --fail turns HTTP errors into a non-zero exit instead of saving the error body as the file.
        if curl --silent --show-error --fail --connect-timeout 10 \
            --cert "$ENGFLOW_CERT" --key "$ENGFLOW_KEY" --output "$output" "$uri"; then
            return 0
        fi
        rm -f "$output"
        if [[ "$attempt" -ge "$max_attempts" ]]; then
            echo "  Giving up on $output after $max_attempts attempts" >&2
            return 1
        fi
        echo "  Download of $output failed (attempt $attempt of $max_attempts), retrying in ${delay}s" >&2
        sleep "$delay"
        attempt=$((attempt + 1))
        delay=$((delay * 2))
    done
}

# Downloads the test outputs from EngFlow for a given test result record.
function download_outputs() {
    local test_result=$1
    local is_failure=$2

    jq --raw-output '.id.testResult as $id | .testResult.testActionOutput[] | "\t\($id.shard)\t\(.name)\t\(.uri)"' <<<"$test_result" | while IFS=$'\t' read -r shard name uri; do
        # Always download test.outputs (zip file) and test.log
        # If test failed, also download manifest
        should_download=false
        if [[ "$name" == *'test.outputs'* && "$name" != *'manifest'* ]]; then
            should_download=true
        fi
        if [[ "$name" == *'test.log'* ]]; then
            should_download=true
        fi
        if [[ "$is_failure" == "1" ]]; then
            if [[ "$name" == *'manifest__MANIFEST'* ]]; then
                should_download=true
            fi
        fi

        name="shard_${shard}_${name}"

        if [[ "$should_download" == 'true' ]]; then
            # Convert URIs like bytestream://sodalite.cluster.engflow.com/default/blobs/... to
            # https://sodalite.cluster.engflow.com/api/contentaddressablestorage/v1/instances/default/blobs/...
            if [[ "$uri" =~ ^bytestream://([^/]+)/blobs/(.+)$ ]]; then
                host=$(echo "$uri" | sed 's|^bytestream://\([^/]*\)/blobs/.*|\1|')
                blob_path=$(echo "$uri" | sed 's|^bytestream://[^/]*/blobs/\(.*\)|\1|')
                https_uri="https://$host/api/contentaddressablestorage/v1/instances/default/blobs/$blob_path"
            else
                https_uri="$uri"
            fi
            echo "  Downloading: $name"
            # Flag a lost outputs zip, which holds the report, for record_shard_status. In a file, as
            # this loop is a pipeline subshell.
            if ! download_with_retry "$name" "$https_uri" && [[ "$name" == *.zip ]]; then
                touch download_failed
            fi
        fi
    done
}

# Unzips a test's undeclared outputs zip, and removes the zip if the test passed.
function unzip_outputs() {
    local is_failure=$1

    # Find test.outputs zip file (excluding manifest files)
    local zip_file=$(find . -maxdepth 1 -name '*test.outputs*' -name '*.zip' ! -name '*manifest*' -type f | head -n 1)

    if [[ -n "$zip_file" ]]; then
        local output_dir='test.outputs'
        mkdir -p "$output_dir"
        unzip -o -q "$zip_file" -d "$output_dir"

        # If test passed, remove the zip file. If it failed, the whole thing is going to be attached to the task in Evergreen.
        if [[ "$is_failure" != '1' ]]; then
            rm "$zip_file"
        fi
    fi
}

# Writes a user-friendly bazel invocation for re-running this test target.
# If the test was a jstestfuzz suite, pin the seed, the upstream jstestfuzz
# commit, and (on release branches) the MongoDB target version so the run
# reproduces:
#   --//bazel/resmoke:jstestfuzz_seed=<seed>
#   --repo_env=JSTESTFUZZ_COMMIT=<sha>
#   --//bazel/resmoke:jstestfuzz_branch=<branch>     # only when not master
# If the test was a config fuzzer suite, pins the seed so the run reproduces:
#   --//bazel/resmoke:config_fuzz_seed=<seed>
function write_bazel_invocation() {
    local extra_flags=""
    local seed_file commit_file config_fuzz_seed_file
    seed_file=$(find "${workdir}/results" -name jstestfuzz_seed.txt -type f 2>/dev/null | head -n 1)
    if [[ -n "$seed_file" ]]; then
        local seed
        seed=$(tr -d '[:space:]' <"$seed_file")
        if [[ -n "$seed" ]]; then
            extra_flags+="--//bazel/resmoke:jstestfuzz_seed=${seed} "
        fi
    fi
    commit_file=$(find "${workdir}/results" -name jstestfuzz_commit_sha.txt -type f 2>/dev/null | head -n 1)
    if [[ -n "$commit_file" ]]; then
        local commit
        commit=$(tr -d '[:space:]' <"$commit_file")
        if [[ -n "$commit" ]]; then
            extra_flags+="--repo_env=JSTESTFUZZ_COMMIT=${commit} "
        fi
    fi
    # Only emit --jstestfuzz_branch on release branches; master is the rule's default.
    if [[ -n "${branch_name:-}" && "${branch_name}" != "master" ]]; then
        extra_flags+="--//bazel/resmoke:jstestfuzz_branch=${branch_name} "
    fi
    config_fuzz_seed_file=$(find "${workdir}/results" -name config_fuzz_seed.txt -type f 2>/dev/null | head -n 1)
    if [[ -n "$config_fuzz_seed_file" ]]; then
        local config_fuzz_seed
        config_fuzz_seed=$(tr -d '[:space:]' <"$config_fuzz_seed_file")
        if [[ -n "$config_fuzz_seed" ]]; then
            extra_flags+="--//bazel/resmoke:config_fuzz_seed=${config_fuzz_seed} "
        fi
    fi

    local replacement="${extra_flags}${test_label}"
    local replacement_escaped
    replacement_escaped=$(echo "$replacement" | sed 's/[][\/\.\*^$&]/\\&/g')
    mkdir -p "${workdir}/src/"
    sed "s/\S*\$/${replacement_escaped}/" ${workdir}/resmoke-tests-bazel-invocation.txt | tail -n 1 >"${workdir}/bazel-invocation.txt"
}
function write_engflow_links() {
    local invocation_id link
    invocation_id=$(engflow_links::invocation_id "$BEP_FILE")
    if [[ -z "$invocation_id" ]]; then
        echo "No invocation id in ${BEP_FILE}; not attaching EngFlow links."
        return
    fi

    link=$(engflow_links::target_url "$invocation_id" "${test_label}")
    engflow_links::entry "EngFlow remote execution details - this target" "$link" |
        jq --slurp '.' >"${workdir}/src/engflow_links.json"
    echo "Attaching EngFlow link: ${link}"
}

# Resolves a file path from a list of candidate locations. Returns the first existing file path found.
function resolve_file() {
    local -n paths=$1
    for path in "${paths[@]}"; do
        if [ -f "$path" ]; then
            echo "$path"
            return 0
        fi
    done
    return 1
}

BEP_FILE="${BEP_FILE:-src/build_events.json}"

if ! [ -f "$ENGFLOW_CERT" ]; then
    cert_candidates=(
        "${workdir}/src/engflow.cert"
        "${HOME}/.engflow/creds/engflow.crt"
    )
    ENGFLOW_CERT=$(resolve_file cert_candidates)
fi

if ! [ -f "$ENGFLOW_KEY" ]; then
    key_candidates=(
        "${workdir}/src/engflow.key"
        "${HOME}/.engflow/creds/engflow.key"
    )
    ENGFLOW_KEY=$(resolve_file key_candidates)
fi

if [ ! -f "$BEP_FILE" ]; then
    echo "Error: File '$BEP_FILE' not found" >&2
    exit 1
fi

if [ ! -f "$ENGFLOW_CERT" ]; then
    echo "Error: EngFlow certificate not found at '$ENGFLOW_CERT'" >&2
    exit 1
fi

if [ ! -f "$ENGFLOW_KEY" ]; then
    echo "Error: EngFlow key not found at '$ENGFLOW_KEY'" >&2
    exit 1
fi

fail_task=0
result_count=0
missing_report=0
shard_names=()
shard_statuses=()
shard_test_counts=()

echo "Fetching test results for ${test_label}..."

while IFS= read -r test_result; do
    ((result_count++))
    target_prefix=$(target_prefix "$test_result")
    target_dir="${workdir}/results/$target_prefix"
    mkdir -p "$target_dir"
    pushd "$target_dir" >/dev/null

    is_failure_flag=0
    is_timeout_flag=0
    if is_timeout "$test_result"; then
        is_timeout_flag=1
        is_failure_flag=1
        fail_task=1
        bazel_test_results::write_test_failures_expansion
    elif is_failure "$test_result"; then
        is_failure_flag=1
        fail_task=1
        bazel_test_results::write_test_failures_expansion
    fi

    download_outputs "$test_result" "$is_failure_flag"
    unzip_outputs "$is_failure_flag"
    bazel_test_results::symlink_test_logs

    if ! bazel_test_results::record_shard_status \
        "$target_prefix" "$is_failure_flag" "$is_timeout_flag" \
        shard_names shard_statuses shard_test_counts; then
        if [[ "$is_timeout_flag" -ne 1 ]]; then
            missing_report=1
        fi
    fi

    popd >/dev/null
done < <(enumerate_test_results)

# Check if any results were found
if [[ "$result_count" -eq 0 ]]; then
    echo "Error: No test results found for target '${test_label}' in '$BEP_FILE'." >&2
    echo "The test may have failed to build. Check the logs from the resmoke_tests task." >&2
    exit 1
fi

bazel_test_results::print_executor_logs

bazel_test_results::display_test_summary shard_names shard_statuses shard_test_counts

bazel_test_results::combine_metrics

# A shard whose results couldn't be downloaded says nothing about its tests, so report it as a
# failing test of its own: the task then shows why it failed, rather than failing with no failed test.
if printf '%s\n' "${shard_statuses[@]}" | grep -qx DOWNLOAD_FAILED; then
    jq --null-input 'now as $t | {results: [{status: "fail", exit_code: 1, start: $t, end: $t,
        test_file: "INFRASTRUCTURE FAILURE: could not download test results from EngFlow"}]}' \
        >"${workdir}/results/report_download_failed.json"
fi

failures=$(bazel_test_results::combine_reports)

write_bazel_invocation

write_engflow_links

# Check for system-level failures (TIMEOUT, NO_REPORT or DOWNLOAD_FAILED)
for status in "${shard_statuses[@]}"; do
    if [[ "$status" == "TIMEOUT" || "$status" == "NO_REPORT" || "$status" == "DOWNLOAD_FAILED" ]]; then
        echo "Error: One or more shards had TIMEOUT, NO_REPORT or DOWNLOAD_FAILED status. Not all tests ran or were reported." >&2
        bazel_test_results::write_test_failures_expansion
        exit 1
    fi
done

# Check for test failures
# If there are test failures, write the expansion and exit 0 to let Evergreen mark as failed via test results
has_test_failures=0
for status in "${shard_statuses[@]}"; do
    if [[ "$status" == "FAILED" ]]; then
        has_test_failures=1
        break
    fi
done

if [[ "$has_test_failures" -eq 1 ]]; then
    bazel_test_results::write_test_failures_expansion
fi

exit 0
