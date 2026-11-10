DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" > /dev/null 2>&1 && pwd)"
. "$DIR/prelude.sh"

cd src

set -o errexit
set -o verbose

# Builds that must link against an OpenSSL installed outside the toolchain (for
# example custom builds) can set the mongo_openssl_root expansion to the installation
# prefix; SConstruct then prepends its include/lib directories to the search paths.
if [[ -n "${mongo_openssl_root:-}" ]]; then
  export MONGO_OPENSSL_ROOT="${mongo_openssl_root}"
fi

rm -rf ${install_directory}

# By default, limit link jobs to one quarter of our overall -j
# concurrency unless locally overridden. We do this because in
# static link environments, the memory consumption of each
# link job is so high that without constraining the number of
# links we are likely to OOM or thrash the machine. Dynamic
# builds, where htis is not a concern, override this value.
echo "Changing SCons to run with --jlink=${num_scons_link_jobs_available}"
extra_args="$extra_args --jlink=${num_scons_link_jobs_available} --separate-debug=${separate_debug}"

echo "Changing SCons to run with UNITTESTS_COMPILE_CONCURRENCY=${num_scons_unit_cc_jobs_available}"
extra_args="$extra_args UNITTESTS_COMPILE_CONCURRENCY=${num_scons_unit_cc_jobs_available}"

if [ "${scons_cache_scope}" = "shared" ]; then
  extra_args="$extra_args --cache-debug=scons_cache.log"
fi

# Conditionally enable scons time debugging
if [ "${show_scons_timings}" = "true" ]; then
  extra_args="$extra_args --debug=time,memory,count"
fi

# Build packages where the upload tasks expect them
if [ -n "${git_project_directory}" ]; then
  extra_args="$extra_args PKGDIR='${git_project_directory}'"
else
  extra_args="$extra_args PKGDIR='${workdir}/src'"
fi

# If we are doing a patch build or we are building a non-push
# build on the waterfall, then we don't need the --release
# flag. Otherwise, this is potentially a build that "leaves
# the building", so we do want that flag. The non --release
# case should auto enale the faster decider when
# applicable. Furthermore, for the non --release cases we can
# accelerate the build slightly for situations where we invoke
# SCons multiple times on the same machine by allowing SCons
# to assume that implicit dependencies are cacheable across
# runs.
RELEASE_LOCAL_BUILD=false
if [[ -n "${push_bucket:-}" && ("${is_patch:-}" != "true" || "${is_release:-false}" != "false") ]]; then
  # Test-only compiles in a release task group can also supply objects to packaging.
  RELEASE_LOCAL_BUILD=true
fi
if [[ "$RELEASE_LOCAL_BUILD" != "true" || "${compiling_for_test:-}" == "true" ]]; then
  extra_args="$extra_args --implicit-cache --build-fast-and-loose=on"
else
  extra_args="$extra_args --release"
fi

extra_args="$extra_args SPLIT_DWARF=0 GDB_INDEX=0 ENABLE_OOM_RETRY=1"

if [ "${generating_for_ninja}" = "true" ] && [ "Windows_NT" = "$OS" ]; then
  vcvars="$(vswhere -latest -property installationPath | tr '\\' '/' | dos2unix.exe)/VC/Auxiliary/Build/"
  export PATH="$(echo "$(cd "$vcvars" && cmd /C "vcvarsall.bat amd64 && C:/cygwin/bin/bash -c 'echo \$PATH'")" | tail -n +6)":$PATH
fi
activate_venv

# A later compile in the same task must not overwrite the primary release invocation.
# Clear its previous artifacts when beginning the primary archive build.
PROVENANCE_BUILD_INVOCATION_FILE=""
PROVENANCE_BINARY_ARCHIVE=""
PROVENANCE_BINARY_ARGS=()
case "${task_name:-}:${targets:-}" in
package:*archive-dist*)
  PROVENANCE_BUILD_INVOCATION_FILE=".scons_provenance_build_invocation"
  PROVENANCE_BINARY_ARCHIVE="mongodb-dist.${ext:-tgz}"
  ;;
archive_dist_test:*archive-dist-test*)
  PROVENANCE_BUILD_INVOCATION_FILE=".scons_provenance_build_invocation"
  PROVENANCE_BINARY_ARCHIVE="mongodb-binaries.${ext:-tgz}"
  ;;
