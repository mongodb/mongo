# Generate the version expansions (version, suffix, src_suffix, is_release) into
# <src_dir>/version_expansions.yml, to be applied with expansions.update.
#
# Every consumer computes these locally from its own checkout, so this script runs before the
# venv exists: it must not source prelude.sh or use Python. Evergreen expansions are read from the
# environment, so invoke it with add_expansions_to_env: true.
#
# Usage: version_expansions_generate.sh [src_dir]  (default: src)

set -o errexit
set -o nounset
set -o pipefail

cd "${1:-src}"

# The future git tag multiversion variants build the current code as a future release. add_git_tag.sh
# also writes the tag into .bazelrc.target_mongo_version, but not every consumer runs it, so apply the
# tag here too, with the same precedence.
future_tag="${future_git_tag:-${bv_future_git_tag:-}}"
if [[ -n "${future_tag}" ]]; then
    target_mongo_version="${future_tag#r}"
else
    # Extract version from .bazelrc.target_mongo_version (e.g., "common --define=MONGO_VERSION=8.3.0-rc1003")
    target_mongo_version=$(awk -F'MONGO_VERSION=' '/MONGO_VERSION=/ { split($2, version, /[[:space:]]/); print version[1]; exit }' .bazelrc.target_mongo_version)
fi
if [[ -z "${target_mongo_version}" ]]; then
    echo "Unable to extract MONGO_VERSION from .bazelrc.target_mongo_version" >&2
    exit 1
fi
version="${target_mongo_version}"

# If the project is sys-perf (or related), add the string -sys-perf to the version
if [[ "${project:-}" == sys-perf* ]]; then
    version="${version}-sys-perf"
fi

# If this is a patch build, we add the patch version id to the version string so we know
# this build was a patch, and which evergreen task it came from
if [[ "${is_patch:-}" == "true" ]]; then
    version="${version}-patch-${version_id}"
fi

# Forcefully override the version for purposes of testing against a different version than the
# branch is targeting.
#
# This disables all remote caching, since we're bypassing the check above that would mark the
# build as a development build.
#
# Artifacts from runs with this enabled still should not be used for a final (non-rc) public release
# unless the associated `test_packages` task has completed successfully.
if [[ -n "${MONGO_VERSION_OVERRIDE:-}" ]]; then
    version="${MONGO_VERSION_OVERRIDE#r}"
fi

if [[ ! "${version}" =~ ^[0-9]+\.[0-9]+\.[0-9]+ ]]; then
    echo "Invalid MONGO_VERSION '${version}': expected it to start with X.Y.Z" >&2
    exit 1
fi

# When branching, docs/branching/README.md replaces this with the new branch's suffix.
latest_suffix="latest"

if [[ "${is_release:-}" == "true" ]]; then
    suffix="${version}"
    src_suffix="r${version}"
    is_release="true"
else
    suffix="${latest_suffix}"
    src_suffix="${latest_suffix}"
    is_release="false"
fi

cat >version_expansions.yml <<EOF
is_release: '${is_release}'
src_suffix: ${src_suffix}
suffix: ${suffix}
version: ${version}
EOF

echo "Generated version expansions:"
cat version_expansions.yml
