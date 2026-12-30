#!/usr/bin/env bash
# Uploads test results to Trunk Flaky Tests. Never fails the calling task.
#
# Input (at least one; both may be given):
#   TRUNK_REPORT_FILE    Evergreen report.json, converted to JUnit XML with
#                        buildscripts/evergreen_report_to_trunk_junit.py first
#   TRUNK_JUNIT_PATHS    Comma-separated glob patterns of JUnit XML files
#
# Environment:
#   DISABLE_TRUNK_TEST_ANALYSIS  Set to "true" to skip the upload (opt-out)
#   TRUNK_API_V2_TOKEN   Trunk API token (skips if empty)
#   TRUNK_ORG_URL_SLUG   Trunk organization URL slug
#   TRUNK_TEST_COLLECTION_ID  Trunk test collection id
#   TRUNK_DISPLAY_TASK_NAME, TRUNK_TASK_NAME
#                        Suite name for TRUNK_REPORT_FILE (part of the Trunk test id): the display
#                        task name if set, else the task name
#   TRUNK_CONVERTER      Path to evergreen_report_to_trunk_junit.py
#   JOB_NAME, JOB_URL    Evergreen job name and Spruce task URL shown in Trunk
#   TRUNK_CLI_DIR        Directory to cache the Trunk CLI in across calls, e.g. for each target a
#                        resmoke_tests runner uploads on its virtual result tasks' behalf, or across
#                        tasks with cache.restore and cache.save. A cached CLI is checked against the
#                        same checksum as a download. Without it, each call downloads the CLI.
#   TRUNK_REPO_URL, TRUNK_REPO_HEAD_AUTHOR_NAME, TRUNK_PR_NUMBER
#                        Git metadata for tasks without a git checkout (the CLI reads these itself;
#                        see `trunk-analytics-cli upload --help`). An empty PR number is ignored.

set -u

# Resolved before main changes directory.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
readonly SCRIPT_DIR

readonly TRUNK_CLI_VERSION="1.0.2"
readonly TRUNK_RELEASES_URL="https://trunk.io/releases/analytics-cli/prod"

cli_sha256_for_platform() {
    case "$1" in
    x86_64-unknown-linux) echo "792a3b21f498b9c502a44f6f76e56ee1c98083166f7de46cf0d630e3e1a4009a" ;;
    aarch64-unknown-linux) echo "419705a4bb395d365a597e6dd20589ed1c24b237472945e1d4f1697cafef5ee5" ;;
    x86_64-apple-darwin) echo "a7e693e833488756c42e745453e9426818d279b8b2862d82a87a2c162284f56f" ;;
    aarch64-apple-darwin) echo "9a25b72fa5bbadb8b9ad988978c2adaa976fb8484de0e899900d450d4efa5f2a" ;;
    *) return 1 ;;
    esac
}

detect_platform() {
    local -r arch="$(uname -m)"
    case "$(uname -s)" in
    Linux) echo "${arch}-unknown-linux" ;;
    Darwin) echo "${arch}-apple-darwin" ;;
    *) return 1 ;;
    esac
}

verify_cli() {
    local -r platform="$1"
    local -r tarball="$2"
    local expected_sha256 actual_sha256
    expected_sha256="$(cli_sha256_for_platform "$platform")" || return 1
    actual_sha256="$(openssl dgst -sha256 "$tarball" | awk '{print $NF}')"
    if [ "$actual_sha256" != "$expected_sha256" ]; then
        echo "Trunk CLI checksum mismatch for ${platform}: expected ${expected_sha256}, got ${actual_sha256}" >&2
        return 1
    fi
}

download_cli() {
    local -r platform="$1"
    local -r tarball="$2"
    curl --silent --show-error --fail --location --retry 3 --connect-timeout 10 --max-time 60 \
        --output "$tarball" \
        "${TRUNK_RELEASES_URL}/${TRUNK_CLI_VERSION}/trunk-analytics-cli-${platform}.tar.gz" || return 1
    verify_cli "$platform" "$tarball"
}

