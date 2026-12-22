# Usage:
#   bazel_compile [arguments]
#
# Required environment variables:
# * ${targets} - List of build targets
#
# Optional environment variable(s):
# * ${args} - List of additional Bazel arguments (e.g.: "--config=clang-tidy")

# Needed for evergreen scripts that use evergreen expansions and utility methods.
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
. "$DIR/prelude.sh"

set -o errexit
set -o verbose
set -o pipefail

. "$DIR/bazel_evergreen_shutils.sh"

bazel_evergreen_shutils::activate_and_cd_src
bazel_evergreen_shutils::export_ssl_paths_if_needed

# These tasks publish outputs checked by "check task group artifacts" in Evergreen.
if [[ "${prebuilt_bazel_outputs:-}" =~ [^[:space:]] ]]; then
    exit 0
fi

if [[ -n "${windows_cross_flags:-}" && ! -d .tmp/windows-cross-sysroot ]]; then
    echo "Missing pinned Windows cross sysroot; run publish_windows_cross_sysroot." >&2
    exit 1
fi

# Use the same pinned Linux runner for either macOS target.
case "${macos_linux_cross_arch:-}" in
"" | arm64 | x86_64) ;;
*)
    echo "Unsupported macOS cross target: ${macos_linux_cross_arch}" >&2
    exit 1
    ;;
esac

PINNED_CROSS_BUILD_IMAGE=""
EXPECTED_CROSS_BUILD_RECEIPT=""
if [[ -n "${windows_cross_flags:-}" || -n "${macos_linux_cross_arch:-}" ]]; then
    export MONGO_HERMETIC_CONTAINER_DISTRO=ubuntu24
    export MONGO_LINUX_CONTAINER_ACTIONS=1
    unset MONGO_HERMETIC_CONTAINER_IMAGE
    PINNED_CROSS_BUILD_IMAGE="$(
        "${python:-python3}" -c '
import sys

from bazel.wrapper_hook.hermetic_container.distro import load_remote_execution_containers

print(load_remote_execution_containers()[sys.argv[1]]["container-url"].removeprefix("docker://"))
' "$MONGO_HERMETIC_CONTAINER_DISTRO"
    )"
    if [[ ! "$PINNED_CROSS_BUILD_IMAGE" =~ ^[^[:space:]]+@sha256:[[:xdigit:]]{64}$ ]]; then
        echo "No digest-pinned Linux build container configured for $MONGO_HERMETIC_CONTAINER_DISTRO." >&2
        exit 1
    fi
    EXPECTED_CROSS_BUILD_RECEIPT="$PINNED_CROSS_BUILD_IMAGE"
    if [[ -n "${macos_linux_cross_arch:-}" ]]; then
        EXPECTED_CROSS_BUILD_RECEIPT="macos-cross-toolchain $PINNED_CROSS_BUILD_IMAGE"
    fi
    # Only the wrapper can confirm the container policy. Build event keywords
    # are telemetry and can also be supplied with the build flags.
    MONGO_LINUX_CONTAINER_BUILD_RECEIPT="$(mktemp)"
    export MONGO_LINUX_CONTAINER_BUILD_RECEIPT
    trap 'rm -f -- "$MONGO_LINUX_CONTAINER_BUILD_RECEIPT"' EXIT
fi

# Builds that must link against a system OpenSSL installed outside the toolchain (for
# example custom builds) can set the mongo_openssl_root expansion to the installation
# prefix; the toolchain repository rules then prepend its include/lib directories to the
# toolchain's search paths. This must be exported because repository rules read the
# environment of the Bazel server process.
if [[ -n "${mongo_openssl_root:-}" ]]; then
    export MONGO_OPENSSL_ROOT="${mongo_openssl_root}"
fi

