"""Exercise Windows compiler/linker features without a Windows SDK."""

load("@bazel_skylib//lib:unittest.bzl", "asserts", "unittest")
load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/toolchains:cc_toolchain.bzl", "cc_toolchain")
load("//bazel/toolchains/cc:mongo_custom_features.bzl", "CLANG_THIRD_PARTY_WARNING_SUPPRESSIONS")
load(":mongo_windows_cc_toolchain_config.bzl", "mongo_windows_cc_toolchain_config")

def _compile_flags(toolchain, features, action_name = ACTION_NAMES.cpp_compile, source_file = "test.cpp"):
    return cc_common.get_memory_inefficient_command_line(
        feature_configuration = features,
        action_name = action_name,
        variables = cc_common.create_compile_variables(
            cc_toolchain = toolchain,
            feature_configuration = features,
            source_file = source_file,
            output_file = "test.obj",
            include_directories = depset(["first_party"]),
            system_include_directories = depset(["external/vendored"]),
        ),
    )

def _debug_policy_test_impl(ctx):
    env = unittest.begin(ctx)
    toolchain = ctx.attr.toolchain[cc_common.CcToolchainInfo]
    features = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = toolchain,
        requested_features = [ctx.attr.mode],
    )
    compile_flags = _compile_flags(toolchain, features)
    first_party_features = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = toolchain,
        requested_features = [ctx.attr.mode],
        unsupported_features = ["disable_warnings_for_third_party_libraries_clang"],
    )
    first_party_compile_flags = _compile_flags(toolchain, first_party_features)
    link_flags = cc_common.get_memory_inefficient_command_line(
        feature_configuration = features,
        action_name = ACTION_NAMES.cpp_link_executable,
        variables = cc_common.create_link_variables(
            cc_toolchain = toolchain,
            feature_configuration = features,
            output_file = "test.exe",
        ),
    )
    asserts.equals(env, ctx.attr.symbols, "/Z7" in compile_flags)
    asserts.equals(env, ctx.attr.symbols, any([flag.startswith("/DEBUG") for flag in link_flags]))
    asserts.equals(env, ctx.attr.symbols, cc_common.is_enabled(feature_configuration = features, feature_name = "generate_pdb_file"))
    asserts.equals(env, ctx.attr.compiler == "clang-cl", "/ignore:4099" in link_flags)
    asserts.false(env, "/ignore:4217" in link_flags)
    asserts.true(env, "/Ifirst_party" in first_party_compile_flags)
    system_include_args = ["-imsvc", "external/vendored"] if ctx.attr.system_include_flag == "-imsvc" else ["/Iexternal/vendored"]
    asserts.equals(env, system_include_args, [
        flag
        for flag in first_party_compile_flags
        if flag == "-imsvc" or flag.endswith("external/vendored")
    ])
    for warning in [
        "missing-braces",
        "potentially-evaluated-expression",
        "undefined-var-template",
        "unused-lambda-capture",
        "unused-private-field",
    ]:
        flag = "/clang:-Wno-" + warning
        asserts.equals(env, ctx.attr.compiler == "clang-cl", flag in compile_flags, flag)
        asserts.equals(env, ctx.attr.compiler == "clang-cl", flag in first_party_compile_flags, flag)
        asserts.false(env, flag in link_flags, flag)
    for warning_flag in CLANG_THIRD_PARTY_WARNING_SUPPRESSIONS:
        flag = "/clang:" + warning_flag
        asserts.equals(env, ctx.attr.compiler == "clang-cl", flag in compile_flags, flag)
        asserts.false(env, flag in first_party_compile_flags, flag)
        asserts.false(env, flag in link_flags, flag)
    static_assert_flag = "/clang:-Wno-microsoft-static-assert"
    c_compile_flags = _compile_flags(toolchain, features, ACTION_NAMES.c_compile, "test.c")
    first_party_c_compile_flags = _compile_flags(toolchain, first_party_features, ACTION_NAMES.c_compile, "test.c")
    unused_variable_flag = "/clang:-Wno-unused-variable"
    asserts.equals(env, ctx.attr.compiler == "clang-cl", unused_variable_flag in compile_flags, unused_variable_flag)
    asserts.equals(env, ctx.attr.compiler == "clang-cl", unused_variable_flag in c_compile_flags, unused_variable_flag)
    asserts.false(env, unused_variable_flag in first_party_compile_flags)
    asserts.false(env, unused_variable_flag in first_party_c_compile_flags)
    asserts.false(env, unused_variable_flag in link_flags)
    asserts.equals(env, ctx.attr.compiler == "clang-cl", static_assert_flag in c_compile_flags, static_assert_flag)
    asserts.false(env, static_assert_flag in first_party_c_compile_flags)
    asserts.false(env, static_assert_flag in compile_flags)
    asserts.false(env, static_assert_flag in link_flags)
    offsetof_features = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = toolchain,
        requested_features = [ctx.attr.mode, "no_invalid_offsetof_warning"],
    )
    offsetof_flag = "/clang:-Wno-invalid-offsetof"
    asserts.false(env, offsetof_flag in compile_flags)
    asserts.equals(
        env,
        ctx.attr.compiler == "clang-cl",
        offsetof_flag in _compile_flags(toolchain, offsetof_features),
        offsetof_flag,
    )
    asserts.false(env, offsetof_flag in _compile_flags(toolchain, offsetof_features, ACTION_NAMES.c_compile, "test.c"))
    if ctx.attr.mode in ["dbg", "fastbuild"]:
        asserts.true(env, "/Od" in compile_flags)
        asserts.true(env, "/INCREMENTAL:NO" in link_flags)
    return unittest.end(env)

