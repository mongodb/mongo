"""Verify that a genrule stages Weaver for the worker, not the build host."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")

def _weaver_exec_test_impl(ctx):
    env = analysistest.begin(ctx)
    weaver_inputs = [
        file.short_path
        for action in analysistest.target_actions(env)
        if action.mnemonic == "Genrule"
        for file in action.inputs.to_list()
        if file.basename in ["weaver", "weaver.exe"]
    ]
    asserts.equals(env, 1, len(weaver_inputs), "Expected one Weaver binary: %s" % weaver_inputs)
    if weaver_inputs:
        asserts.true(env, weaver_inputs[0].endswith(ctx.attr.expected_binary), "Wrong Weaver binary: %s" % weaver_inputs)
    return analysistest.end(env)

def _weaver_exec_test(host, target, worker):
    return analysistest.make(
        _weaver_exec_test_impl,
        attrs = {"expected_binary": attr.string(mandatory = True)},
        config_settings = {
            "//command_line_option:host_platform": "@@//bazel/platforms:" + host,
            "//command_line_option:platforms": "@@//bazel/platforms:" + target,
            "//command_line_option:extra_execution_platforms": ["@@//bazel/platforms:" + worker],
        },
    )

_ppc64le_on_arm64_test = _weaver_exec_test("rhel8_ppc64le", "rhel8_ppc64le_cross", "rhel8_arm64_cross")
_s390x_on_x86_64_test = _weaver_exec_test("rhel10_s390x", "rhel10_s390x_cross", "rhel10_amd64_cross")
_native_ppc64le_test = _weaver_exec_test("rhel8_ppc64le", "rhel8_ppc64le", "rhel8_ppc64le")
_native_s390x_test = _weaver_exec_test("rhel8_s390x", "rhel8_s390x", "rhel8_s390x")

def weaver_exec_test_suite(name):
    ppc64le_test = name + "_ppc64le_on_arm64"
    s390x_test = name + "_s390x_on_x86_64"
    native_ppc64le_test = name + "_native_ppc64le"
    native_s390x_test = name + "_native_s390x"
    _ppc64le_on_arm64_test(
        name = ppc64le_test,
        size = "small",
        expected_binary = "/weaver-aarch64-unknown-linux-musl/weaver",
        target_under_test = ":weaver_exec_test_genrule",
    )
    _s390x_on_x86_64_test(
        name = s390x_test,
        size = "small",
        expected_binary = "/weaver-x86_64-unknown-linux-musl/weaver",
        target_under_test = ":weaver_exec_test_genrule",
    )
    _native_ppc64le_test(
        name = native_ppc64le_test,
        size = "small",
        expected_binary = "/powerpc64le-unknown-linux-musl/weaver",
        target_under_test = ":weaver_exec_test_genrule",
    )
    _native_s390x_test(
        name = native_s390x_test,
        size = "small",
        expected_binary = "/s390x-unknown-linux-musl/weaver",
        target_under_test = ":weaver_exec_test_genrule",
    )
    native.test_suite(
        name = name,
        tests = [
            native_ppc64le_test,
            native_s390x_test,
            ppc64le_test,
            s390x_test,
        ],
    )
