#!/usr/bin/env bash
# Runs fetch_remote_test_results.sh against a fake EngFlow (a stub curl) and a synthetic BEP file.

set -uo pipefail

workspace="${TEST_SRCDIR}/${TEST_WORKSPACE}"
label="//jstests/suites:core"

# A zip holding a report.json with one passing test.
ZIP_BASE64="UEsDBBQAAAAAAFKkeF0xZg4wQAAAAEAAAAALAAAAcmVwb3J0Lmpzb257InJlc3VsdHMiOlt7InRlc3RfZmlsZSI6ImEuanMiLCJzdGF0dXMiOiJwYXNzIn1dLCJmYWlsdXJlcyI6MH0KUEsBAhQDFAAAAAAAUqR4XTFmDjBAAAAAQAAAAAsAAAAAAAAAAAAAALSBAAAAAHJlcG9ydC5qc29uUEsFBgAAAAABAAEAOQAAAGkAAAAAAA=="

failures=0
function fail() {
    echo "FAIL: $*" >&2
    failures=$((failures + 1))
}

function assert_contains() {
    grep -qF -- "$2" <<<"$1" || fail "expected output to contain '$2'"
}

function assert_not_contains() {
    ! grep -qF -- "$2" <<<"$1" || fail "expected output not to contain '$2'"
}

# Sets up a fresh run directory and stubs in run_dir. Usage: new_run <name>
function new_run() {
    run_dir="${TEST_TMPDIR}/$1"
    mkdir -p "${run_dir}/bin" "${run_dir}/workdir/src"
    cd "${run_dir}/workdir" || exit 1
    touch engflow.cert engflow.key resmoke-tests-bazel-invocation.txt
    echo "bazel test ${label}" >resmoke-tests-bazel-invocation.txt
    echo "${ZIP_BASE64}" | base64 -d >"${run_dir}/report.zip"

    # Two shards, each with a log and a zip, both of which Bazel says PASSED.
    : >"${run_dir}/build_events.json"
    echo '{"started":{"uuid":"inv-1"}}' >>"${run_dir}/build_events.json"
    for shard in 1 2; do
        jq --null-input --compact-output --arg target "${label}" --argjson shard "${shard}" '{
            id: {testResult: {label: $target, shard: $shard}},
            testResult: {status: "PASSED", testActionOutput: [
                {name: "test.log", uri: "bytestream://engflow.test/blobs/log\($shard)/1"},
                {name: "test.outputs__outputs.zip", uri: "bytestream://engflow.test/blobs/zip\($shard)/1"}
            ]}
        }' >>"${run_dir}/build_events.json"
    done

    # The fake curl fails URIs matching $FAKE_CURL_FAIL, the first $FAKE_CURL_FAIL_TIMES times each.
    cat >"${run_dir}/bin/curl" <<'SH'
#!/usr/bin/env bash
while [[ $# -gt 0 ]]; do
    case "$1" in
    --output) output=$2; shift 2 ;;
    --cert | --key | --connect-timeout) shift 2 ;;
    --*) shift ;;
    *) uri=$1; shift ;;
    esac
done
if [[ -n "${FAKE_CURL_FAIL:-}" && "${uri}" == *"${FAKE_CURL_FAIL}"* ]]; then
    count_file="${FAKE_CURL_DIR}/count_$(echo "${uri}" | tr -c 'a-z0-9' _)"
    count=$(($(cat "${count_file}" 2>/dev/null || echo 0) + 1))
    echo "${count}" >"${count_file}"
    if [[ "${count}" -le "${FAKE_CURL_FAIL_TIMES:-1000}" ]]; then
        echo "curl: (35) Recv failure: Connection reset by peer" >&2
        exit 35
    fi
fi
if [[ "${uri}" == *zip* ]]; then
    cp "${FAKE_CURL_DIR}/report.zip" "${output}"
else
    echo "test log" >"${output}"
fi
SH
    chmod +x "${run_dir}/bin/curl"
    printf '#!/usr/bin/env bash\nexit 0\n' >"${run_dir}/bin/sleep"
    chmod +x "${run_dir}/bin/sleep"
}

# Runs the script and sets $output and $status. Extra arguments are environment assignments.
function run_fetch() {
    output=$(env "$@" \
        PATH="${run_dir}/bin:${PATH}" FAKE_CURL_DIR="${run_dir}" \
        workdir="${run_dir}/workdir" test_label="${label}" BEP_FILE="${run_dir}/build_events.json" \
        ENGFLOW_CERT="${run_dir}/workdir/engflow.cert" ENGFLOW_KEY="${run_dir}/workdir/engflow.key" \
        bash "${workspace}/evergreen/fetch_remote_test_results.sh" 2>&1)
    status=$?
}

# Every download succeeds.
new_run happy
run_fetch
[[ "${status}" -eq 0 ]] || fail "happy path: exit ${status}: ${output}"
[[ "$(jq '.failures' "${run_dir}/workdir/report.json")" == 0 ]] || fail "happy path: failures reported"

# A transient failure is retried away.
new_run transient
run_fetch FAKE_CURL_FAIL=zip2 FAKE_CURL_FAIL_TIMES=2
[[ "${status}" -eq 0 ]] || fail "transient: exit ${status}: ${output}"
assert_contains "${output}" "retrying"
[[ "$(jq '.failures' "${run_dir}/workdir/report.json")" == 0 ]] || fail "transient: failures reported"

# A shard whose results never download is reported as a failing test of its own.
new_run persistent
run_fetch FAKE_CURL_FAIL=zip2
[[ "${status}" -ne 0 ]] || fail "persistent: expected a failing exit, got 0"
assert_contains "${output}" "DOWNLOAD FAILED"
assert_not_contains "${output}" "NO REPORT"
assert_contains "${output}" "shard_1: PASSED"
failed_tests=$(jq --raw-output '.results[] | select(.status == "fail") | .test_file' "${run_dir}/workdir/report.json")
[[ "${failed_tests}" == "INFRASTRUCTURE FAILURE: could not download test results from EngFlow" ]] ||
    fail "persistent: expected the synthetic failing test, got '${failed_tests}'"
[[ "$(jq '.results | length' "${run_dir}/workdir/report.json")" == 2 ]] ||
    fail "persistent: expected shard 1's test and the synthetic one"

# Losing only a shard's log, with its report intact, doesn't fail the shard.
new_run log_only
run_fetch FAKE_CURL_FAIL=log2
[[ "${status}" -eq 0 ]] || fail "log only: exit ${status}: ${output}"
assert_not_contains "${output}" "DOWNLOAD FAILED"

# A shard whose archive downloaded without a report is NO REPORT, even if its log was lost.
new_run no_report
echo "UEsFBgAAAAAAAAAAAAAAAAAAAAAAAA==" | base64 -d >"${run_dir}/report.zip" # An empty zip.
run_fetch FAKE_CURL_FAIL=log2
assert_contains "${output}" "shard_2: NO REPORT"
assert_not_contains "${output}" "DOWNLOAD FAILED"

if [[ "${failures}" -ne 0 ]]; then
    echo "${failures} failure(s)" >&2
    exit 1
fi
echo "PASSED"