_debug_policy_test = rule(
    _debug_policy_test_impl,
    attrs = {
        "_impl_name": attr.string(default = "debug_policy_test"),
        "toolchain": attr.label(providers = [cc_common.CcToolchainInfo]),
        "compiler": attr.string(),
        "mode": attr.string(),
        "symbols": attr.bool(),
        "system_include_flag": attr.string(),
    },
    fragments = ["cpp"],
    test = True,
    toolchains = ["@bazel_skylib//toolchains/unittest:toolchain_type"],
)

def debug_policy_test_suite(name):
    native.filegroup(name = name + "_empty", srcs = [])
    tests = []
    for compiler, system_include_flag in [("msvc-cl", "/I"), ("clang-cl", "/I"), ("clang-cl", "-imsvc")]:
        for symbols in [False, True]:
            suffix = compiler + ("_symbols" if symbols else "_no_symbols")
            include_options = {}
            if system_include_flag == "-imsvc":
                suffix += "_system_includes"
                include_options = {"system_include_flag": system_include_flag}
            config = name + "_config_" + suffix
            toolchain = name + "_toolchain_" + suffix
            mongo_windows_cc_toolchain_config(
                name = config,
                cpu = "x64_windows",
                compiler = compiler,
                toolchain_identifier = suffix,
                archiver_flags = ["/NOLOGO"],
                default_link_flags = ["/NOLOGO"],
                global_defines = ["WIN32"],
                tool_paths = {tool: "unused.exe" for tool in ["gcc", "ld", "ar", "cpp", "gcov", "nm", "objdump", "strip"]},
                dbg_mode_debug_flag = "/DEBUG:FULL",
                fastbuild_mode_debug_flag = "/DEBUG:FASTLINK",
                debug_symbols = symbols,
                tags = ["manual"],
                **include_options
            )
            cc_toolchain(
                name = toolchain,
                toolchain_identifier = suffix,
                toolchain_config = ":" + config,
                all_files = ":" + name + "_empty",
                ar_files = ":" + name + "_empty",
                as_files = ":" + name + "_empty",
                compiler_files = ":" + name + "_empty",
                dwp_files = ":" + name + "_empty",
                linker_files = ":" + name + "_empty",
                objcopy_files = ":" + name + "_empty",
                strip_files = ":" + name + "_empty",
                tags = ["manual"],
            )
            for mode in ["dbg", "fastbuild", "opt"]:
                test = name + "_" + mode + "_" + suffix
                _debug_policy_test(
                    name = test,
                    toolchain = ":" + toolchain,
                    symbols = symbols,
                    compiler = compiler,
                    mode = mode,
                    system_include_flag = system_include_flag,
                )
                tests.append(test)
    native.test_suite(name = name, tests = tests)
