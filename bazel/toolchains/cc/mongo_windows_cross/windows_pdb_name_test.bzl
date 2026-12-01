"""Check that the Windows link records the PDB name exported for packaging."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")

_LinkoptsInfo = provider(fields = ["flags"])

def _linkopts_aspect_impl(_target, ctx):
    if hasattr(ctx.rule.attr, "binary_with_debug"):
        return [ctx.rule.attr.binary_with_debug[_LinkoptsInfo]]
    return [_LinkoptsInfo(flags = ctx.rule.attr.linkopts)]

_linkopts_aspect = aspect(
    implementation = _linkopts_aspect_impl,
    attr_aspects = ["binary_with_debug"],
)

def _windows_pdb_name_test_impl(ctx):
    env = analysistest.begin(ctx)
    target = analysistest.target_under_test(env)
    pdbs = [file.basename for file in target[DefaultInfo].files.to_list() if file.extension == "pdb"]
    asserts.equals(env, ["windows_pdb_name_fixture.pdb"], pdbs)
    flags = [flag for flag in target[_LinkoptsInfo].flags if flag.startswith("-PDBALTPATH:")]
    asserts.equals(env, ["-PDBALTPATH:" + pdb for pdb in pdbs], flags)
    return analysistest.end(env)

windows_pdb_name_test = analysistest.make(
    _windows_pdb_name_test_impl,
    config_settings = {
        "//command_line_option:platforms": "@@//bazel/platforms:windows_x86_64_cross",
        str(Label("//bazel/config:build_atlas")): False,
        str(Label("//bazel/config:compiler_type")): "msvc",
        str(Label("//bazel/config:debug_symbols")): True,
        str(Label("//bazel/config:linkstatic")): True,
        str(Label("//bazel/config:skip_archive")): False,
    },
    extra_target_under_test_aspects = [_linkopts_aspect],
)
