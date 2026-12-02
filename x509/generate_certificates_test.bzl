"""Verify that certificate generation uses host Python for a Windows cross build."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@internal_platforms_do_not_use//host:constraints.bzl", "HOST_CONSTRAINTS")

def _test_impl(ctx):
    env = analysistest.begin(ctx)
    actions = {
        action.mnemonic: action
        for action in analysistest.target_actions(env)
        if action.mnemonic in ["ExtractCertificateGenerationYear", "CertificateGenerator"]
    }
    asserts.equals(env, ["CertificateGenerator", "ExtractCertificateGenerationYear"], sorted(actions))
    for action in actions.values():
        asserts.true(env, action.argv[0].endswith("/dist/bin/python3"), action.argv[0])
    return analysistest.end(env)

_test = analysistest.make(
    _test_impl,
    config_settings = {"//command_line_option:platforms": "@@//bazel/platforms:windows_x86_64_cross"},
)

def generate_certificates_windows_cross_test(name, target_under_test):
    _test(
        name = name,
        target_under_test = target_under_test,
        target_compatible_with = ["@platforms//:incompatible"] if "@platforms//os:windows" in HOST_CONSTRAINTS else [],
    )