# These files are generated only for tasks that consume a provenance invocation. Remove any
# leftover copies before deciding whether this compile should create one.
rm -f .bazel_provenance_build_invocation .bazel_crypt_build_invocation \
    .bazel_provenance_build_invocation.distro_id .bazel_crypt_build_invocation.distro_id \
    .bazel_provenance_build_invocation.producer .bazel_crypt_build_invocation.producer \
    .bazel_toolchain_provenance.json

# if build_patch_id is passed, try to download binaries from specified
# evergreen patch.
build_patch_id="${build_patch_id:-${reuse_compile_from}}"
if [[ -n "${build_patch_id}" && ("${is_patch:-}" != "true" || "${is_release:-false}" != "false") ]]; then
    case "${task_name:-}" in
    archive_dist_test | archive_dist_test_debug | archive_dist_test_future_git_tag_multiversion)
        # These producers need their own build invocation and provenance on the waterfall and
        # explicit release patches. Downloading another version's binaries bypasses that build.
        echo "Building ${task_name} instead of reusing ${build_patch_id} to preserve producer provenance"
        build_patch_id=""
        ;;
    esac
fi
if [[ -n "${build_patch_id}" && -z "$PINNED_CROSS_BUILD_IMAGE" ]]; then
    echo "build_patch_id detected, trying to skip task"

    # On windows we change the extension to zip
    if [[ -z "${ext:-}" ]]; then ext="tgz"; fi
    extra_db_contrib_args=""

    # get the platform of the dist archive. This is needed if
    # db-contrib-tool cannot autodetect the platform of the ec2 instance.
    regex='MONGO_DISTMOD=([a-z0-9]*)'
    if [[ ${bazel_compile_flags:-} =~ ${regex} ]]; then
        extra_db_contrib_args="${extra_db_contrib_args} --platform=${BASH_REMATCH[1]}"
    fi

    download_dir="./tmp_db_contrib_tool_download_dir"
    rm -rf "${download_dir}"

    invocation=""
    if [[ "${task_name:-}" == "archive_dist_test" ]]; then
        file_name="dist-test-stripped.${ext}"
        invocation="db-contrib-tool setup-repro-env ${build_patch_id} --variant=${compile_variant} --extractDownloads=False --binariesName=${file_name} --installDir=${download_dir} ${extra_db_contrib_args}"
    fi
    if [[ "${task_name:-}" == "archive_dist_test_debug" ]]; then
        file_name="dist-test-debug.${ext}"
        invocation="db-contrib-tool setup-repro-env ${build_patch_id} --variant=${compile_variant} --extractDownloads=False --debugsymbolsName=${file_name} --installDir=${download_dir} --skipBinaries --downloadSymbols ${extra_db_contrib_args}"
    fi

    if [[ -n "${invocation}" ]]; then
        setup_db_contrib_tool
        echo "db-contrib-tool invocation: ${invocation}"
        if ! eval ${invocation}; then
            echo "Could not retrieve files with db-contrib-tool"
            exit 1
        fi
        file_location=$(find "${download_dir}" -name "${file_name}")
        echo "Downloaded: ${file_location}"
        mkdir -p bazel-bin
        mv "${file_location}" "bazel-bin/${file_name}"
        echo "Moved ${file_name} to the correct location"
        echo "Skipping ${task_name} compile"
        exit 0
    fi

    echo "Could not skip ${task_name} compile, compiling as normal"
fi

# --build-mongot is a compile flag used by the evergreen build variants that run end-to-end search
# suites, as it downloads the necessary mongot binary.
if [[ "${build_mongot:-}" == "true" ]]; then
    setup_db_contrib_tool
    use_db_contrib_tool_mongot
    bazel_args="${bazel_args:-} --include_mongot=True"
fi

