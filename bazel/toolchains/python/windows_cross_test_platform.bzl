"""Select a Linux execution platform with an available cross-test Python runtime."""

load("@py_linux_arm64//:availability.bzl", ARM64_PYTHON_AVAILABLE = "PYTHON_RUNTIME_AVAILABLE")
load("@py_linux_x86_64//:availability.bzl", X86_64_PYTHON_AVAILABLE = "PYTHON_RUNTIME_AVAILABLE")

WINDOWS_CROSS_LINUX_PYTHON_AVAILABLE = X86_64_PYTHON_AVAILABLE or ARM64_PYTHON_AVAILABLE
WINDOWS_CROSS_LINUX_PYTHON_REPO = "py_linux_x86_64" if X86_64_PYTHON_AVAILABLE else "py_linux_arm64"
WINDOWS_CROSS_LINUX_EXEC_PLATFORM = (
    "@@//bazel/platforms:ubuntu24_amd64_windows_cross_exec" if X86_64_PYTHON_AVAILABLE else "@@//bazel/platforms:ubuntu24_arm64_windows_cross_exec"
)
