"""Repository rule for the Weaver binary download.

Weaver (https://github.com/open-telemetry/weaver) is OpenTelemetry's semantic-convention
registry toolchain. It is a code-generation-time tool only: it runs in the
//src/mongo/otel/traces/span:typed_spans_gen genrule to convert the span registry under
src/mongo/otel/traces/span/weaver/ into the generated C++ sources that :span compiles.

The linux/macos binaries are the official upstream release binaries; the ppc64le, s390x
and windows binaries are built and published by
https://github.com/mongodb-forks/Weaver (see its scripts/build_weaver_binaries.sh).
"""

load("//utils:downloads.bzl", "retry_download_and_extract")
load("//utils:platforms_normalize.bzl", "ARCH_NORMALIZE_MAP", "OS_NORMALIZE_MAP")

URLS_MAP = {
    "linux_aarch64": {
        "sha": "55a47e3d6226a372570b65853e56413266c149aaa7716172bdffb0dc8422d544",
        "url": "https://github.com/open-telemetry/weaver/releases/download/v0.28.0/weaver-aarch64-unknown-linux-musl.tar.xz",
        "binary": "weaver-aarch64-unknown-linux-musl/weaver",
    },
    "linux_x86_64": {
        "sha": "69069769ec3509c358ddbfbc29ff9965590fe4f8dd8b03e1c1e1be1ae56122e8",
        "url": "https://github.com/open-telemetry/weaver/releases/download/v0.28.0/weaver-x86_64-unknown-linux-musl.tar.xz",
        "binary": "weaver-x86_64-unknown-linux-musl/weaver",
    },
    "linux_ppc64le": {
        "sha": "303806badc56bafebdca484974867894428f17f3ed7c1860a07d08072fcea430",
        "url": "https://github.com/mongodb-forks/Weaver/releases/download/v0.28.0-mdb.1/weaver-powerpc64le-unknown-linux-gnu.tar.xz",
        "binary": "powerpc64le-unknown-linux-gnu/weaver",
    },
    "linux_s390x": {
        "sha": "c33a10caf7b3854c752a9bbbff4f3e031b1d5d3176cf57df73cd6314c3abf139",
        "url": "https://github.com/mongodb-forks/Weaver/releases/download/v0.28.0-mdb.1/weaver-s390x-unknown-linux-gnu.tar.xz",
        "binary": "s390x-unknown-linux-gnu/weaver",
    },
    "macos_aarch64": {
        "sha": "b334b37372325f77374b461fd6a11d38bc050122832eb83a9732fcd6831a5ab1",
        "url": "https://github.com/open-telemetry/weaver/releases/download/v0.28.0/weaver-aarch64-apple-darwin.tar.xz",
        "binary": "weaver-aarch64-apple-darwin/weaver",
    },
    "macos_x86_64": {
        "sha": "40dd65d72b43bc97041b849203e450b322cd786629af8f926cfd2d05798d9ca4",
        "url": "https://github.com/open-telemetry/weaver/releases/download/v0.28.0/weaver-x86_64-apple-darwin.tar.xz",
        "binary": "weaver-x86_64-apple-darwin/weaver",
    },
    "windows_x86_64": {
        "sha": "6fb1b9699ed0e4681e6aaea206d8f307affc536ee4a981eec7bfe3c6ab9b43b9",
        "url": "https://github.com/mongodb-forks/Weaver/releases/download/v0.28.0-mdb.1/weaver-x86_64-pc-windows-gnu.tar.xz",
        "binary": "x86_64-pc-windows-gnu/weaver.exe",
    },
}

def _weaver_binary_download(ctx):
    """
    Downloads the weaver binary for the host platform, and the Linux one for cross actions.

    The binary for the host is exposed as `:weaver`. A Windows host also builds through Linux
    containers (the windows_cross execution platform), where the genrule must run a Linux
    binary, so `:weaver_posix` is the x86_64 Linux binary there and the host binary elsewhere.
    The generator script picks whichever matches the OS it runs on.
    """
    os_constraint = OS_NORMALIZE_MAP[ctx.os.name]
    arch_constraint = ARCH_NORMALIZE_MAP[ctx.os.arch]
    host = URLS_MAP["{os}_{arch}".format(os = os_constraint, arch = arch_constraint)]

    ctx.report_progress("downloading weaver binary")
    retry_download_and_extract(
        ctx = ctx,
        tries = 5,
        url = host["url"],
        sha256 = host["sha"],
    )
    host_binary = host["binary"]

    posix_binary = host_binary
    if os_constraint == "windows":
        posix = URLS_MAP["linux_x86_64"]
        retry_download_and_extract(
            ctx = ctx,
            tries = 5,
            url = posix["url"],
            sha256 = posix["sha"],
            output = "posix",
        )
        posix_binary = "posix/" + posix["binary"]

    # Expose the binaries under the same labels on every platform: the Windows binary is
    # `weaver.exe`, so a bare exports_files() would define a different target there.
    ctx.file(
        "BUILD.bazel",
        """
package(default_visibility = ["//visibility:public"])
filegroup(
    name = "weaver",
    srcs = ["{host}"],
)
filegroup(
    name = "weaver_posix",
    srcs = ["{posix}"],
)
""".format(host = host_binary, posix = posix_binary),
    )

    return None

weaver_binary_repository = repository_rule(
    implementation = _weaver_binary_download,
    attrs = {},
)

def weaver_binary():
    weaver_binary_repository(name = "weaver_binary")

weaver_binary_extension = module_extension(
    implementation = lambda ctx: weaver_binary_repository(name = "weaver_binary"),
)