# This is hacky way to pass off build time from archive_dist_test to archive_dist_test_debug
# We create stripped binaries in archive_dist_test to avoid link time due to debug symbols
# We then create the symbols normally in archive_dist_test_debug. We have to force the
# build-id for debugging as they will be different when -Wl,-S is passed in.
# The relinked binaries should still be hash identical when stripped with strip
if [[ "${skip_debug_link:-}" == "true" ]]; then
    export compile_variant="${compile_variant}"
    export version_id="${version_id}"
    if [[ "${task_name:-}" == "archive_dist_test" ]]; then
        task_compile_flags="${task_compile_flags:-} --simple_build_id=True --features=strip_debug --separate_debug=False"
        if [[ "${remote_link:-}" == "true" ]]; then
            ARCH=$(uname -m)
            # Remote linking is currently only supported on arm
            if [[ "$ARCH" == "arm64" || "$ARCH" == "aarch64" ]]; then
                task_compile_flags="${task_compile_flags} --remote_download_outputs=toplevel --config=remote_link"
            fi
        fi
    fi
    if [[ "${task_name:-}" == "archive_dist_test_debug" ]]; then
        task_compile_flags="${task_compile_flags:-} --simple_build_id=True"
    fi
fi

# Use `eval` to force evaluation of the environment variables in the echo statement:
eval echo "Execution environment: Targets: ${targets}"

BAZEL_BINARY="$(bazel_evergreen_shutils::bazel_get_binary_path)"

# Compose LOCAL_ARG and release flags
LOCAL_ARG="$(bazel_evergreen_shutils::compute_local_arg build)"

# If we are doing a patch build or we are building a non-push
# build on the waterfall, then we don't need the --release
# flag. Otherwise, this is potentially a build that "leaves
# the building", so we do want that flag.
LOCAL_ARG="$(bazel_evergreen_shutils::maybe_release_flag "$LOCAL_ARG")"

MONGO_VERSION_ARG="--define=MONGO_VERSION=${version}"
if [[ -n "${no_mongo_version}" ]]; then
    MONGO_VERSION_ARG=""
fi

# Build flags line
BEP_FULL="build_events_full.json"
BEP_OUT="build_events.json"
BASE_FLAGS="--verbose_failures ${LOCAL_ARG} ${MONGO_VERSION_ARG} ${bazel_args:-}"
BASE_FLAGS+=" ${bazel_compile_flags:-} ${task_compile_flags:-} ${patch_compile_flags:-}"
if [[ -n "$PINNED_CROSS_BUILD_IMAGE" ]]; then
    # Do not upload stale build events if this build fails before producing them.
    rm -f "$BEP_FULL" "$BEP_OUT"
fi
if [[ -n "${windows_cross_flags:-}" ]]; then
    # The selected platform sets Clang for Linux tools without changing the
    # clang-cl configuration of the Windows target binaries.
    BASE_FLAGS+=" ${windows_cross_flags} --repo_env=MONGO_WINDOWS_CROSS_SYSROOT_PATH=$(pwd)/.tmp/windows-cross-sysroot"
fi
if [[ -n "${macos_linux_cross_arch:-}" ]]; then
    BASE_FLAGS+=" --config=macos-cross-${macos_linux_cross_arch} --config=local --//bazel/config:remote_link=False --//bazel/config:compress_debug_compile=False"
fi
if bazel_evergreen_shutils::is_windows; then
    # compile_all_but_not_unittests requests GNU's -s to skip unused executable symbols.
    # COFF linkers do not accept it. Use the build setting so both compilation and
    # PDB output declarations agree that these Windows artifacts have no debug symbols.
    BASE_FLAGS=" ${BASE_FLAGS} "
    while [[ "${BASE_FLAGS}" == *" --linkopt=-s "* ]]; do
        BASE_FLAGS="${BASE_FLAGS/ --linkopt=-s / --debug_symbols=False }"
    done
fi
GDB_INDEX_FLAGS=""
if bazel_evergreen_shutils::should_disable_gdb_index "${task_name:-}"; then
    # Append this after all task and patch flags so CI configuration cannot
    # accidentally re-enable the expensive index generation action.
    GDB_INDEX_FLAGS=" --//bazel/config:gdb_index=False"
    echo "Disabling GDB index for CI task ${task_name}"
