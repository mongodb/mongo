# Windows Cross-Builds Through Host Cross RBE

This mode is for Windows hosts that want Bazel to produce Windows x86_64 artifacts with the hermetic
Windows cross toolchain. Bazel runs on the Windows host, C++ and generated-source actions run on
Linux RBE through the cross toolchain wrapper entry points, and link/package actions use a local
Linux container. `bazel test` and `bazel run` for test targets execute the resulting Windows
binaries on the host through the Windows launcher.

## Usage

From a Windows shell that can run `tools/bazel`:

```powershell
bazel build install-dist-test
.\bazel-bin\install-dist-test\bin\mongod.exe --version
```

Windows `build`, `test`, `fetch`, `cquery`, and `aquery` commands default to
`--config=windows-cross-x86_64`. The host needs the pinned MSVC/SDK inputs and a Linux container
engine, described below. Explicit `--platforms` choices are preserved, including choices from
imported RC files and automatic `:windows` config sections. `--config=local` keeps the cross
toolchain and executes Linux build actions in a local container, without remote execution, cache, or
credentials. Community checkouts use this local cross path by default. `--config=no-remote-exec`
also uses local container actions while retaining remote cache access. On other host operating
systems, select the cross configuration explicitly:

```powershell
bazel build --config=windows-cross-x86_64 install-dist-test
```

Fully native MSVC requires an explicit opt-in:

```powershell
bazel build --config=windows-native install-dist-test
```

This config selects the host toolchain and disables remote execution. It cannot be combined with
`--config=windows-cross-x86_64`. The existing shell-wide native rollback remains available:

```powershell
$env:MONGO_WINDOWS_CROSS_DEFAULT_CONFIG="0"
```

By default, `bazel run` also builds test targets through the cross wrapper/RBE path and runs the
produced `.exe` on the Windows host:

```powershell
bazel run +stdx_test
bazel test +stdx_test
```

To bypass the host-cross integration even when the config is explicit:

```powershell
$env:MONGO_BAZEL_USE_HERMETIC_CONTAINER="0"
```

For non-test `bazel run` targets, build the target and run the downloaded `.exe` from PowerShell.

## Tests and debug symbols

`--config=windows_unittest` selects static linking and the Windows test launcher. The Windows cross
wrapper adds remote linking when remote execution is enabled. With `--config=local` or
`--config=no-remote-exec`, compilation and linking use the local Linux container. Windows tests run
locally in both modes. Native MSVC opt-in retains native linking. The cross configuration omits PDBs
from its automatic download regex. Evergreen's optimized unit-test tasks use
`--remote_download_outputs=minimal`; failed-test gathering downloads PDB/debug files while retaining
the original build configuration. Debug variants retain their normal symbol settings.
`--debug_symbols=False` suppresses compiler and linker symbols, including native MSVC `dbg` and
`fastbuild` modes.

Evergreen development compile and unit-test tasks use `windows-2022-wsl2-xxlarge`, which supplies
the local Linux action container. Runtime-only resmoke tasks retain their smaller Windows distros.
The shared shell helper enables cross RBE before generating the Evergreen RC. See the release build
section below for the Linux compile and native Windows packaging tasks.

Rust uses a Linux-hosted toolchain targeting `x86_64-pc-windows-msvc` (the Windows ABI, not the MSVC
compiler). Cargo build scripts and their Rust compiler helpers execute on Linux, and C/C++
dependencies use the cross Clang toolchain. These actions run in the local container for local and
release builds, or on Linux RBE otherwise. Wasmtime's downloaded Windows CLI remains a host-local
tool for AOT generation.

## Windows release builds on Linux

The Community and Enterprise Windows release variants cross-compile on x86-64 Ubuntu 24 release
workers using the persistent Linux container. The server build produces the distribution, debug
archives, MSI inputs, and dbtest in one Bazel invocation. Crypt uses its own build because it has a
different configuration. Both builds use local execution without remote or disk cache reads.

Windows workers still run the tests and assemble the MSI with WiX. The packaging task consumes the
Linux-built binaries, PDBs, and installer custom action DLL. The normal MSI signing and publication
tasks remain downstream of packaging and testing.

The compile tasks read the SDK, MSVC, and VC redistributable pins from the release checkout's
`.bazelrc` and fetch the matching bundle from
`s3://mdb-build-private/windows-cross-sysroots/v2/x64/`. Seed the bundle before switching release
builds or changing a pin. To publish it, activate `publish_windows_cross_sysroot` on the **Windows
cross-build sysroot** variant of a commit with those pins. The task packages the image's installed
headers and libraries plus the x64 VC redistributable installer used in the release ZIP. It skips
existing keys at `msvc-<version>/winsdk-<version>/redist-<version>/sysroot.tgz`; increment the
layout version for changes to the archive layout. Download the published object and add its SHA-256
to `_SYSROOT_SHA256_BY_KEY` in `evergreen/windows_cross_linux.py` before enabling builds with the
new pins. Hash the S3 object because the publisher leaves an existing key unchanged even if the
newly generated archive differs. Release tasks assume the `cross-compile-sysroots-read-only` role
and verify the pinned digest before extracting the bundle.

