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
load("//utils:platforms_normalize.bzl", "ARCH_TO_PLATFORM_MAP", "OS_TO_PLATFORM_MAP")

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

def _weaver_platform_binary_download(ctx):
    platform = URLS_MAP[ctx.attr.platform]

    ctx.report_progress("downloading weaver binary")
    retry_download_and_extract(
        ctx = ctx,
        tries = 5,
        url = platform["url"],
        sha256 = platform["sha"],
    )

    # Expose the binaries under the same labels on every platform: the Windows binary is
    # `weaver.exe`, so a bare exports_files() would define a different target there.
    ctx.file(
        "BUILD.bazel",
        """
package(default_visibility = ["//visibility:public"])
filegroup(
    name = "weaver",
    srcs = ["{binary}"],
)
""".format(binary = platform["binary"]),
    )

weaver_platform_binary_repository = repository_rule(
    implementation = _weaver_platform_binary_download,
    attrs = {"platform": attr.string(mandatory = True)},
)

def _weaver_binary_hub(ctx):
    """Exposes `:weaver` for the execution platform, which differs from the host in cross builds.
    Tools build in the exec configuration, so the select() matches the execution platform."""
    settings = []
    branches = []
    for platform in URLS_MAP:
        os, arch = platform.split("_", 1)
        settings.append("""
config_setting(
    name = "{platform}",
    constraint_values = ["{os}", "{arch}"],
)
""".format(platform = platform, os = OS_TO_PLATFORM_MAP[os], arch = ARCH_TO_PLATFORM_MAP[arch]))
        branches.append('        ":{platform}": "@weaver_binary_{platform}//:weaver",'.format(platform = platform))

    ctx.file(
        "BUILD.bazel",
        """
package(default_visibility = ["//visibility:public"])
{settings}
alias(
    name = "weaver",
    actual = select({{
{branches}
    }}, no_match_error = "No weaver binary for this execution platform"),
)
""".format(settings = "".join(settings), branches = "\n".join(branches)),
    )

weaver_binary_repository = repository_rule(
    implementation = _weaver_binary_hub,
    attrs = {},
)

def _weaver_binary_extension(ctx):
    for platform in URLS_MAP:
        weaver_platform_binary_repository(name = "weaver_binary_" + platform, platform = platform)
    weaver_binary_repository(name = "weaver_binary")

weaver_binary_extension = module_extension(
    implementation = _weaver_binary_extension,
)
