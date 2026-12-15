DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
. "$DIR/prelude.sh"

cd src

set -o errexit
set -o verbose

build_patch_id="${build_patch_id:-${reuse_compile_from}}"
if [ -n "${build_patch_id}" ]; then
    exit 0
fi

binary="$1"
output_file="$2"
if [[ -n "${windows_release_cross_flags:-}" && "$(uname -s)" == "Linux" ]]; then
    echo "The native Windows task records the version of the archived mongod.exe."
    exit 0
fi
# MongoInstallRule's declared output remains available below bazel-bin even when the host-side
# convenience symlink cannot be recreated after a persistent container action. Prefer that
# declared output for this metadata-only probe instead of failing the entire debug archive task.
# Explicit archive paths must fail if missing, rather than recording a different local build.
version_dir="$(mktemp -d "${TMPDIR:-/tmp}/mongodb-version.XXXXXX")"
trap 'rm -rf -- "$version_dir"' EXIT
stderr_file="$version_dir/stderr"
if [[ -n "${macos_release_archive_dir:-}" && "$binary" == "./bazel-bin/install/bin/mongod" ]]; then
    # This task runs on the target Mac after archive_dist_test notarizes the Linux build.
    archive_dir="$version_dir/extracted"
    mkdir "$archive_dir"
    tar -xzf "$macos_release_archive_dir/dist-test-stripped.tgz" -C "$archive_dir"
    binary="$archive_dir/dist-test/bin/mongod"
elif [[ "$binary" == "./bazel-bin/install/bin/mongod" && ! -e "$binary" ]]; then
    for fallback_binary in \
        "./bazel-bin/install-dist-test/bin/mongod" \
        "./bazel-bin/install-dist-test-debug/bin/mongod" \
        ./bazel-out/*/bin/install-dist-test/bin/mongod \
        ./bazel-out/*/bin/install-dist-test-debug/bin/mongod; do
        if [[ -e "$fallback_binary" ]]; then
            echo "INFO: $binary is unavailable; recording version from $fallback_binary" >&2
            binary="$fallback_binary"
            break
        fi
    done
fi

status=0
"$binary" --version >"$output_file" 2>"$stderr_file" || status=$?

if [[ "$status" -eq 0 ]]; then
    cat "$stderr_file" >&2
    exit 0
fi

# A cross-compiled mongod cannot execute on the build host: the shell reports
# "cannot execute binary file" (Exec format error) with status 126. The
# cross-compiled binary itself is fine; skip the record here rather than failing
# the archive task. Cross-compile variants publish the version info from a task
# that runs on the native target host instead (see record_mongodb_server_version
# in etc/evergreen_yml_components/tasks/compile_tasks_shared.yml).
if [[ "$status" -eq 126 ]] && grep -qi "cannot execute binary file\|Exec format error" "$stderr_file"; then
    echo "Skipping mongod --version: $binary was built for a different architecture." >&2
    if command -v file >/dev/null 2>&1; then
        file "$binary" >&2 || true
    fi
    exit 0
fi

echo "ERROR: MongoDB server version command failed with exit code $status: $binary --version" >&2
echo "Captured stdout:" >&2
cat "$output_file" >&2
echo "Captured stderr:" >&2
cat "$stderr_file" >&2

echo "Binary details for $binary:" >&2
if command -v file >/dev/null 2>&1; then
    file "$binary" >&2 || true
fi
if command -v ldd >/dev/null 2>&1; then
    ldd "$binary" >&2 || true
elif command -v otool >/dev/null 2>&1; then
    otool -L "$binary" >&2 || true
fi

exit "$status"