crypt_create_lib:*archive-mongo-crypt-dev*)
  PROVENANCE_BUILD_INVOCATION_FILE=".scons_crypt_build_invocation"
  PROVENANCE_BINARY_ARCHIVE="mongo-crypt-dev.${ext:-tgz}"
  PROVENANCE_BINARY_ARGS=(--binary-name mongo_crypt_v1.so)
  ;;
esac
if [[ -n "$PROVENANCE_BUILD_INVOCATION_FILE" ]]; then
  rm -f "$PROVENANCE_BUILD_INVOCATION_FILE" "$PROVENANCE_BUILD_INVOCATION_FILE.metadata.json" release_binary_provenance.json
fi

# if build_patch_id is passed, try to download binaries from specified
# evergreen patch.
# This is purposfully before the venv setup so we do not touch the venv deps
build_patch_id="${build_patch_id:-${reuse_compile_from}}"
# Reused artifacts do not carry this task's primary build command or metadata.
if [[ "$RELEASE_LOCAL_BUILD" == "true" ]]; then
  build_patch_id=""
fi
if [ -n "${build_patch_id}" ]; then
  echo "build_patch_id detected, trying to skip task"
  if [ "${task_name}" = "compile_dist_test" ] || [ "${task_name}" = "compile_dist_test_half" ]; then
    echo "Skipping ${task_name} compile without downloading any files"
    exit 0
  fi

  # On windows we change the extension to zip
  if [ -z "${ext}" ]; then
    ext="tgz"
  fi

  extra_db_contrib_args=""

  # get the platform of the dist archive. This is needed if
  # db-contrib-tool cannot autodetect the platform of the ec2 instance.
  regex='MONGO_DISTMOD=([a-z0-9]*)'
  if [[ ${compile_flags} =~ ${regex} ]]; then
    extra_db_contrib_args="${extra_db_contrib_args} --platform=${BASH_REMATCH[1]}"
  fi

  download_dir="./tmp_db_contrib_tool_download_dir"
  rm -rf ${download_dir}

  if [ "${task_name}" = "archive_dist_test" ]; then
    file_name="mongodb-binaries.${ext}"
    invocation="db-contrib-tool setup-repro-env ${build_patch_id} \
      --variant=${compile_variant} --extractDownloads=False \
      --binariesName=${file_name} --installDir=${download_dir} ${extra_db_contrib_args}"
  fi

  if [ "${task_name}" = "archive_dist_test_debug" ]; then
    file_name="mongo-debugsymbols.${ext}"
    invocation="db-contrib-tool setup-repro-env ${build_patch_id} \
      --variant=${compile_variant} --extractDownloads=False \
      --debugsymbolsName=${file_name} --installDir=${download_dir} \
      --skipBinaries --downloadSymbols ${extra_db_contrib_args}"
  fi

  if [ -n "${invocation}" ]; then
    setup_db_contrib_tool

    echo "db-contrib-tool invocation: ${invocation}"
    eval ${invocation}
    if [ $? -ne 0 ]; then
      echo "Could not retrieve files with db-contrib-tool"
      exit 1
    fi
    file_location=$(find "${download_dir}" -name "${file_name}")
    echo "Downloaded: ${file_location}"
    mv "${file_location}" "${file_name}"
    echo "Moved ${file_name} to the correct location"
    echo "Skipping ${task_name} compile"
    exit 0
  fi

  echo "Could not skip ${task_name} compile, compiling as normal"
fi

set -o pipefail

# Only the cross compile task group sets this expansion. Other tasks in the
# s390x variant continue to compile and execute on native s390x hosts.
if [[ "${s390x_cross_compile:-false}" == "true" ]]; then
  export MONGO_S390X_CROSS_ROOT="${workdir}/s390x-cross-${s390x_cross_distro}"
  $python buildscripts/s390x_cross_toolchain.py \
    --distro "${s390x_cross_distro}" --root "$MONGO_S390X_CROSS_ROOT"
  compile_flags="${compile_flags/--variables-files=etc\/scons\/mongodbtoolchain_stable_gcc.vars/--variables-files=etc\/scons\/mongodbtoolchain_v4_s390x_cross.vars}"
  # The target is big endian; configure checks must never use the ARM64 host
  # byte order. Python code generation continues to use the host interpreter.
  extra_args="$extra_args -j$(nproc) TARGET_ARCH=s390x HOST_ARCH=aarch64 --endian=big --toolchain-root=$MONGO_S390X_CROSS_ROOT/stow/gcc-v4"