suite_name() {
    local name="${TRUNK_TASK_NAME:-}"
    if [ -z "${TRUNK_DISPLAY_TASK_NAME:-}" ]; then
        echo "$name"
        return
    fi
    [ -n "${build_variant:-}" ] && name="${name%_"${build_variant}"}"
    if [[ "$name" =~ ^(.+)_([0-9]+|misc)$ ]]; then
        name="${BASH_REMATCH[1]}"
    fi
    echo "$name"
}

convert_report() {
    local -r junit_dir="$1"
    if [ ! -s "$TRUNK_REPORT_FILE" ]; then
        echo "No report at '$TRUNK_REPORT_FILE'; nothing to convert"
        return 0
    fi
    if grep -q '"no_tests_ran_placeholder"' "$TRUNK_REPORT_FILE"; then
        echo "Report only holds the placeholder result; nothing to convert"
        return 0
    fi
    local -r suite="$(suite_name)"
    if [ -z "$suite" ]; then
        echo "No task name known for '$TRUNK_REPORT_FILE'; skipping" >&2
        return 1
    fi
    python3 "${TRUNK_CONVERTER:-${SCRIPT_DIR}/../buildscripts/evergreen_report_to_trunk_junit.py}" "$TRUNK_REPORT_FILE" \
        --suite "$suite" \
        >"${junit_dir}/report.xml" || return 1
    if [ -n "${TRUNK_JUNIT_PATHS:-}" ]; then
        TRUNK_JUNIT_PATHS="${TRUNK_JUNIT_PATHS},${junit_dir}/report.xml"
    else
        TRUNK_JUNIT_PATHS="${junit_dir}/report.xml"
    fi
}

# Stores a verified tarball in TRUNK_CLI_DIR. The directory is made only here, so a cache.save of
# it after a failed download finds nothing to save rather than caching an empty directory.
cache_cli() {
    local -r tarball="$1"
    local -r cached="$2"
    # Copied next to the cache and moved into place, for concurrent callers.
    if ! { mkdir -p "$TRUNK_CLI_DIR" && cp "$tarball" "${cached}.$$" && mv -f "${cached}.$$" "$cached"; }; then
        rm -f "${cached}.$$"
        echo "Could not cache the Trunk CLI in '${TRUNK_CLI_DIR}'; continuing" >&2
    fi
}

# Prints the path of the Trunk CLI, extracted into work_dir from a tarball downloaded or cached in
# TRUNK_CLI_DIR.
prepare_cli() {
    local -r platform="$1"
    local -r work_dir="$2"
    local tarball="${work_dir}/trunk-analytics-cli.tar.gz"
    if [ -n "${TRUNK_CLI_DIR:-}" ]; then
        # Named by version, so a cache restored from before a version bump is not used.
        local -r cached="${TRUNK_CLI_DIR}/trunk-analytics-cli-${TRUNK_CLI_VERSION}-${platform}.tar.gz"
        if [ -f "$cached" ] && verify_cli "$platform" "$cached"; then
            tarball="$cached"
        else
            download_cli "$platform" "$tarball" || return 1
            cache_cli "$tarball" "$cached"
        fi
    else
        download_cli "$platform" "$tarball" || return 1
    fi
    tar -xz -C "$work_dir" -f "$tarball" || return 1
    echo "${work_dir}/trunk-analytics-cli"
}

upload() {
    local -r work_dir="$1"
    local platform cli
    local -a variant_args=()
    [ -n "${TRUNK_JUNIT_PATHS:-}" ] || return 0
    platform="$(detect_platform)" || return 1
    if ! cli="$(prepare_cli "$platform" "$work_dir")"; then
        echo "Could not download or verify the Trunk CLI; skipping upload" >&2
        return 0
    fi
    [ -n "${build_variant:-}" ] && variant_args=(--variant "$build_variant")
    local status=0
    TRUNK_API_TOKEN="$TRUNK_API_V2_TOKEN" "$cli" upload \
        --junit-paths "$TRUNK_JUNIT_PATHS" \
        --org-url-slug "$TRUNK_ORG_URL_SLUG" \
        --test-collection-id "$TRUNK_TEST_COLLECTION_ID" \
        --allow-empty-test-results \
        ${variant_args[@]+"${variant_args[@]}"} || status=$?
    if [ "$status" -ne 0 ]; then
        # The CLI also exits non-zero when a test failed that is not quarantined in Trunk. That
        # must not change the task result, so the CLI's own output above is the only detail.
        echo "Trunk CLI exited with status ${status} (expected when a test failed that is not quarantined in Trunk, otherwise see the output above); continuing" >&2
    fi
    return 0
}

