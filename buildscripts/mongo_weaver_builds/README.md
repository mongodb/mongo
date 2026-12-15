# Build static Weaver for PPC64LE and s390x

The builder produces Weaver v0.28.0 release archives for native Bazel execution on Linux PPC64LE and
s390x. It uses Docker Buildx with Alpine's native musl Rust toolchains, including Alpine's prebuilt
Rust standard library for s390x.

On a Linux machine that needs emulation, register the two architectures once if the Docker builder
does not already support them.

```sh
docker run --privileged --rm tonistiigi/binfmt --install ppc64le,s390x
```

If `rustc` crashes with an older PPC64LE interpreter registered, refresh that entry before retrying.

```sh
docker run --privileged --rm tonistiigi/binfmt --uninstall qemu-ppc64le
docker run --privileged --rm tonistiigi/binfmt --install ppc64le
```

You can also use a Docker Buildx `docker-container` builder with bundled QEMU. Set `BUILDX_BUILDER`
to select it for the build.

From the repository root, build both architectures or use `ARCH` to build one.

```sh
buildscripts/mongo_weaver_builds/build_weaver_musl.sh
ARCH=s390x OUT_DIR=/tmp/weaver JOBS=8 buildscripts/mongo_weaver_builds/build_weaver_musl.sh
```

An initial emulated build can take an hour or more per architecture. `JOBS` controls Cargo
parallelism.

The default output directory is `dist/` under the working directory. Each archive has a companion
`.sha256` file. The archive layout matches the existing Weaver repository rule's `<target>/weaver`
layout.

| Architecture | Archive                                        |
| ------------ | ---------------------------------------------- |
| PPC64LE      | `weaver-powerpc64le-unknown-linux-musl.tar.xz` |
| s390x        | `weaver-s390x-unknown-linux-musl.tar.xz`       |

The Dockerfile pins the Alpine and Node image digests and the Weaver source archive checksum. The
two package lockfiles pin all additional APKs, including Rust 1.96.1 and the static OpenSSL
libraries. Cargo and pnpm use Weaver's upstream lockfiles, and compilation runs with networking
disabled. Before writing an archive, the build verifies the ELF architecture and static linkage,
then runs Weaver on the upstream code-generation fixture. The archives use fixed timestamps and
ownership.

When updating the pins, keep the APK URLs and checksums together. The build requires access to those
exact APK files, so retain a copy if the upstream Alpine mirror drops an old package version. Before
using the archives for native RHEL 8 builds, also run span generation on the actual RHEL 8 workers
to check the host kernel and CPU baseline.