fi
RELEASE_EXECUTION_LOG_FLAGS=""
RELEASE_LOCAL_SAFETY_FLAGS=""
# Release provenance validates this exact suffix.
RELEASE_LOCAL_SAFETY_SUFFIX="--remote_executor= --noremote_accept_cached"
RELEASE_LOCAL_SAFETY_SUFFIX+=" --remote_upload_local_results=false --modify_execution_info=.*=+no-cache"
SHOULD_ENFORCE_RELEASE_LOCAL_BUILD=false
# Nightly patches may use RBE even when exercising release settings. Published release
# builds and explicit release patches in other projects still require local execution.
if [[ "${is_patch:-}" != "true" ||
    ("${is_release:-false}" != "false" && "${project:-}" != "mongodb-mongo-master-nightly") ]]; then
    SHOULD_ENFORCE_RELEASE_LOCAL_BUILD=true
fi
echo "Release-local build enforcement: ${SHOULD_ENFORCE_RELEASE_LOCAL_BUILD} (is_patch=${is_patch:-}, is_release=${is_release:-false})"
if [[ "${SHOULD_ENFORCE_RELEASE_LOCAL_BUILD}" == "true" ]]; then
    if [[ " ${BASE_FLAGS} " == *" --config=public-release "* ||
        " ${BASE_FLAGS} " == *" --config public-release "* ||
        " ${BASE_FLAGS} " == *" --config=public-release-local "* ||
        " ${BASE_FLAGS} " == *" --config public-release-local "* ]]; then
        if [[ "${task_name:-}" == "package" || "${task_name:-}" == "crypt_create_lib" ]]; then
            RELEASE_EXECUTION_LOG_FLAGS="--execution_log_compact_file=release_execution_log.binpb.zst"
        elif [[ "${task_name:-}" == "archive_dist_test" || "${task_name:-}" == "archive_dist_test_future_git_tag_multiversion" ]]; then
            RELEASE_EXECUTION_LOG_FLAGS="--execution_log_compact_file=.bazel_release_execution_log.binpb.zst"
        fi
        RELEASE_LOCAL_SAFETY_FLAGS="$RELEASE_LOCAL_SAFETY_SUFFIX"
    fi
fi

if [[ -n "$PINNED_CROSS_BUILD_IMAGE" ]]; then
    # Keep the producing task's log with the artifacts that macOS will sign.
    case "${task_name:-}" in
    build_macos_release_archives)
        RELEASE_EXECUTION_LOG_FLAGS="--execution_log_compact_file=.bazel_release_execution_log.binpb.zst"
        ;;
    build_macos_release_crypt)
        RELEASE_EXECUTION_LOG_FLAGS="--execution_log_compact_file=release_execution_log.binpb.zst"
        ;;
    esac
    # Local release policy also applies to patch validation on this build path.
    RELEASE_LOCAL_SAFETY_FLAGS="--remote_cache= --experimental_remote_downloader= --disk_cache= $RELEASE_LOCAL_SAFETY_SUFFIX"
fi

ALL_FLAGS="${BASE_FLAGS}${GDB_INDEX_FLAGS}"
ALL_FLAGS+=" --build_event_json_file=${BEP_FULL}"
ALL_FLAGS+=" ${RELEASE_EXECUTION_LOG_FLAGS}"
echo "${ALL_FLAGS}" >.bazel_build_flags

# Save the entire bazel build invocation to attach to the task for re-running locally
BUILD_INVOCATION="bazel build ${ALL_FLAGS} ${targets} ${RELEASE_LOCAL_SAFETY_FLAGS}"
bazel_evergreen_shutils::check_release_distro build ${ALL_FLAGS} ${targets} ${RELEASE_LOCAL_SAFETY_FLAGS}
export distro_id
echo "${BUILD_INVOCATION}" >.bazel_build_invocation

