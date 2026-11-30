#!/usr/bin/env bash

set -euo pipefail

script="${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen/functions/version_expansions_generate.sh"

# "latest" on master; docs/branching/README.md rewrites it on release branches.
latest=$(sed -n 's/^latest_suffix="\(.*\)"$/\1/p' "${script}")

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

# Runs the script against a checkout whose .bazelrc.target_mongo_version holds $1, with the remaining
# arguments as the Evergreen expansions in its environment, and prints the generated file.
generate() {
    local target_version="$1"
    shift
    local src_dir
    src_dir=$(mktemp -d)
    echo "common --define=MONGO_VERSION=${target_version}" >"${src_dir}/.bazelrc.target_mongo_version"
    env -i PATH="${PATH}" "$@" bash "${script}" "${src_dir}" >/dev/null
    cat "${src_dir}/version_expansions.yml"
}

assert_expansions() {
    local expected="$1"
    local actual="$2"
    local message="$3"

    if [[ "${expected}" != "${actual}" ]]; then
        fail "${message}: expected:"$'\n'"${expected}"$'\n'"got:"$'\n'"${actual}"
    fi
}

assert_expansions "is_release: 'false'
src_suffix: ${latest}
suffix: ${latest}
version: 9.1.0" "$(generate 9.1.0)" "mainline build"

assert_expansions "is_release: 'false'
src_suffix: ${latest}
suffix: ${latest}
version: 9.1.0-patch-abc123" "$(generate 9.1.0 is_patch=true version_id=abc123)" "patch build"

assert_expansions "is_release: 'false'
src_suffix: ${latest}
suffix: ${latest}
version: 9.1.0-sys-perf-patch-abc123" \
    "$(generate 9.1.0 project=sys-perf-8.0 is_patch=true version_id=abc123)" "sys-perf patch build"

assert_expansions "is_release: 'true'
src_suffix: r8.3.0-rc1
suffix: 8.3.0-rc1
version: 8.3.0-rc1" "$(generate 8.3.0-rc1 is_release=true)" "release build"

assert_expansions "is_release: 'true'
src_suffix: r9.0.0-alpha0-patch-abc123
suffix: 9.0.0-alpha0-patch-abc123
version: 9.0.0-alpha0-patch-abc123" \
    "$(generate 9.0.0-alpha0 is_release=true is_patch=true version_id=abc123)" \
    "explicit is_release survives a patch alpha version"

assert_expansions "is_release: 'false'
src_suffix: ${latest}
suffix: ${latest}
version: 8.0.28-splunk" \
    "$(generate 9.1.0 is_patch=true version_id=abc123 MONGO_VERSION_OVERRIDE=r8.0.28-splunk)" \
    "override replaces the computed version"

assert_expansions "is_release: 'false'
src_suffix: ${latest}
suffix: ${latest}
version: 100.0.0-9999" "$(generate 9.1.0 bv_future_git_tag=r100.0.0-9999)" "variant future git tag"

assert_expansions "is_release: 'false'
src_suffix: ${latest}
suffix: ${latest}
version: 101.0.0" \
    "$(generate 9.1.0 bv_future_git_tag=r100.0.0-9999 future_git_tag=r101.0.0)" \
    "patch future git tag takes precedence over the variant's"

if generate not-a-version >/dev/null 2>&1; then
    fail "an invalid version should fail"
fi

echo "PASS"