The Evergreen single-task distro allowlist must include `compile_windows_release_TG` on
`release-ubuntu2404-xlarge` and `build_windows_msi` on `release-windows-2022-wsl2-xxlarge`.

## Replaying compilation database commands

When the Windows cross build publishes a persistent-container runner configuration,
`bazel build --config=windows-cross-x86_64 compiledb` records commands that invoke
`bazel/wrapper_hook/compiledb_windows.py` using the build's host Python interpreter. Run an entry's
`arguments` from its recorded `directory`, quoting each argument for your shell. The wrapper
supplies the cross-toolchain environment, translates host paths, and uses the build's container
runner to start the compiler. Docker and the generated toolchain inputs must still be available on
that host.

Outputs are recorded under the container's writable shared install directory, in `compiledb_out`, so
replay does not overwrite Bazel action outputs or write through the container's read-only
source/output-base mounts. Long commands refer to a generated response file under the same shared
directory. Keep these response files alongside the database; regenerate the database after removing
its output base.

The wrapper creates a replay copy of the case-insensitive header overlay with absolute container
paths, so aliases remain valid from the database's recorded directory. The original build overlay is
unchanged.

The validator invokes the recorded wrapper from the recorded directory with `--validate`. The
wrapper selects a separate validation output directory on its configured writable shared mount. An
explicit `VALIDATE_COMPILE_COMMANDS_OUT_DIR` uses the wrapper's `--output-dir DIRECTORY` override;
that directory must also be writable inside the container. The validator does not supply the
container environment or translate the compiler command.

The `full_bazel_compiledb` task stages the declared sources and headers, including SDK headers, once
on the Linux filesystem of the WSL2 container. Replays share a filesystem view that answers missing
header lookups on Linux in the directories it stages. Links preserve access to existing files and
subtrees that weren't copied. The validator logs how much it staged and removes the snapshot after
the workers finish. To try staging with a smaller run, use
`bazel run //evergreen:validate_compile_commands -- --sample-size 100 --stage-windows-inputs`.
Direct replay and editor commands continue to read live files.

This replay mode requires the Windows persistent-container runner integration. A cross database
generation fails with a setup error if its runner or configuration is absent, rather than emitting
commands that depend on validator-only setup.

## Required Toolchain Inputs

The cross toolchain is hermetic: Bazel actions must see the same declared Linux LLVM, Windows SDK,
and MSVC-compatible headers/import libraries locally and remotely.

Windows host cross actions default to the pinned Ubuntu 24 execution image, locally and on RBE. The
pinned LLVM archive requires glibc 2.34 and `GLIBCXX_3.4.30`; any custom execution image must
provide these runtime versions or newer. Command-line `--repo_env` overrides for the execution CPU,
pool, and image take precedence over exported environment variables for both local and remote
actions.

Windows cross toolchains build Windows x86-64 binaries on either x86-64 or Arm64 Linux workers.
`MONGO_WINDOWS_CROSS_EXEC_ARCH` defaults to `x86_64` and also accepts `amd64`. Windows clients can
select `arm64` or `aarch64` with `MONGO_WINDOWS_CROSS_RBE_POOL=default` when remote execution is
enabled. Native Windows tests and MSI assembly still run on Windows.

The off-host Windows release build uses the Ubuntu 24.04 Arm64 release distro on `m8g.4xlarge`. It
selects `//bazel/platforms:ubuntu24_arm64_windows_cross_exec` and sets
`MONGO_WINDOWS_CROSS_EXEC_ARCH=arm64` for local execution inside the pinned Linux build container.

LLVM must be executable inside the Linux RBE/action container. Provide it as an archive or an
unpacked directory:

```powershell
$env:MONGO_WINDOWS_CROSS_LLVM_URL="https://.../llvm-windows-cross-linux-x86_64.tar.xz"
$env:MONGO_WINDOWS_CROSS_LLVM_SHA256="<sha256>"
```

```powershell
$env:MONGO_WINDOWS_CROSS_LLVM_PATH="C:\toolchains\llvm-windows-cross-linux-x86_64"
```

On Windows hosts, the wrapper creates the Windows sysroot automatically when Windows cross mode is
used and `MONGO_WINDOWS_CROSS_SYSROOT_PATH` is not already set. It reads the same pins used by
native Windows builds:

```text
BAZEL_VS
BAZEL_VC
BAZEL_VC_FULL_VERSION
BAZEL_WINSDK_FULL_VERSION
```

The generated sysroot is cached under:

```text
.tmp/hermetic_container/windows-sysroots/msvc-<version>_winsdk-<version>_x64_<hash>
```

The wrapper fails before Docker starts if the exact pinned MSVC toolset, ATL/MFC component, or
Windows SDK is missing. For non-standard SDK installs, set `MONGO_WINDOWS_CROSS_WINSDK_ROOT` to the
Windows Kits `10` directory.

If you need to provide a sysroot manually, set:

```powershell
$env:MONGO_WINDOWS_CROSS_SYSROOT_PATH="C:\toolchains\windows-cross-sysroot"
```