fi

# Bind mount a new tmp directory to the real /tmp to circumvent "out of disk space" errors on ARM LTO compiles
# the /tmp directory is limited to 32 GB while the home directory has 500 GB
if [[ ${compile_flags} == *"--lto"* ]]; then
  set_sudo
  mkdir -p tmp && $sudo mount --bind ./tmp /tmp
fi

# Retry the build since it's deterministic and may fail due to transient issues
# (e.g. flaky network to the build cache, or transient toolchain/OOM errors). A
# genuine build error is deterministic and will still fail the task once the
# retries are exhausted. Relax errexit so a failed attempt doesn't abort the
# script before we can retry; capture the status and restore errexit afterward.
# Resolve the same shell arguments for capture and execution, including quoted paths.
eval "SCONS_BUILD_ARGS=(./buildscripts/scons.py ${compile_flags} ${task_compile_flags} ${task_compile_flags_extra} ${scons_cache_args} $extra_args ${targets} MONGO_VERSION=${version} ${patch_compile_flags})"
CREATE_RELEASE_PROVENANCE=false
if [[ "$RELEASE_LOCAL_BUILD" == "true" && -n "$PROVENANCE_BUILD_INVOCATION_FILE" && "${compiling_for_test:-}" != "true" ]]; then
  for arg in "${SCONS_BUILD_ARGS[@]}"; do
    if [[ "$arg" == "--release" ]]; then
      CREATE_RELEASE_PROVENANCE=true
    fi
  done
fi
if [[ "$RELEASE_LOCAL_BUILD" == "true" ]]; then
  # SCons excludes compiler wrappers from build signatures. Disable them before any
  # objects are built, including preparatory and test-only compiles sharing this tree.
  SCONS_BUILD_ARGS+=(--cache-disable CCACHE= ICECC=)
  # Resolve the prefix once and use the same environment for capture and execution.
  eval "SCONS_COMPILE_ENV=(\"SCONSFLAGS=\${SCONSFLAGS:-}\" ${compile_env})"
  $python -m buildscripts.package_test_provenance validate-local -- env "${SCONS_COMPILE_ENV[@]}" "$python" "${SCONS_BUILD_ARGS[@]}" || exit $?
fi
if [[ "$CREATE_RELEASE_PROVENANCE" == "true" ]]; then
  export build_id build_variant execution revision task_id task_name distro_id
  export is_patch is_release push_bucket compiling_for_test
  $python -m buildscripts.package_test_provenance capture --output "$PROVENANCE_BUILD_INVOCATION_FILE" -- env "${SCONS_COMPILE_ENV[@]}" "$python" "${SCONS_BUILD_ARGS[@]}" || exit $?
fi
set +o errexit
exit_status=1
for i in {1..3}; do
  if [[ "$RELEASE_LOCAL_BUILD" == "true" ]]; then
    env "${SCONS_COMPILE_ENV[@]}" "$python" "${SCONS_BUILD_ARGS[@]}" | tee scons_stdout.log
  else
    eval ${compile_env} '$python "${SCONS_BUILD_ARGS[@]}"' | tee scons_stdout.log
  fi
  exit_status=$?
  if [[ $exit_status -eq 0 ]]; then
    break
  fi
  if [[ $i -lt 3 ]]; then
    echo "SCons build failed (attempt ${i}/3, exit ${exit_status}), retrying..."
    sleep 5
  else
    echo "SCons build failed (attempt ${i}/3, exit ${exit_status})."
  fi
done
set -o errexit

if [[ $exit_status -eq 0 && "$CREATE_RELEASE_PROVENANCE" == "true" ]]; then
  $python -m buildscripts.package_test_provenance create \
    --build-command-file "$PROVENANCE_BUILD_INVOCATION_FILE" \
    --dist-archive "$PROVENANCE_BINARY_ARCHIVE" \
    "${PROVENANCE_BINARY_ARGS[@]}" --output release_binary_provenance.json
fi

# If compile fails we do not run any tests
if [[ $exit_status -ne 0 ]]; then
  touch ${skip_tests}
fi
exit $exit_status
