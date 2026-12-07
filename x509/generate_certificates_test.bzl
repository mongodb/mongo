"""Verify that certificate generation uses host Python when cross-compiling."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@internal_platforms_do_not_use//host:constraints.bzl", "HOST_CONSTRAINTS")
load("@rules_python//python:py_info.bzl", "PyInfo")
load("@rules_python//python:py_runtime_info.bzl", "PyRuntimeInfo")
load("//bazel/platforms:normalize.bzl", "ARCH_TO_PLATFORM_MAP")
load(":generate_certificates.bzl", "generate_certificates")

def _test_impl(ctx):
    env = analysistest.begin(ctx)
    actions = {
        action.mnemonic: action
        for action in analysistest.target_actions(env)
        if action.mnemonic in ["ExtractCertificateGenerationYear", "CertificateGenerator"]
    }
    asserts.equals(env, ["CertificateGenerator", "ExtractCertificateGenerationYear"], sorted(actions))
    host_python = ctx.attr._host_python[PyRuntimeInfo].interpreter.path
    for action in actions.values():
        asserts.equals(env, host_python, action.argv[0], action.mnemonic)

    # Check that the generator's dependencies stay aligned with the host interpreter.
    if ctx.attr.check_host_wheel and "CertificateGenerator" in actions:
        inputs = [file.basename for file in actions["CertificateGenerator"].inputs.to_list()]
        asserts.true(env, "host_wheel.py" in inputs, "CertificateGenerator must use the host wheel")
    return analysistest.end(env)

def _cross_test(target_platform, execution_platform = None):
    config_settings = {"//command_line_option:platforms": "@@//bazel/platforms:" + target_platform}
    if execution_platform:
        config_settings["//command_line_option:extra_execution_platforms"] = [execution_platform]
    return analysistest.make(
        _test_impl,
        attrs = {
            "check_host_wheel": attr.bool(),
            "_host_python": attr.label(default = "@py_host//:py_runtime", providers = [PyRuntimeInfo]),
        },
        config_settings = config_settings,
    )

_windows_cross_test = _cross_test("windows_x86_64_cross")

# Include an execution platform with a different CPU from the local one.
_FOREIGN_LINUX_PLATFORM = "@@//bazel/platforms:rhel10_" + (
    "amd64_cross" if "@platforms//cpu:arm64" in HOST_CONSTRAINTS else "arm64_cross"
)

_s390x_cross_test = _cross_test("rhel10_s390x_cross", _FOREIGN_LINUX_PLATFORM)
_ppc64le_cross_test = _cross_test("rhel10_ppc64le_cross", _FOREIGN_LINUX_PLATFORM)

def generate_certificates_windows_cross_test(name, target_under_test):
    _windows_cross_test(
        name = name,
        target_under_test = target_under_test,
        target_compatible_with = ["@platforms//:incompatible"] if "@platforms//os:windows" in HOST_CONSTRAINTS else [],
    )

def _wheel_fixture_impl(ctx):
    source = ctx.actions.declare_file(ctx.attr.filename)
    ctx.actions.write(source, "")
    return [PyInfo(transitive_sources = depset([source]))]

_wheel_fixture = rule(
    implementation = _wheel_fixture_impl,
    attrs = {"filename": attr.string(mandatory = True)},
)

def generate_certificates_ibm_cross_tests(name):
    wheel_filenames = {cpu: "host_wheel.py" for cpu in ARCH_TO_PLATFORM_MAP.values() if cpu in HOST_CONSTRAINTS}
    compatible = "@platforms//os:linux" in HOST_CONSTRAINTS and bool(wheel_filenames)
    wheel_filenames["//conditions:default"] = "foreign_wheel.py"

    _wheel_fixture(
        name = name + "_wheel",
        filename = select(wheel_filenames),
        tags = ["manual"],
        testonly = True,
    )
    generate_certificates(
        name = name + "_certificates",
        certs_def = '{"certs": [{"name": "fixture.pem"}]}',
        certs_json_name = "fixture_certs.json",
        py_libs = [":" + name + "_wheel"],
        static_inputs = [],
        tags = ["manual"],
        testonly = True,
    )
    tests = []
    for arch, test in [("s390x", _s390x_cross_test), ("ppc64le", _ppc64le_cross_test)]:
        test_name = name + "_" + arch
        test(
            name = test_name,
            target_under_test = ":" + name + "_certificates",
            check_host_wheel = True,
            target_compatible_with = [] if compatible else ["@platforms//:incompatible"],
        )
        tests.append(":" + test_name)
    native.test_suite(name = name, tests = tests)