If a packaged sysroot archive is available, provide it instead. When both URL and SHA are set, the
wrapper leaves sysroot setup to the Bazel repository rule and does not generate a host-local
sysroot:

```powershell
$env:MONGO_WINDOWS_CROSS_SYSROOT_URL="https://.../windows-cross-sysroot.tar.xz"
$env:MONGO_WINDOWS_CROSS_SYSROOT_SHA256="<sha256>"
```

The sysroot must be normalized to this layout:

```text
msvc/include/**
msvc/lib/x64/**
msvc/atlmfc/include/**
msvc/atlmfc/lib/x64/**
winsdk/include/ucrt/**
winsdk/include/shared/**
winsdk/include/um/**
winsdk/include/winrt/**
winsdk/include/cppwinrt/**
winsdk/lib/ucrt/x64/**
winsdk/lib/um/x64/**
```

If the Windows host cannot execute the downloaded Linux Bazel binary path inside Docker for an
explicit full-container diagnostic run, set `MONGO_HERMETIC_CONTAINER_CONTAINER_BAZEL` to a Bazel
binary already present in the container, or set `MONGO_HERMETIC_CONTAINER_LINUX_BAZEL` to a Linux
Bazel binary on the host that Docker can mount.

Automatic Linux Bazel downloads are stored atomically and verified against the artifact's `.sha256`
sidecar. If a custom `MONGO_HERMETIC_CONTAINER_LINUX_BAZEL_URL` mirror does not publish that
sidecar, set `MONGO_HERMETIC_CONTAINER_LINUX_BAZEL_SHA256` to the trusted 64-character SHA-256
digest.

## WSL2 Docker Engine

Evergreen uses WSL hosts for compilation, Bazel unit tests that compile their binaries, and
compile-command replay. Resmoke suites and benchmarks that consume archived binaries use their
original Windows test distros, including expandedports images for connection-heavy suites. Keep
their `large_distro_name` and task distro assignments intact when overriding release build hosts for
patch testing. `requires_compile_variant` identifies an artifact dependency; it does not by itself
mean that a task compiles code.

Windows cross builds need Linux containers. Docker Desktop may work on desktop Windows, but Windows
Server native Docker/Mirantis runtimes only run Windows containers and cannot run the Linux RBE
image used by the cross action wrappers.

The supported Windows Server path is Docker Engine inside a WSL2 Linux distribution. This requires
the host or VM to expose virtualization/nested virtualization. If `wsl --install` fails with
`HCS_E_HYPERV_NOT_INSTALLED`, enable Hyper-V or nested virtualization outside the repo.

Once WSL2 can start, install a distro and Docker Engine:

```powershell
wsl --install -d Ubuntu-24.04
```

Inside the distro:

```bash
sudo apt-get update
sudo apt-get install -y docker.io
sudo mkdir -p /mnt/z
sudo mount -t drvfs Z: /mnt/z
sudo dockerd -H unix:///var/run/docker.sock -H tcp://127.0.0.1:2375
```

Keep `dockerd` running, then build from PowerShell:

```powershell
bazel build +stdx_test
```

Windows cross mode defaults to WSL Docker path mapping. It sets Docker host-side hermetic_container
state as if `MONGO_HERMETIC_CONTAINER_DOCKER_HOST_MODE=wsl` were provided, using
`tcp://127.0.0.1:2375` by default. If your WSL distro uses a different drive mount root, set
`MONGO_HERMETIC_CONTAINER_WSL_DRIVE_MOUNT_PREFIX`. If your Docker Engine listens somewhere else, set
`DOCKER_HOST` or `MONGO_HERMETIC_CONTAINER_WSL_DOCKER_HOST`. If the Windows Docker client is newer
than the WSL Docker daemon, override the default Docker API with
`MONGO_HERMETIC_CONTAINER_WSL_DOCKER_API_VERSION`.

The runner supervises persistent-container actions through the Docker Engine API when using the
standard Docker client with a WSL2 endpoint at `tcp://127.0.0.1:<port>` without TLS or a custom
context. It confirms completion through Docker's exec status and can renew the action's heartbeat
when archive writes stall. Other Docker routes, including `tcp://localhost:<port>`, use the CLI.

### Action input staging

When the wrapper selects a WSL2 Docker engine, eligible local actions automatically stage their
declared inputs on the WSL2 filesystem using the pinned Bazel's
[manifest support](https://github.com/mongodb-forks/bazel/pull/31). This covers Windows and WASI
C/C++ compiles, static archives, IDL generation, Python wheel installations, Rust compiles and
metadata actions, and Cargo build scripts. Each action has its own Linux execroot and shares input
bytes with other actions in the same build. The runner copies declared files and output directories
back to Bazel, including Cargo's generated sources and copied runfiles. Other Docker engines, thin
archives, and unsupported input or output layouts use the mounted Windows sandbox.

Set `MONGO_WINDOWS_CROSS_STAGE_TRACE=1` to have staged actions emit timings for Linux input setup,
compilation, and output archiving. Bazel may suppress action output on successful builds.