export_repo_info() {
    if [ "${is_patch:-}" = "true" ]; then
        # Evergreen does not expose an accurate commit SHA for patches: they may have uncommitted
        # changes, and for merge queue patches both revision and the SHA in github_head_branch are
        # the merge group's base, not its head. Instead, report a fake SHA based on the Evergreen
        # version ID, which is unique per patch.
        if [ "${is_commit_queue:-}" = "true" ]; then
            # Evergreen always sets github_head_branch for merge queue patches, e.g.
            # gh-readonly-queue/master/pr-123-<base sha>.
            export TRUNK_REPO_HEAD_BRANCH="$github_head_branch"
            export TRUNK_REPO_HEAD_SHA="$(printf '%s' "$version_id" | sha1sum | awk '{print $1}')"
        elif [ -n "${github_commit:-}" ] && [ -n "${github_pr_head_branch:-}" ]; then
            export TRUNK_REPO_HEAD_SHA="$github_commit"
            export TRUNK_REPO_HEAD_BRANCH="$github_pr_head_branch"
        else
            export TRUNK_REPO_HEAD_SHA="$(printf '%s' "$version_id" | sha1sum | awk '{print $1}')"
            export TRUNK_REPO_HEAD_BRANCH="evergreen-patch/${version_id}"
        fi
    else
        export TRUNK_REPO_HEAD_SHA="${revision:-}"
        export TRUNK_REPO_HEAD_BRANCH="${branch_name:-}"
    fi

    if [ -n "${TRUNK_REPO_URL:-}" ] && [ -n "${TRUNK_REPO_HEAD_SHA:-}" ] &&
        [ -n "${TRUNK_REPO_HEAD_BRANCH:-}" ] && [ -n "${TRUNK_REPO_HEAD_AUTHOR_NAME:-}" ]; then
        export TRUNK_USE_UNCLONED_REPO=true
    fi

    # Unset TRUNK_PR_NUMBER if empty. trunk-analytics-cli tries to parse an empty value and aborts.
    [ -n "${TRUNK_PR_NUMBER:-}" ] || unset TRUNK_PR_NUMBER
}

main() {
    if [ "${DISABLE_TRUNK_TEST_ANALYSIS:-}" = "true" ]; then
        echo "DISABLE_TRUNK_TEST_ANALYSIS is set; skipping Trunk upload"
        return 0
    fi
    if [ -n "${workdir:-}" ]; then
        cd "$workdir" || {
            echo "Cannot cd to '$workdir'; skipping Trunk upload" >&2
            return 0
        }
    fi
    local platform
    platform="$(detect_platform || echo "$(uname -s)-$(uname -m)")"
    if ! cli_sha256_for_platform "$platform" >/dev/null; then
        echo "Trunk CLI is not available for ${platform}; skipping"
        return 0
    fi
    export_repo_info
    if [ -z "${TRUNK_API_V2_TOKEN:-}" ] || [ -z "${TRUNK_ORG_URL_SLUG:-}" ] ||
        [ -z "${TRUNK_TEST_COLLECTION_ID:-}" ]; then
        echo "Trunk token, org slug or collection id are not configured; skipping"
        return 0
    fi
    if [ -z "${TRUNK_REPORT_FILE:-}" ] && [ -z "${TRUNK_JUNIT_PATHS:-}" ]; then
        echo "No report or JUnit paths given; skipping"
        return 0
    fi
    local work_dir
    work_dir="$(mktemp -d)"
    if [ -n "${TRUNK_REPORT_FILE:-}" ]; then
        convert_report "$work_dir" || echo "Converting the report for Trunk failed; continuing" >&2
    fi
    upload "$work_dir" || echo "Trunk upload could not run on this host; continuing" >&2
    rm -rf "$work_dir"
    return 0
}

main "$@"
