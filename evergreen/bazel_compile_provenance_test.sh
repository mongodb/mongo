#!/usr/bin/env bash

set -euo pipefail

workspace="${TEST_SRCDIR}/${TEST_WORKSPACE}"
test_root="$(mktemp -d "${TEST_TMPDIR}/compile-provenance-XXXXXX")"
mkdir -p "${test_root}/scripts"
cp "${workspace}/evergreen/bazel_compile.sh" "${test_root}/scripts/"
touch "${test_root}/scripts/prelude.sh"
cat >"${test_root}/scripts/bazel_evergreen_shutils.sh" <<'SH'
source "${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/bazel_evergreen_shutils.sh"
bazel_evergreen_shutils::activate_and_cd_src() { cd "$CAPTURE_TEST_DIR"; }
bazel_evergreen_shutils::export_ssl_paths_if_needed() { :; }
bazel_evergreen_shutils::bazel_get_binary_path() { echo /bin/true; }
bazel_evergreen_shutils::compute_local_arg() { :; }
bazel_evergreen_shutils::check_release_distro() { :; }
bazel_evergreen_shutils::ensure_server_and_print_pid() { :; }
bazel_evergreen_shutils::write_last_engflow_link() { :; }
bazel_evergreen_shutils::is_windows() { [[ "$CAPTURE_TEST_WINDOWS" == true ]]; }
bazel_evergreen_shutils::retry_bazel_cmd() {
    printf '%s\n' "$*" >>commands.txt
    if [[ "$(wc -l <commands.txt)" -eq 1 ]]; then
        printf '%s\n' "${MONGO_HERMETIC_CONTAINER_IMAGE:-}" >container-image-override.txt
        case "${CAPTURE_TEST_CONTAINER_BUILD:-}" in
        missing)
            # Build event telemetry alone is insufficient without a wrapper receipt.
            cat >build_events_full.json <<'BEP'
{"id":{"started":{}},"children":[{"optionsParsed":{}}],"started":{"uuid":"test"}}
{"id":{"optionsParsed":{}},"optionsParsed":{"explicitCmdLine":["--bes_keywords\u003dMONGO_BUILD_CONTAINERIZED\u003dtrue"]}}
BEP
            ;;
        ?*)
            [[ -f "${MONGO_LINUX_CONTAINER_BUILD_RECEIPT:-}" && ! -s "$MONGO_LINUX_CONTAINER_BUILD_RECEIPT" ]] || return 1
            printf '%s\n' "$CAPTURE_TEST_CONTAINER_BUILD" >"$MONGO_LINUX_CONTAINER_BUILD_RECEIPT"
            ;;
        esac
        return "$CAPTURE_TEST_BUILD_STATUS"
    fi
    if [[ "$CAPTURE_TEST_PROBE_STATUS" != 0 ]]; then
        return "$CAPTURE_TEST_PROBE_STATUS"
    fi
    mkdir -p bazel-bin/bazel/config
    printf '{"compiler_version":"19.1.7"}\n' >bazel-bin/bazel/config/toolchain_provenance.json
}
SH

run_compile() {
    local name="$1" target="$2" flags="$3" build_status="$4" probe_status="$5" windows="$6"
    mkdir -p "${test_root}/${name}"
    result=0
    CAPTURE_TEST_DIR="${test_root}/${name}" CAPTURE_TEST_WINDOWS="$windows" \
        CAPTURE_TEST_BUILD_STATUS="$build_status" CAPTURE_TEST_PROBE_STATUS="$probe_status" \
        targets="$target" bazel_args="$flags" task_name=archive_dist_test version=9.1.0 \
        project=mongodb-mongo-master is_patch="${CAPTURE_TEST_PATCH:-true}" is_release=false \
        PYTHONPATH="$workspace" \
        bash "${test_root}/scripts/bazel_compile.sh" >"${test_root}/${name}/log" 2>&1 || result=$?
}

read_commands() {
    commands=()
    while IFS= read -r command; do
        commands+=("$command")
    done <"$1"
}

# Report-only aspects and positive target filters omit the provenance output
# from a combined invocation. The second build must produce and copy it.
run_compile filtered //src/... '--config=symbol-checker --output_groups=report --build_tag_filters=mongo_binary --linkopt=-s' 0 0 false
[[ "$result" == 0 ]]
read_commands "${test_root}/filtered/commands.txt"
[[ "${#commands[@]}" == 2 ]]
[[ "${commands[0]}" != *toolchain_provenance* ]]
[[ "${commands[1]}" == *'--linkopt=-s'* ]]
[[ "${commands[1]}" == *'--aspects= --output_groups=default --build_tag_filters= //bazel/config:toolchain_provenance'* ]]
cmp "${test_root}/filtered/bazel-bin/bazel/config/toolchain_provenance.json" "${test_root}/filtered/.bazel_toolchain_provenance.json"

