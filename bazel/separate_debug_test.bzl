load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")
load(":separate_debug.bzl", "macos_debug_inputs", "macos_extract_debug_actions")

def _debug_dep_impl(ctx):
    archive = ctx.actions.declare_file(ctx.label.name + ".a")
    obj = ctx.actions.declare_file(ctx.label.name + ".o")
    ctx.actions.write(archive, "archive")
    ctx.actions.write(obj, "object")
    library = cc_common.create_library_to_link(actions = ctx.actions, static_library = archive)
    linker_input = cc_common.create_linker_input(owner = ctx.label, libraries = depset([library]))
    return [
        DefaultInfo(files = depset([archive])),
        CcInfo(linking_context = cc_common.create_linking_context(linker_inputs = depset([linker_input]))),
        OutputGroupInfo(compilation_outputs = depset([obj])),
    ]

_debug_dep = rule(implementation = _debug_dep_impl)

def _debug_actions_impl(ctx):
    prefix = ctx.label.name + "/"
    binary = ctx.actions.declare_file(prefix + "fixture_with_debug")
    stripped = ctx.actions.declare_file(prefix + "fixture")
    debug = ctx.actions.declare_directory(prefix + "fixture.dSYM")
    strip = ctx.actions.declare_file(prefix + "llvm-strip")
    support = ctx.actions.declare_file(prefix + "strip-support")
    for file in [binary, strip, support]:
        ctx.actions.write(file, "fixture", is_executable = file == strip)
    toolchain = struct(strip_executable = strip.path, all_files = depset([strip, support]))
    dsymutil = None
    if ctx.attr.with_bundled_dsymutil:
        dsymutil = ctx.actions.declare_file(prefix + "dsymutil")
        ctx.actions.write(dsymutil, "fixture", is_executable = True)
    macos_extract_debug_actions(ctx, toolchain, binary, stripped, debug, macos_debug_inputs(ctx.attr.deps), dsymutil)
    return [DefaultInfo(files = depset([stripped, debug]))]

_debug_actions = rule(
    implementation = _debug_actions_impl,
    attrs = {
        "deps": attr.label_list(),
        "with_bundled_dsymutil": attr.bool(),
    },
)

def _macos_debug_actions_test_impl(ctx):
    env = analysistest.begin(ctx)
    actions = analysistest.target_actions(env)
    debug = [action for action in actions if action.mnemonic == "ExtractDebugInfo"][0]
    strip = [action for action in actions if action.mnemonic == "StripDebugInfo"][0]
    debug_inputs = ["fixture_with_debug", "macos_debug_dep.a", "macos_debug_dep.o"]
    if ctx.attr.with_bundled_dsymutil:
        debug_inputs.append("dsymutil")
        asserts.true(env, debug.argv[0].endswith("/dsymutil"))
    else:
        asserts.equals(env, "dsymutil", debug.argv[0])
    asserts.equals(env, sorted(debug_inputs), sorted([file.basename for file in debug.inputs.to_list()]))
    asserts.equals(env, ["fixture_with_debug", "llvm-strip", "strip-support"], sorted([file.basename for file in strip.inputs.to_list()]))
    return analysistest.end(env)

_macos_debug_actions_test = analysistest.make(
    _macos_debug_actions_test_impl,
    attrs = {"with_bundled_dsymutil": attr.bool()},
)

def separate_debug_test_suite(name):
    _debug_dep(name = "macos_debug_dep", tags = ["manual"])
    _debug_actions(name = "macos_debug_actions", deps = [":macos_debug_dep"], tags = ["manual"])
    _debug_actions(
        name = "macos_debug_actions_bundled",
        deps = [":macos_debug_dep"],
        tags = ["manual"],
        with_bundled_dsymutil = True,
    )
    _macos_debug_actions_test(name = name + "_host", target_under_test = ":macos_debug_actions")
    _macos_debug_actions_test(
        name = name + "_bundled",
        target_under_test = ":macos_debug_actions_bundled",
        with_bundled_dsymutil = True,
    )
    native.test_suite(name = name, tests = [name + "_host", name + "_bundled"])
