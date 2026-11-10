DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" > /dev/null 2>&1 && pwd)"
. "$DIR/prelude.sh"

cd src
set -o errexit
activate_venv
export is_patch is_release push_bucket compiling_for_test

binary_args=()
case "${task_name:-}" in
package)
  invocation=.scons_provenance_build_invocation
  archive="mongodb-dist.${ext:-tgz}"
  ;;
archive_dist_test)
  invocation=.scons_provenance_build_invocation
  archive="mongodb-binaries.${ext:-tgz}"
  ;;
crypt_create_lib)
  invocation=.scons_crypt_build_invocation
  archive="mongo-crypt-dev.${ext:-tgz}"
  binary_args=(--binary-name mongo_crypt_v1.so)
  ;;
*)
  echo "Unsupported release provenance task: ${task_name:-<missing>}" >&2
  exit 1
  ;;
esac

# Non-release compiles have no captured command. Clear leftovers rather than upload them.
if [[ ! -f "$invocation" ]]; then
  rm -f release_binary_provenance.json
  if [[ "${task_name:-}" == "package" && -n "${push_bucket:-}" && "${compiling_for_test:-}" != "true" && ("${is_patch:-}" != "true" || "${is_release:-false}" != "false") ]]; then
    echo "Missing primary release package build invocation: $invocation" >&2
    exit 1
  fi
  exit 0
fi

# Run after notarization and other archive transformations, immediately before upload.
$python -m buildscripts.package_test_provenance create \
  --build-command-file "$invocation" --dist-archive "$archive" \
  "${binary_args[@]}" --output release_binary_provenance.json