run_compile compiledb compiledb '' 0 0 false
[[ "$result" == 0 && "$(wc -l <"${test_root}/compiledb/commands.txt")" -eq 1 ]]
[[ ! -f "${test_root}/compiledb/.bazel_toolchain_provenance.json" ]]

run_compile resmoke_configs //buildscripts/resmokeconfig/... '--build_tag_filters=resmoke_config --repo_env=no_c++_toolchain=1' 0 0 false
[[ "$result" == 0 && "$(wc -l <"${test_root}/resmoke_configs/commands.txt")" -eq 1 ]]
[[ ! -f "${test_root}/resmoke_configs/.bazel_toolchain_provenance.json" ]]

run_compile windows archive-dist-stripped '' 0 0 true
[[ "$result" == 0 && "$(wc -l <"${test_root}/windows/commands.txt")" -eq 1 ]]

run_compile windows_no_symbols //src/... '--linkopt=-s --linkopt=-s --linkopt=-static' 0 0 true
[[ "$result" == 0 ]]
command="$(cat "${test_root}/windows_no_symbols/commands.txt")"
[[ "$command" != *' --linkopt=-s '* ]]
[[ "$command" == *' --debug_symbols=False '* ]]
[[ "$command" == *' --linkopt=-static '* ]]

run_compile build_failed archive-dist-stripped '' 7 0 false
[[ "$result" == 7 && "$(wc -l <"${test_root}/build_failed/commands.txt")" -eq 1 ]]

run_compile probe_failed archive-dist-stripped '' 0 9 false
[[ "$result" == 9 && ! -f "${test_root}/probe_failed/.bazel_toolchain_provenance.json" ]]
[[ "$(cat "${test_root}/probe_failed/log")" == *'Compiler/linker provenance capture failed with exit code 9.'* ]]

alternate_image='quay.io/mongodb/rbe@sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef'
CAPTURE_TEST_PATCH=false MONGO_HERMETIC_CONTAINER_IMAGE="$alternate_image" \
    run_compile release archive-dist-stripped '--config=public-release-local' 0 0 false
read_commands "${test_root}/release/commands.txt"
[[ "$result" == 0 && "${#commands[@]}" == 2 ]]
[[ "$(cat "${test_root}/release/container-image-override.txt")" == "$alternate_image" ]]
suffix='--remote_executor= --noremote_accept_cached --remote_upload_local_results=false --modify_execution_info=.*=+no-cache'
[[ "${commands[0]}" == *"$suffix" && "${commands[1]}" == *"$suffix" ]]
[[ "${commands[0]}" == *'--execution_log_compact_file='* ]]
[[ "${commands[1]}" != *'--execution_log_compact_file='* ]]

# A Windows release build uses the production safety flags and Linux execution
# platform. All targets share the primary invocation.
cross_flags='--config=windows-cross-x86_64 --extra_execution_platforms=//bazel/platforms:ubuntu24_amd64_windows_cross_exec'
pinned_image="$(
    PYTHONPATH="$workspace" "${python:-python3}" -c '
from bazel.wrapper_hook.hermetic_container.distro import load_remote_execution_containers

print(load_remote_execution_containers()["ubuntu24"]["container-url"].removeprefix("docker://"))
'
)"
mkdir -p "${test_root}/windows_cross/.tmp/windows-cross-sysroot"
CAPTURE_TEST_PATCH=false CAPTURE_TEST_CONTAINER_BUILD="$pinned_image" \
    windows_cross_flags="$cross_flags" MONGO_HERMETIC_CONTAINER_IMAGE="$alternate_image" \
    run_compile windows_cross 'archive-dist-test-stripped archive-dbtest' '--config=public-release-local' 0 0 false
read_commands "${test_root}/windows_cross/commands.txt"
[[ "$result" == 0 ]] || exit 1
[[ "${#commands[@]}" == 1 ]]
[[ "${commands[0]}" == *'--config=windows-cross-x86_64'* ]]
[[ "${commands[0]}" == *'archive-dist-test-stripped archive-dbtest '* ]]
[[ "${commands[0]}" == *" --remote_cache= --experimental_remote_downloader= --disk_cache= $suffix" ]] || exit 1
[[ "$(cat "${test_root}/windows_cross/.bazel_provenance_build_invocation")" == *" $suffix" ]] || exit 1