PROVENANCE_BUILD_INVOCATION_FILE="$(
    bazel_evergreen_shutils::get_provenance_build_invocation_file "${task_name:-}" "${project:-}"
)"
if [[ -n "${PROVENANCE_BUILD_INVOCATION_FILE}" ]]; then
    echo "${BUILD_INVOCATION}" >"${PROVENANCE_BUILD_INVOCATION_FILE}"
    printf '%s\n' "${distro_id:-}" >"${PROVENANCE_BUILD_INVOCATION_FILE}.distro_id"
fi

# Reject unsafe distro assignments before starting Bazel, even for its info call.
bazel_evergreen_shutils::ensure_server_and_print_pid "$BAZEL_BINARY"

set +o errexit

# A full BEP can be left behind by a task that was killed before it got to remove it. A task group
# reuses its working directory, so drop it: only this build's invocation may be priced below.
rm -f "${BEP_FULL}"

export RETRY_ON_FAIL=1
bazel_evergreen_shutils::retry_bazel_cmd 3 "$BAZEL_BINARY" \
    build ${ALL_FLAGS} ${targets} ${RELEASE_LOCAL_SAFETY_FLAGS}
RET=$?

bazel_evergreen_shutils::write_last_engflow_link

# Extract just the optionsParsed event from the full BEP JSON.
# This keeps the uploaded compile BEP artifact small while preserving existing BEP consumers.
# A failed invocation with no BEP can still have transferred bytes.
bazel_evergreen_shutils::report_remote_execution_cost "${BEP_FULL}"
if [[ -f "${BEP_FULL}" ]]; then
    grep '"optionsParsed"' "${BEP_FULL}" >"${BEP_OUT}" || true
    rm -f "${BEP_FULL}"
fi

set -o errexit

if [[ "$RET" == "0" && -n "$EXPECTED_CROSS_BUILD_RECEIPT" ]] &&
    [[ ! -s "$MONGO_LINUX_CONTAINER_BUILD_RECEIPT" ||
        "$(<"$MONGO_LINUX_CONTAINER_BUILD_RECEIPT")" != "$EXPECTED_CROSS_BUILD_RECEIPT" ]]; then
    if [[ -n "${macos_linux_cross_arch:-}" ]]; then
        echo "Release cross-compilation is missing the pinned macOS cross-toolchain container receipt." >&2
    else
        echo "Release cross-compilation did not use the pinned Linux build container." >&2
    fi
    exit 1
fi

# Match the shell expansion performed by retry_bazel_cmd for configured CI flags.
if [[ "$RET" == "0" ]] && eval "bazel_evergreen_shutils::should_capture_toolchain_provenance ${targets} ${BASE_FLAGS}"; then
    # Materialize provenance even when the primary build selects only aspect
    # reports or filtered targets. Preserve compiler/linker settings and the
    # release-local safety suffix, without rewriting the primary target scope.
    bazel_evergreen_shutils::retry_bazel_cmd 3 "$BAZEL_BINARY" \
        build ${BASE_FLAGS}${GDB_INDEX_FLAGS} \
        --aspects= --output_groups=default --build_tag_filters= \
        //bazel/config:toolchain_provenance ${RELEASE_LOCAL_SAFETY_FLAGS} || {
        capture_status=$?
        bazel_evergreen_shutils::report_remote_execution_cost
        echo "Compiler/linker provenance capture failed with exit code ${capture_status}." >&2
        exit "$capture_status"
    }
    bazel_evergreen_shutils::report_remote_execution_cost
    cp bazel-bin/bazel/config/toolchain_provenance.json .bazel_toolchain_provenance.json
fi

if [[ "$RET" -eq 124 ]]; then
    echo "Bazel build timed out after ${build_timeout_seconds:-<unspecified>} seconds."
elif [[ "$RET" != "0" ]]; then
    echo "Bazel build failed after retries."
fi

: "${RET:=1}"
exit "${RET}"
