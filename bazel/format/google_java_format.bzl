"""Repository rule that downloads the google-java-format native binary."""

load("//bazel:utils.bzl", "retry_download")
load("//bazel/platforms:normalize.bzl", "ARCH_NORMALIZE_MAP", "OS_NORMALIZE_MAP")

# google-java-format 1.26.0 publishes native builds for exactly these platforms. Hosts without
# one (Intel macOS and other architectures) get a stub instead, and the lint check that uses it
# skips them; see run_aspio_java_format in buildscripts/quality_checks/adapters.py.
URLS_MAP = {
    "linux_aarch64": {
        "sha": "ce4a4bb70afc46f8d50588e64b9ea6b9762bb1449270f2bbcae38cff4540bb8a",
        "url": "https://github.com/google/google-java-format/releases/download/v1.26.0/google-java-format_linux-arm64",
    },
    "linux_x86_64": {
        "sha": "8b71bcc48bdcc99a1e032c2a960c8e0d038f02b740fe8bd81511c19d339d095c",
        "url": "https://github.com/google/google-java-format/releases/download/v1.26.0/google-java-format_linux-x86-64",
    },
    "macos_aarch64": {
        "sha": "475ab353b1367b9adf0ee3ef806887bb039fbd5b6c989900f66fd7e7f49c1bdd",
        "url": "https://github.com/google/google-java-format/releases/download/v1.26.0/google-java-format_darwin-arm64",
    },
    "windows_x86_64": {
        "sha": "b9fc330276639b307a9bea8b4e144b1824518476411ebee12ea7769613b86f85",
        "url": "https://github.com/google/google-java-format/releases/download/v1.26.0/google-java-format_windows-x86-64.exe",
    },
}

_UNSUPPORTED = """#!/bin/sh
echo "google-java-format has no native build for {platform}" >&2
exit 1
"""

def _google_java_format_download(ctx):
    platform = "{os}_{arch}".format(
        os = OS_NORMALIZE_MAP.get(ctx.os.name, ctx.os.name),
        arch = ARCH_NORMALIZE_MAP.get(ctx.os.arch, ctx.os.arch),
    )
    platform_info = URLS_MAP.get(platform)
    if platform_info:
        ctx.report_progress("downloading google-java-format")
        retry_download(
            ctx = ctx,
            executable = True,
            output = "google-java-format",
            tries = 5,
            url = platform_info["url"],
            sha256 = platform_info["sha"],
        )
    else:
        ctx.file("google-java-format", _UNSUPPORTED.format(platform = platform), executable = True)
    ctx.file(
        "BUILD.bazel",
        """
package(default_visibility = ["//visibility:public"])
exports_files(["google-java-format"])
""",
    )

google_java_format = repository_rule(
    implementation = _google_java_format_download,
    attrs = {},
)