reject_cross_receipt() {
    local name="windows_cross_$1" receipt="$2"
    mkdir -p "${test_root}/${name}/.tmp/windows-cross-sysroot"
    CAPTURE_TEST_CONTAINER_BUILD="$receipt" windows_cross_flags="$cross_flags" \
        run_compile "$name" archive-dist-test-stripped '--config=public-release-local' 0 0 false
    [[ "$result" == 1 ]] || {
        echo "Expected build to reject receipt: $receipt" >&2
        exit 1
    }
    grep -Fxq 'Release cross-compilation did not use the pinned Linux build container.' "${test_root}/${name}/log"
}
reject_cross_receipt missing_receipt missing
reject_cross_receipt malformed_receipt 'unrelated output'
reject_cross_receipt wrong_digest "${pinned_image%@*}@${alternate_image##*@}"
[[ -z "$(cat "${test_root}/windows_cross/container-image-override.txt")" ]]

CAPTURE_TEST_CONTAINER_BUILD="macos-cross-toolchain $pinned_image" macos_linux_cross_arch=x86_64 \
    run_compile macos_cross archive-dist-debug '--remote_executor=grpcs://example.invalid' 0 0 false
[[ "$result" == 0 ]]
read_commands "${test_root}/macos_cross/commands.txt"
[[ "${#commands[@]}" == 2 ]]
[[ "${commands[0]}" == *'--config=macos-cross-x86_64 --config=local --//bazel/config:remote_link=False'* ]]
[[ "${commands[0]}" == *'--//bazel/config:compress_debug_compile=False'* ]]
[[ "${commands[0]}" == *" --remote_cache= --experimental_remote_downloader= --disk_cache= $suffix" ]]

CAPTURE_TEST_CONTAINER_BUILD="macos-cross-toolchain $pinned_image" macos_linux_cross_arch=arm64 \
    run_compile macos_cross_arm64 archive-dist-stripped '' 0 0 false
[[ "$result" == 0 ]]
read_commands "${test_root}/macos_cross_arm64/commands.txt"
[[ "${commands[0]}" == *'--config=macos-cross-arm64 --config=local'* ]]
[[ "${commands[0]}" == *" --remote_cache= --experimental_remote_downloader= --disk_cache= $suffix" ]]

macos_linux_cross_arch=unsupported run_compile invalid_macos_target archive-dist-debug '' 0 0 false
[[ "$result" == 1 ]]
grep -Fxq 'Unsupported macOS cross target: unsupported' "${test_root}/invalid_macos_target/log"

CAPTURE_TEST_CONTAINER_BUILD=missing macos_linux_cross_arch=x86_64 \
    run_compile macos_cross_missing_receipt archive-dist-debug '' 0 0 false
[[ "$result" == 1 ]]
grep -Fxq 'Release cross-compilation is missing the pinned macOS cross-toolchain container receipt.' "${test_root}/macos_cross_missing_receipt/log"

CAPTURE_TEST_CONTAINER_BUILD="$pinned_image" macos_linux_cross_arch=x86_64 \
    run_compile macos_cross_wrong_receipt_scope archive-dist-debug '' 0 0 false
[[ "$result" == 1 ]]

# The Evergreen setup command checks the handoff before the no-build path.
checker="${workspace}/evergreen/functions/task_group_artifacts_check.sh"
outputs=bazel-bin/dbtest.zip
(
    cd "${test_root}"
    REQUIRED_ARTIFACTS= bash "$checker" || exit 1
    mkdir -p src/bazel-bin
    export REQUIRED_ARTIFACTS="$outputs"
    export REQUIRE_NONEMPTY_ARTIFACTS=true
    if bash "$checker" >handoff.log; then
        echo "Expected a missing handoff to fail" >&2
        exit 1
    fi
    grep -Fq "$outputs" handoff.log || exit 1
    touch "src/$outputs"
    if bash "$checker" >handoff.log; then
        echo "Expected an empty archive to fail" >&2
        exit 1
    fi
    REQUIRE_NONEMPTY_ARTIFACTS=false bash "$checker" || exit 1
    echo archive >"src/$outputs"
    bash "$checker"
) || exit 1
prebuilt_bazel_outputs="$outputs" run_compile prebuilt archive-dbtest '' 0 0 false
[[ "$result" == 0 && ! -e "${test_root}/prebuilt/commands.txt" ]]
