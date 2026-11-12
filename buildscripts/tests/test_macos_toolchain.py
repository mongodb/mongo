"""Tests for the downloaded SCons macOS LLVM toolchain."""
# pylint: disable=protected-access

import ast
import concurrent.futures
import copy
import hashlib
import io
import json
import os
import shutil
import shlex
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from site_scons.mongo import macos_toolchain, platform as mongo_platform


def sconstruct_variables(files, args=None, parse_mode="auto"):
    """Run the production converter and variable registrations without configuring the server."""
    import SCons.Variables

    tree = ast.parse((Path(__file__).parents[2] / "SConstruct").read_text())
    variables = SCons.Variables.Variables(files=files, args=args or {})
    keys = {"CC", "CXX", "DSYMUTIL", "STRIP", "TAPI", "MACOS_LLVM_LINKER"}
    statements = []
    for node in tree.body:
        if isinstance(node, ast.FunctionDef) and node.name == "variable_shlex_converter":
            statements.append(node)
        elif isinstance(node, ast.Expr) and isinstance(node.value, ast.Call):
            call = node.value
            if not isinstance(call.func, ast.Attribute) or call.func.attr != "Add":
                continue
            if not isinstance(call.func.value, ast.Name) or call.func.value.id != "env_vars":
                continue
            if not call.args or not isinstance(call.args[0], ast.Constant):
                continue
            converter = next((kw.value for kw in call.keywords if kw.arg == "converter"), None)
            if call.args[0].value in keys or (isinstance(converter, ast.Name)
                                              and converter.id == "variable_shlex_converter"):
                statements.append(node)
    namespace = {
        "env_vars": variables, "shlex": shlex, "mongo_platform": mongo_platform,
        "get_option": lambda _name: parse_mode
    }
    exec(compile(ast.Module(body=statements, type_ignores=[]), "SConstruct", "exec"), namespace)
    return variables


def sconstruct_flag_check(env, prefix, **kwargs):
    """Evaluate a production flag check against the loaded SCons environment."""
    tree = ast.parse((Path(__file__).parents[2] / "SConstruct").read_text())
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call) or not isinstance(node.func, ast.Name):
            continue
        if node.func.id != "any":
            continue
        for call in ast.walk(node):
            if not isinstance(call, ast.Call) or not isinstance(call.func, ast.Attribute):
                continue
            if call.func.attr != "startswith" or not call.args:
                continue
            argument = call.args[0]
            matches = ((isinstance(argument, ast.Constant) and argument.value == prefix)
                       or (isinstance(argument, ast.Name) and argument.id == prefix))
            if matches:
                assignment = ast.Assign(targets=[ast.Name(id="result", ctx=ast.Store())],
                                        value=node)
                module = ast.fix_missing_locations(ast.Module(body=[assignment], type_ignores=[]))
                namespace = dict(env=env, **kwargs)
                exec(compile(module, "SConstruct", "exec"), namespace)
                return namespace["result"]
    raise AssertionError("Missing SConstruct flag check: " + prefix)


def sconstruct_binding_statements():
    """Extract the initial binding flags and the optional macOS flag probe."""
    tree = ast.parse((Path(__file__).parents[2] / "SConstruct").read_text())
    statements = []
    for flag in ["-Wl,-z,now", "-Wl,-bind_at_load"]:
        candidates = [
            node for node in ast.walk(tree) if isinstance(node, ast.If) and any(
                isinstance(value, ast.Constant) and value.value == flag
                for value in ast.walk(node)) and any(
                    isinstance(value, ast.Attribute) and value.attr == "TargetOSIs"
                    for value in ast.walk(node.test))
        ]
        statements.append(min(candidates, key=lambda node: node.end_lineno - node.lineno))
    return statements[0], statements[1]


def sconstruct_linker_selection(env):
    """Run SConstruct's automatic linker selection on a loaded environment."""
    tree = ast.parse((Path(__file__).parents[2] / "SConstruct").read_text())
    selection = next(
        node for node in ast.walk(tree)
        if isinstance(node, ast.If) and isinstance(node.test, ast.Compare)
        and isinstance(node.test.left, ast.Name) and node.test.left.id == "linker_ld")
    exec(
        compile(ast.Module(body=[selection], type_ignores=[]), "SConstruct", "exec"),
        {"env": env, "myenv": env, "linker_ld": "auto", "link_model": "static", "os": os})


def sconstruct_export_symbols(env, libdeps, nordyn=False):
    """Run the production export-symbol configuration without configuring the server."""
    tree = ast.parse((Path(__file__).parents[2] / "SConstruct").read_text())
    candidates = [
        node for node in ast.walk(tree) if isinstance(node, ast.If) and any(
            isinstance(value, ast.FunctionDef) and value.name == "export_symbol_generator"
            for value in ast.walk(node))
    ]
    selection = min(candidates, key=lambda node: node.end_lineno - node.lineno)
    exec(
        compile(ast.Module(body=[selection], type_ignores=[]), "SConstruct", "exec"),
        {"env": env, "libdeps": libdeps, "copy": copy, "nordyn": nordyn})


@unittest.skipIf(os.name == "nt", "macOS LLVM tests require POSIX locks and filenames")
class MacOSToolchainTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.cache = self.root / "cache"

    def make_archive(self, arch="arm64"):
        name = "llvm-12.0.1-macos-" + arch
        source = self.root / name
        (source / "bin").mkdir(parents=True)
        for tool in ["clang-12", "clang++", "ld64.lld", "ld64.lld.darwinnew"]:
            binary = source / "bin" / tool
            binary.write_text("fixture")
            binary.chmod(0o755)
        (source / "bin/clang").symlink_to("clang-12")
        (source / "include/c++/v1").mkdir(parents=True)
        (source / "lib/clang/12.0.1/include").mkdir(parents=True)
        (source / "lib/clang/12.0.1/include/stddef.h").write_text("fixture")
        runtime_dir = source / "lib/clang/12.0.1/lib/darwin"
        runtime_dir.mkdir(parents=True)
        for runtime in ["libclang_rt.osx.a", "libclang_rt.profile_osx.a"]:
            (runtime_dir / runtime).write_text("fixture")
        archive = self.root / (name + ".tar.xz")
        with tarfile.open(archive, "w:xz", dereference=False) as writer:
            metadata = tarfile.TarInfo("._" + name)
            metadata.size = 4
            writer.addfile(metadata, io.BytesIO(b"meta"))
            writer.add(source, arcname=name)
        return archive, name

    def download_fixture(self, arch="arm64"):
        archive, name = self.make_archive(arch)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        archive_patch = mock.patch.dict(
            macos_toolchain.LLVM_ARCHIVES,
            {arch: ("https://example.invalid/" + name + ".tar.xz", digest, name)})
        archive_patch.start()
        self.addCleanup(archive_patch.stop)
        downloader = mock.patch.object(macos_toolchain, "_download",
                                       side_effect=lambda url, path: shutil.copyfile(archive, path))
        return archive, downloader

    def lld_fixture(self, arch="arm64"):
        name = "llvm-19.1.7-macos-" + arch
        source = self.root / name
        (source / "bin").mkdir(parents=True)
        for tool in ["lld"]:
            binary = source / "bin" / tool
            binary.write_text("fixture")
            binary.chmod(0o755)
        (source / "bin/ld64.lld").symlink_to("lld")
        archive = self.root / (name + ".tar.xz")
        with tarfile.open(archive, "w:xz", dereference=False) as writer:
            writer.add(source, arcname=name)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        patch = mock.patch.dict(macos_toolchain.LLD_ARCHIVES,
                                {arch: ("https://example.invalid/" + archive.name, digest, name)})
        patch.start()
        self.addCleanup(patch.stop)
        macos_toolchain._prepare_lld(source)
        return archive, source

    def test_lld_cache_reuse_and_repair(self):
        for arch in ["arm64", "x86_64"]:
            with self.subTest(arch=arch):
                archive, _ = self.lld_fixture(arch)
                with mock.patch.object(
                        macos_toolchain, "_download",
                        side_effect=lambda url, path, fixture=archive: shutil.copyfile(
                            fixture, path)) as download:
                    root = macos_toolchain.ensure_lld(arch, self.cache)
                    self.assertEqual(macos_toolchain.ensure_lld(arch, self.cache), root)
                    download.assert_called_once()
                    (root / "bin/ld64.lld.darwinnew").unlink()
                    self.assertEqual(macos_toolchain.ensure_lld(arch, self.cache), root)
                    self.assertTrue((root / "bin/ld64.lld.darwinnew").is_file())
                    self.assertEqual(download.call_count, 2)
                    self.assertEqual((root / "bin/ld64.lld.darwinnew").read_text(),
                                     '#!/bin/sh\nexec "$(dirname "$0")/ld64.lld" "$@"\n')

    def test_lld_checksum_failure(self):
        archive, _ = self.lld_fixture()
        url, _, name = macos_toolchain.LLD_ARCHIVES["arm64"]
        with mock.patch.dict(macos_toolchain.LLD_ARCHIVES, {"arm64": (url, "0" * 64, name)}):
            with mock.patch.object(macos_toolchain, "_download",
                                   side_effect=lambda url, path: shutil.copyfile(archive, path)):
                with self.assertRaisesRegex(RuntimeError, "SHA-256"):
                    macos_toolchain.ensure_lld("arm64", self.cache)
        self.assertFalse(any(self.cache.glob("llvm-19.*")))

    def test_downloads_both_arches_and_reuses_cache(self):
        for arch in ["arm64", "x86_64"]:
            with self.subTest(arch=arch):
                _, downloader = self.download_fixture(arch)
                with downloader as download:
                    root = macos_toolchain.ensure_llvm(arch, self.cache)
                    self.assertTrue((root / "bin/clang").is_symlink())
                    self.assertTrue((root / "lib/clang/12.0.1/include/stddef.h").is_file())
                    self.assertFalse(any(root.parent.glob("._*")))
                    self.assertEqual(macos_toolchain.ensure_llvm(arch, self.cache), root)
                    self.assertEqual(download.call_count, 1)

    def test_checksum_failure_does_not_publish_a_cache(self):
        _, downloader = self.download_fixture()
        url, _, name = macos_toolchain.LLVM_ARCHIVES["arm64"]
        with mock.patch.dict(macos_toolchain.LLVM_ARCHIVES, {"arm64": (url, "0" * 64, name)}):
            with downloader, self.assertRaisesRegex(RuntimeError, "SHA-256"):
                macos_toolchain.ensure_llvm("arm64", self.cache)
        self.assertFalse(any(self.cache.glob("llvm-*")))

    def test_incomplete_cache_is_repaired(self):
        _, downloader = self.download_fixture()
        with downloader as download:
            root = macos_toolchain.ensure_llvm("arm64", self.cache)
            missing_files = [
                "bin/clang++", "bin/ld64.lld.darwinnew",
                "lib/clang/12.0.1/lib/darwin/libclang_rt.profile_osx.a"
            ]
            for filename in missing_files:
                with self.subTest(missing=filename):
                    (root / filename).unlink()
                    self.assertEqual(macos_toolchain.ensure_llvm("arm64", self.cache), root)
                    self.assertTrue((root / filename).is_file())
            self.assertEqual(download.call_count, 1 + len(missing_files))

    def test_concurrent_installations_publish_once(self):
        _, downloader = self.download_fixture()
        with downloader as download, concurrent.futures.ThreadPoolExecutor(2) as pool:
            roots = list(
                pool.map(lambda _: macos_toolchain.ensure_llvm("arm64", self.cache), range(2)))
        self.assertEqual(roots[0], roots[1])
        self.assertEqual(download.call_count, 1)

    def test_rejects_unsafe_archive_members(self):
        for path, link in [("../outside", None), ("/absolute", None),
                           ("llvm-test/bin/clang", "../../outside"),
                           ("llvm-test/bin/clang", "/absolute")]:
            with self.subTest(path=path, link=link):
                archive = self.root / "unsafe.tar.xz"
                with tarfile.open(archive, "w:xz") as writer:
                    member = tarfile.TarInfo(path)
                    if link:
                        member.type = tarfile.SYMTYPE
                        member.linkname = link
                        writer.addfile(member)
                    else:
                        member.size = 1
                        writer.addfile(member, io.BytesIO(b"x"))
                destination = self.root / "extract"
                destination.mkdir(exist_ok=True)
                with self.assertRaisesRegex(RuntimeError, "archive"):
                    macos_toolchain._extract(archive, destination, "llvm-test")
                self.assertFalse((self.root / "outside").exists())

    def test_llvm_lld_overrides_preserve_paths(self):
        llvm = self.root / 'LLVM path with "quotes" \\ and $dollars'
        (llvm / "bin").mkdir(parents=True)
        for tool in ["clang", "clang++"]:
            binary = llvm / "bin" / tool
            binary.write_text("fixture")
            binary.chmod(0o755)
        lld = self.root / "separate lld"
        (lld / "bin").mkdir(parents=True)
        linker = lld / "bin/ld64.lld"
        linker.write_text("fixture")
        linker.chmod(0o755)
        with mock.patch.dict(os.environ, {"LLVM_PATH": str(llvm), "LLD_PATH": str(lld)}):
            with mock.patch.object(macos_toolchain, "ensure_llvm") as download:
                self.assertEqual(macos_toolchain.get_toolchain(), (llvm, lld))
                download.assert_not_called()

    def test_host_architecture_aliases(self):
        for arch, expected in [("aarch64", "arm64"), ("arm64", "arm64"), ("amd64", "x86_64"),
                               ("x86_64", "x86_64")]:
            with mock.patch.dict(os.environ, {}, clear=True):
                with mock.patch.object(macos_toolchain.platform, "machine", return_value=arch):
                    with mock.patch.object(macos_toolchain, "ensure_llvm",
                                           return_value=self.root) as download:
                        with mock.patch.object(macos_toolchain, "ensure_lld",
                                               return_value=self.root) as download_lld:
                            with mock.patch.object(macos_toolchain, "_validate_binaries"):
                                macos_toolchain.get_toolchain()
                            download_lld.assert_called_once_with(expected)
                        download.assert_called_once_with(expected)

    def test_linker_selection_honors_target_and_override(self):
        _, name = self.make_archive()
        llvm = self.root / name
        _, pinned_lld = self.lld_fixture()
        override = self.root / "newer LLD override"
        (override / "bin").mkdir(parents=True)
        binary = override / "bin/ld64.lld"
        binary.write_text("fixture")
        binary.chmod(0o755)
        for arch, explicit_override, flavor in [("x86_64", False, "lld.darwinnew"),
                                                ("arm64", False, "lld.darwinnew"),
                                                ("arm64", True, "lld")]:
            environment = {"LLVM_PATH": str(llvm)}
            if explicit_override:
                environment["LLD_PATH"] = str(override)
            with self.subTest(arch=arch, override=explicit_override):
                with mock.patch.dict(os.environ, environment, clear=True):
                    with mock.patch.object(macos_toolchain, "ensure_lld",
                                           return_value=pinned_lld) as download_lld:
                        with mock.patch.object(macos_toolchain.subprocess, "check_output") as xcrun:
                            xcrun.side_effect = lambda args: ("/Xcode/SDK" if args[
                                -1] == "--show-sdk-path" else "/Xcode/bin/" + args[-1]).encode()
                            settings = macos_toolchain.configure_toolchain(arch)
                            self.assertEqual(settings["MACOS_LLVM_LINKER"], flavor)
                            flags = [str(flag) for flag in settings["LINKFLAGS"]]
                            selected = override if explicit_override else pinned_lld
                            self.assertIn("-B" + str(selected / "bin"), flags)
                            self.assertFalse(any(flag.startswith("--ld-path=") for flag in flags))
                            self.assertFalse(
                                any(call.args[0][-1] == "ld" for call in xcrun.call_args_list))
                        if explicit_override:
                            download_lld.assert_not_called()
                        else:
                            download_lld.assert_called_once()

    def test_unsupported_host_has_actionable_error(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            with mock.patch.object(macos_toolchain.platform, "machine", return_value="ppc64le"):
                with self.assertRaisesRegex(RuntimeError, "LLVM_PATH"):
                    macos_toolchain.get_toolchain()

    def test_sdk_deployment_version_with_older_clang(self):
        compiler = os.environ.get("LLVM12_CLANG") or shutil.which("clang")
        if not compiler:
            self.skipTest("requires Clang; set LLVM12_CLANG to its executable")
        sdk = self.root / "SDK"
        (sdk / "usr/include").mkdir(parents=True)
        # New SDK availability headers select this macro whenever __is_target_os
        # exists, including Clang 12 which lacks the generic version macro.
        (sdk / "usr/include/Availability.h").write_text(
            "#if __is_target_os(macos)\n"
            "#define __MAC_OS_X_VERSION_MIN_REQUIRED __ENVIRONMENT_OS_VERSION_MIN_REQUIRED__\n"
            "#endif\n")
        with mock.patch.object(macos_toolchain, "get_toolchain", return_value=(self.root,
                                                                               self.root)):
            with mock.patch.object(macos_toolchain.subprocess, "check_output",
                                   return_value=str(sdk).encode()):
                for arch in ["arm64", "x86_64"]:
                    settings = macos_toolchain.configure_toolchain(arch)
                    for language in ["c", "c++"]:
                        with self.subTest(arch=arch, language=language):
                            # Probe the compiler alone so SDK compatibility regressions still fail.
                            probe = subprocess.run(
                                [
                                    compiler, "--target=" + arch + "-apple-macos15.0",
                                    "-mmacosx-version-min=15.0", "-E", "-P", "-x", language, "-"
                                ], input=
                                "#if !__is_target_os(macos)\n#error requires a macOS target\n#endif\n",
                                capture_output=True, text=True, check=False)
                            if probe.returncode:
                                self.skipTest(
                                    "native Clang lacks macOS 15 deployment-target support")
                            result = subprocess.run([
                                compiler, *map(str, settings["CCFLAGS"]),
                                "-U__ENVIRONMENT_OS_VERSION_MIN_REQUIRED__",
                                "-mmacosx-version-min=15.0", "-E", "-P", "-x", language, "-"
                            ], input="#include <Availability.h>\n__MAC_OS_X_VERSION_MIN_REQUIRED\n",
                                                    capture_output=True, text=True, check=False)
                            self.assertEqual(result.returncode, 0, result.stderr)
                            self.assertEqual(result.stdout.strip(), "150000")

    def test_sdk_math_with_clang12(self):
        compiler = os.environ.get("LLVM12_CLANG") or shutil.which("clang")
        if not compiler or not subprocess.check_output([compiler, "-dumpversion"],
                                                       text=True).startswith("12."):
            self.skipTest("requires Clang 12; set LLVM12_CLANG to its executable")
        sdk = self.root / "SDK"
        includes = sdk / "usr/include"
        includes.mkdir(parents=True)
        header = includes / "math.h"
        contents = ("#ifndef SDK_MATH_H\n#define SDK_MATH_H\n"
                    "#define __API_AVAILABLE(...)\n"
                    "extern double sqrt(double);\nextern float sqrtf(float);\n"
                    "extern long double sqrtl(long double);\n"
                    "extern _Float16 __sqrtf16(_Float16) __API_AVAILABLE(macos(15.0));\n"
                    "extern _Float16 __hypotf16(_Float16, _Float16) __API_AVAILABLE(macos(15.0));\n"
                    "#endif\n")
        header.write_text(contents)
        # libc++'s math.h must still come before the SDK header. An include-path
        # replacement would break this include_next chain; a VFS overlay doesn't.
        libcxx = self.root / "libcxx"
        libcxx.mkdir()
        (libcxx / "math.h").write_text("#include_next <math.h>\n#define LIBCXX_MATH_SEEN 1\n")
        create_overlay = macos_toolchain.sdk_math_overlay
        with mock.patch.object(macos_toolchain, "get_toolchain", return_value=(self.root,
                                                                               self.root)):
            with mock.patch.object(macos_toolchain.subprocess, "check_output",
                                   return_value=str(sdk).encode()):
                with mock.patch.object(macos_toolchain, "sdk_math_overlay",
                                       side_effect=lambda path: create_overlay(path, self.cache)):
                    for arch in ["x86_64", "arm64"]:
                        settings = macos_toolchain.configure_toolchain(arch)
                        flags = list(map(str, settings["CCFLAGS"]))
                        for language in ["c", "c++"]:
                            with self.subTest(arch=arch, language=language):
                                types = (
                                    '_Static_assert(__builtin_types_compatible_p(__typeof__(sqrt(0.0)), double), "double");\n'
                                    '_Static_assert(__builtin_types_compatible_p(__typeof__(sqrtf(0.0f)), float), "float");\n'
                                    '_Static_assert(__builtin_types_compatible_p(__typeof__(sqrtl(0.0L)), long double), "long double");\n'
                                    if language == "c" else
                                    'static_assert(__is_same(decltype(sqrt(0.0)), double), "double");\n'
                                    'static_assert(__is_same(decltype(sqrtf(0.0f)), float), "float");\n'
                                    'static_assert(__is_same(decltype(sqrtl(0.0L)), long double), "long double");\n'
                                )
                                source = "#include <math.h>\n" + types + "int seen = LIBCXX_MATH_SEEN;\n"
                                command = [
                                    compiler, *flags, "-isystem",
                                    str(libcxx), "-Werror", "-fsyntax-only", "-x", language, "-"
                                ]
                                result = subprocess.run(command, input=source, text=True,
                                                        capture_output=True, check=False)
                                self.assertEqual(result.returncode, 0, result.stderr)
                                if arch == "x86_64":
                                    # The compatibility guard must not enable unsupported types
                                    # or allow calls with a substituted half-precision ABI.
                                    result = subprocess.run(
                                        command, input=source + "_Float16 unsupported;\n",
                                        text=True, capture_output=True, check=False)
                                    self.assertNotEqual(result.returncode, 0)
                                    self.assertIn("_Float16 is not supported", result.stderr)
                                    result = subprocess.run(
                                        command, input=source + "void call() { __sqrtf16(0); }\n",
                                        text=True, capture_output=True, check=False)
                                    self.assertNotEqual(result.returncode, 0)
                                else:
                                    result = subprocess.run(
                                        command, input=source +
                                        "_Float16 native_half(_Float16 x) { return __sqrtf16(x); }\n",
                                        text=True, capture_output=True, check=False)
                                    self.assertEqual(result.returncode, 0, result.stderr)
                    # The host SDK is never modified, and older SDKs need no overlay.
                    self.assertEqual(header.read_text(), contents)
                    header.write_text("extern double sqrt(double);\n")
                    self.assertNotIn("-ivfsoverlay",
                                     macos_toolchain.configure_toolchain("x86_64")["CCFLAGS"])

    def test_scons_handles_special_paths(self):
        scons_dir = Path(__file__).parents[2] / "src/third_party/scons-4.9.1/scons-local-4.9.1"
        with mock.patch.object(sys, "path", [str(scons_dir)] + sys.path):
            import SCons.Environment
            sdk = '/tmp/SDK path with "quotes" \\ and $dollars'
            llvm = Path('/tmp/LLVM path with "quotes" \\ and $dollars')
            lld = self.root / 'LLD path with "quotes" \\ and $dollars'
            (lld / "bin").mkdir(parents=True)
            (lld / "bin/ld64.lld.darwinnew").write_text("fixture")
            with mock.patch.object(macos_toolchain, "get_toolchain", return_value=(llvm, lld)):
                with mock.patch.object(macos_toolchain.subprocess, "check_output") as xcrun:
                    xcrun.side_effect = lambda args: (sdk if args[-1] == "--show-sdk-path" else
                                                      "/Xcode/bin/" + args[-1]).encode()
                    for arch, version in [("x86_64", "10.14"), ("arm64", "11.0")]:
                        path = Path(__file__).parents[2] / "etc/scons" / (
                            "llvm_macosx_arm.vars" if arch == "arm64" else "llvm_macosx.vars")
                        variables = sconstruct_variables([str(path)])
                        env = SCons.Environment.Environment(tools=[], variables=variables,
                                                            CFLAGS=[])
                        compile_args = [str(arg) for arg in env.subst_list('$CXX $CCFLAGS')[0]]
                        assembler_args = [str(arg) for arg in env.subst_list('$CC $ASFLAGS')[0]]
                        link_args = [str(arg) for arg in env.subst_list('$CXX $LINKFLAGS')[0]]
                        self.assertEqual(compile_args[0], str(llvm / "bin/clang++"))
                        self.assertIn(sdk, compile_args)
                        self.assertIn(sdk, assembler_args)
                        self.assertIn("-no-canonical-prefixes", compile_args)
                        self.assertIn("-mmacosx-version-min=" + version, compile_args)
                        self.assertIn("-B" + str(lld / "bin"), link_args)
                        self.assertEqual(env["MACOS_LLVM_LINKER"], "lld.darwinnew")
                        self.assertIn("-Wl,-syslibroot," + sdk, link_args)
                        self.assertEqual(env["DSYMUTIL"], "/Xcode/bin/dsymutil")
                        self.assertFalse(sconstruct_flag_check(env, "-fuse-ld="))
                        self.assertFalse(sconstruct_flag_check(env, "/DEBUG"))
                        self.assertFalse(
                            sconstruct_flag_check(
                                env, "targeting_flag", targeting_flag="-march=",
                                search_variables=["CCFLAGS", "CFLAGS", "CXXFLAGS"]))

    def test_flag_strings_keep_substitution_and_parsing(self):
        scons_dir = Path(__file__).parents[2] / "src/third_party/scons-4.9.1/scons-local-4.9.1"
        with mock.patch.object(sys, "path", [str(scons_dir)] + sys.path):
            import SCons.Environment
            import SCons.Subst
            flag_names = [
                option.key for option in sconstruct_variables([]).options if option.converter
            ]
            for parse_mode in ["auto", "posix", "other"]:
                arguments = {key: '-I"$SDK/include path" -O2' for key in flag_names}
                arguments.update({
                    "CFLAGS": [SCons.Subst.Literal("-march=example")],
                    "LINKFLAGS": [SCons.Subst.Literal("-fuse-ld=lld")],
                })
                variables = sconstruct_variables([], args=arguments, parse_mode=parse_mode)
                env = SCons.Environment.Environment(tools=[], variables=variables, SDK="/SDK")
                posix = parse_mode == "posix" or (parse_mode == "auto"
                                                  and not mongo_platform.is_running_os("windows"))
                expected = shlex.split('-I"/SDK/include path" -O2', posix=posix)
                for key in set(flag_names) - {"CFLAGS", "LINKFLAGS"}:
                    self.assertEqual(list(env[key]), expected, key)
                self.assertTrue(sconstruct_flag_check(env, "-fuse-ld="))
                self.assertTrue(
                    sconstruct_flag_check(env, "targeting_flag", targeting_flag="-march=",
                                          search_variables=["CCFLAGS", "CFLAGS", "CXXFLAGS"]))

    def test_binding_flag_is_probed_after_basic_linking(self):
        initial, probe = sconstruct_binding_statements()
        tree = ast.parse((Path(__file__).parents[2] / "SConstruct").read_text())
        link_check = next(
            node for node in ast.walk(tree) if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute) and node.func.attr == "CheckForCXXLink")
        self.assertGreater(probe.lineno, link_check.lineno)
        scons_dir = Path(__file__).parents[2] / "src/third_party/scons-4.9.1/scons-local-4.9.1"
        with mock.patch.object(sys, "path", [str(scons_dir)] + sys.path):
            import SCons.Environment

            for target_os, release, link_model, expected_probe in [
                ("macOS", False, "static", True),
                ("macOS", True, "dynamic", True),
                ("macOS", False, "dynamic", False),
                ("linux", False, "static", False),
            ]:
                for supported in [False, True]:
                    # Ninja disables fatal linker warnings for normal builds. The probe must
                    # still reject linkers that accept the option but warn that it is ignored.
                    for fatal_warnings in [[], ["-Wl,-fatal_warnings"]]:
                        with self.subTest(target_os=target_os, release=release,
                                          link_model=link_model, supported=supported,
                                          fatal_warnings=fatal_warnings):
                            env = SCons.Environment.Environment(tools=[], LINKFLAGS=[],
                                                                LINKFLAGS_WERROR=fatal_warnings)
                            env.AddMethod(lambda _env, *names, target=target_os: target in names,
                                          "TargetOSIs")
                            check_flag = mock.Mock(return_value=supported)

                            def check_binding_flag(probe_env, flag, check=check_flag):
                                self.assertEqual(flag, "-Wl,-bind_at_load")
                                self.assertEqual(
                                    list(probe_env["LINKFLAGS_WERROR"]), ["-Wl,-fatal_warnings"])
                                return check(flag)

                            env.AddMethod(check_binding_flag, "CheckLINKFLAGSSupported")
                            namespace = {
                                "env": env,
                                "myenv": env,
                                "has_option": lambda _name, enabled=release: enabled,
                                "get_option": lambda _name, mode=link_model: mode,
                            }
                            exec(
                                compile(
                                    ast.Module(body=[initial], type_ignores=[]), "SConstruct",
                                    "exec"), namespace)
                            check_flag.assert_not_called()
                            with mock.patch("builtins.print") as warning:
                                exec(
                                    compile(
                                        ast.Module(body=[probe], type_ignores=[]), "SConstruct",
                                        "exec"), namespace)
                            if expected_probe:
                                check_flag.assert_called_once_with("-Wl,-bind_at_load")
                            else:
                                check_flag.assert_not_called()
                            if expected_probe and not supported:
                                warning.assert_called_once()
                                message = warning.call_args.args[0]
                                self.assertIn("WARNING:", message)
                                self.assertIn("-bind_at_load", message)
                                self.assertIn("program startup", message)
                            else:
                                warning.assert_not_called()
                            expected_flags = ["-Wl,-z,now"] if target_os == "linux" else []
                            if expected_probe and supported:
                                expected_flags.append("-Wl,-bind_at_load")
                            self.assertEqual(list(env["LINKFLAGS"]), expected_flags)
                            self.assertEqual(list(env["LINKFLAGS_WERROR"]), fatal_warnings)

    def test_auto_linker_selection_identifies_lld(self):
        for target_os, flags, selected in [
            ("macOS", ["--ld-path=LLVM path/bin/ld64.lld"], True),
            ("macOS", ["--ld-path=Apple path/bin/ld"], False),
            ("macOS", [], False),
            ("linux", [], True),
        ]:
            with self.subTest(target_os=target_os, flags=flags):
                # Use a real SCons environment for literal flags and Append behavior.
                scons_dir = Path(
                    __file__).parents[2] / "src/third_party/scons-4.9.1/scons-local-4.9.1"
                with mock.patch.object(sys, "path", [str(scons_dir)] + sys.path):
                    import SCons.Environment
                    import SCons.Subst
                    env = SCons.Environment.Environment(
                        tools=[], LINKFLAGS=[SCons.Subst.Literal(flag) for flag in flags])
                    env.AddMethod(lambda _env, *names, target=target_os: target in names,
                                  "TargetOSIs")
                    add_flag = mock.Mock(return_value=True)
                    env.AddMethod(lambda _env, flag, add_flag=add_flag: add_flag(flag),
                                  "AddToLINKFLAGSIfSupported")
                    sconstruct_linker_selection(env)
                    if selected:
                        add_flag.assert_called_once_with("-fuse-ld=lld")
                    else:
                        add_flag.assert_not_called()

    @unittest.skipUnless(shutil.which("clang"), "requires a native clang compiler")
    def test_scons_retains_dynamic_entry_points(self):
        compiler = shutil.which("clang")
        linker = shutil.which("ld64.lld")
        objdump = shutil.which("llvm-objdump")
        if not linker or not objdump:
            self.skipTest("requires ld64.lld and llvm-objdump")
        if "LLD 19.1.7" not in subprocess.check_output([linker, "--version"], text=True):
            self.skipTest("requires the pinned LLD 19.1.7 linker")
        sdk = self.root / "SDK"
        sdk.mkdir()
        entry = self.root / "entry.cpp"
        entry.write_text(
            '#include "mongo/platform/compiler_gcc.h"\nnamespace {\n'
            'extern "C" MONGO_COMPILER_API_EXPORT int mongo_export_fixture() { return 17; }\n}\n')
        main = self.root / "main.cpp"
        main.write_text("int main() { return 0; }\n")
        scons_dir = Path(__file__).parents[2] / "src/third_party/scons-4.9.1/scons-local-4.9.1"
        with mock.patch.object(sys, "path", [str(scons_dir)] + sys.path):
            import SCons.Action
            import SCons.Environment
            check_output = subprocess.check_output
            with mock.patch.object(
                    macos_toolchain, "get_toolchain", return_value=(Path(compiler).parent.parent,
                                                                    Path(linker).parent.parent)):
                with mock.patch.object(
                        macos_toolchain.subprocess, "check_output",
                        side_effect=lambda args, **kwargs: str(sdk).encode()
                        if args[0] == "xcrun" else check_output(args, **kwargs)):
                    for arch in ["arm64", "x86_64"]:
                        with self.subTest(arch=arch):
                            env = SCons.Environment.Environment(
                                tools=[], **macos_toolchain.configure_toolchain(arch))
                            env.AddMethod(lambda _env, *names: "darwin" in names, "TargetOSIs")
                            # Like encryptdb and queryable_wt, the dependency declares an
                            # entry point that is found by name rather than a C++ reference.
                            libdeps = mock.Mock()
                            libdeps.get_libdeps.return_value = [
                                mock.Mock(env={"EXPORT_SYMBOLS": ["mongo_export_fixture"]})
                            ]
                            sconstruct_export_symbols(env, libdeps)
                            objects = []
                            for source in [entry, main]:
                                target = env.File(str(self.root / (source.stem + arch + ".o")))
                                subprocess.run([
                                    compiler, *map(str, env["CCFLAGS"]), "-I", "src", "-c",
                                    str(source), "-o",
                                    str(target)
                                ], capture_output=True, text=True, check=True)
                                objects.append(target)
                            output = self.root / (arch + ".exe")
                            env.Append(LINKFLAGS=["-fuse-ld=" + env["MACOS_LLVM_LINKER"]])
                            self.assertEqual(
                                SCons.Action.Action(
                                    "$CXX $LINKFLAGS $PROGLINKFLAGS -nostdlib -o $TARGET $SOURCES")(
                                        [env.File(str(output))], objects, env), 0)
                            exports = subprocess.check_output(
                                [objdump, "--macho", "--exports-trie",
                                 str(output)], text=True)
                            self.assertIn("_mongo_export_fixture", exports)

    @unittest.skipUnless(shutil.which("clang"), "requires a native clang compiler")
    def test_empty_code_preserves_function_unwind_info(self):
        compiler = shutil.which("clang")
        linker = shutil.which("ld64.lld")
        objdump = shutil.which("llvm-objdump")
        if not linker or not objdump:
            self.skipTest("requires ld64.lld and llvm-objdump")
        if "LLD 19.1.7" not in subprocess.check_output([linker, "--version"], text=True):
            self.skipTest("requires the pinned LLD 19.1.7 linker")
        sdk = self.root / "SDK"
        sdk.mkdir()
        # Data-only translation units still contribute an empty code section.
        # Its local label must not shadow the following function's unwind entry,
        # while the exported data remains available after dead stripping.
        empty = self.root / "empty.s"
        empty.write_text(
            ".section __TEXT,__text,regular,pure_instructions\nltmp0:\n"
            ".section __TEXT,__cstring,cstring_literals\n"
            '.globl _message\n_message:\n.asciz "data only"\n.subsections_via_symbols\n')
        function = self.root / "function.s"
        function.write_text(
            ".section __TEXT,__text,regular,pure_instructions\n.globl _foo\n_foo:\n"
            "ret\nLend:\n.section __TEXT,__gcc_except_tab\nLexception:\n.byte 0xff\n"
            ".section __LD,__compact_unwind,regular,debug\n"
            ".quad _foo\n.long Lend-_foo\n.long 0x04000000\n"
            ".quad ___gxx_personality_v0\n.quad Lexception\n.subsections_via_symbols\n")
        with mock.patch.object(
                macos_toolchain, "get_toolchain", return_value=(Path(compiler).parent.parent,
                                                                Path(linker).parent.parent)):
            with mock.patch.object(macos_toolchain.subprocess, "check_output",
                                   return_value=str(sdk).encode()):
                settings = macos_toolchain.configure_toolchain("arm64")
        for source in [empty, function]:
            subprocess.run([
                compiler, *map(str, settings["CCFLAGS"]), "-c",
                str(source), "-o",
                str(source.with_suffix(".o"))
            ], capture_output=True, text=True, check=True)
        output = self.root / "unwind.dylib"
        subprocess.run([
            compiler, *map(str, settings["LINKFLAGS"]), "-fuse-ld=" + settings["MACOS_LLVM_LINKER"],
            "-nostdlib", "-shared", "-Wl,-undefined,dynamic_lookup",
            str(empty.with_suffix(".o")),
            str(function.with_suffix(".o")), "-o",
            str(output)
        ], capture_output=True, text=True, check=True)
        unwind = subprocess.check_output([objdump, "--unwind-info", str(output)], text=True)
        entries = [
            line for line in unwind.splitlines()
            if "function offset=" in line and "encoding[" in line
        ]
        self.assertEqual(len(entries), 1, unwind)
        self.assertIn("=0x14000000", entries[0], unwind)
        symbols = subprocess.check_output([objdump, "--syms", str(output)], text=True)
        self.assertIn("_message", symbols)
        self.assertIn("_foo", symbols)

    @unittest.skipUnless(shutil.which("clang"), "requires a native clang compiler")
    def test_scons_cross_compiles_with_relative_headers(self):
        compiler = Path(shutil.which("clang")).resolve()
        resources = Path(
            os.fsdecode(subprocess.check_output([str(compiler), "-print-resource-dir"])).strip())
        llvm = self.root / 'llvm path with "quotes" \\ and $dollars'
        (llvm / "bin").mkdir(parents=True)
        for tool in ["clang", "clang++"]:
            (llvm / "bin" / tool).symlink_to(compiler)
        # Clang distributions use either lib or lib64 for their resource directory.
        (llvm / resources.parents[1].name).symlink_to(resources.parents[1],
                                                      target_is_directory=True)
        sdk = self.root / 'SDK path with "quotes" \\ and $dollars'
        sdk.mkdir()
        lld = self.root / 'LLD path with "quotes" \\ and $dollars'
        (lld / "bin").mkdir(parents=True)
        linker = lld / "bin/ld64.lld"
        linker.write_text("#!" + sys.executable + "\nimport json, sys\nfrom pathlib import Path\n"
                          'Path("linker-args.json").write_text(json.dumps(sys.argv))\n')
        apple_linker = lld / "bin/apple-ld"
        apple_linker.write_text(linker.read_text())
        apple_linker.chmod(0o755)
        major = int(subprocess.check_output([str(compiler), "-dumpversion"]).split(b".")[0])
        native_lld = shutil.which("ld64.lld.darwinnew" if major == 12 else "ld64.lld")
        if major < 13:
            (lld / "bin/ld64.lld.darwinnew").symlink_to("ld64.lld")
        if major < 16 and major != 12:
            native_lld = None
        if native_lld:
            with linker.open("a") as script:
                script.write("import os\nos.execv(" + repr(native_lld) + ", [" + repr(native_lld) +
                             "] + sys.argv[1:])\n")
        linker.chmod(0o755)
        # CI's system Clang may predate --ld-path. Keep compilation coverage and
        # skip only the link subtests when its Darwin driver cannot select LLD.
        link_probe = subprocess.run([
            str(compiler), "--target=darwin18.0.0", "--ld-path=" + str(linker), "-fuse-ld=lld",
            "-nostdlib", "-###", "-x", "c++", "-"
        ], input="", capture_output=True, text=True, check=False)
        scons_dir = Path(__file__).parents[2] / "src/third_party/scons-4.9.1/scons-local-4.9.1"
        with mock.patch.object(sys, "path", [str(scons_dir)] + sys.path):
            import SCons.Action
            import SCons.Environment
            from site_scons.mongo import toolchain
            source = self.root / "source.cpp"
            source.write_text("#include <stddef.h>\nint main() { return sizeof(size_t); }\n")
            previous = os.getcwd()
            try:
                os.chdir(self.root)
                with mock.patch.object(macos_toolchain, "get_toolchain",
                                       return_value=(Path(llvm.name), Path(lld.name))):
                    with mock.patch.object(macos_toolchain.subprocess, "check_output") as xcrun:
                        xcrun.side_effect = lambda args: (str(sdk) if args[-1] == "--show-sdk-path"
                                                          else str(apple_linker)).encode()
                        for arch, triple, minimum in [
                            ("x86_64", "darwin18.0.0", "10.14"),
                            ("arm64", "darwin20.0.0", "11.0"),
                        ]:
                            path = Path(__file__).parents[2] / "etc/scons" / (
                                "llvm_macosx_arm.vars" if arch == "arm64" else "llvm_macosx.vars")
                            variables = sconstruct_variables([str(path)])
                            env = SCons.Environment.Environment(tools=["gcc", "g++"],
                                                                variables=variables)
                            env.AddMethod(lambda _env, *_tools: True, "ToolchainIs")
                            env.AddMethod(lambda _env, *names: "macOS" in names, "TargetOSIs")

                            def add_linker_flag(test_env, flag):
                                test_env.Append(LINKFLAGS=[flag])
                                return True

                            env.AddMethod(add_linker_flag, "AddToLINKFLAGSIfSupported")
                            sconstruct_linker_selection(env)
                            initial = sconstruct_binding_statements()[0]
                            exec(
                                compile(
                                    ast.Module(body=[initial], type_ignores=[]), "SConstruct",
                                    "exec"), {
                                        "env": env, "has_option": lambda _name: False,
                                        "get_option": lambda _name: "static"
                                    })
                            self.assertIn("clang version", toolchain.get_toolchain_ver(env, "CXX"))
                            env.Append(CCFLAGS=["-MD", "-MF", arch + ".d"])
                            target = env.File(str(self.root / (arch + ".o")))
                            with self.subTest(arch=arch, action="compile"):
                                # Older Clang also predates the arm64 macOS 11 target.
                                compile_probe = subprocess.run([
                                    str(compiler), "--target=" + triple, "-arch", arch,
                                    "-mmacosx-version-min=" + minimum, "-fsyntax-only", "-x", "c++",
                                    "-"
                                ], input="int main() { return 0; }", capture_output=True, text=True,
                                                               check=False)
                                if compile_probe.returncode:
                                    self.skipTest("native Clang lacks this macOS deployment target")
                                self.assertEqual(
                                    SCons.Action.Action("$CXXCOM")([target],
                                                                   [env.File(str(source))], env), 0)
                                dependencies = (self.root / (arch + ".d")).read_text()
                                self.assertRegex(dependencies, r"/lib(?:64)?/clang/")
                                self.assertNotIn(str(resources), dependencies)
                                self.assertEqual((self.root / (arch + ".o")).read_bytes()[:4],
                                                 b"\xcf\xfa\xed\xfe")
                                with self.subTest(arch=arch, action="link"):
                                    if link_probe.returncode:
                                        self.skipTest("native Clang lacks Darwin --ld-path support")
                                    self.assertEqual(
                                        SCons.Action.Action(
                                            "$CXX $LINKFLAGS -nostdlib -o $TARGET $SOURCES")(
                                                [env.File(arch + ".exe")], [target], env), 0)
                                    link_args = json.loads(
                                        (self.root / "linker-args.json").read_text())
                                    expected_linker = str(
                                        Path(lld.name) / ("bin/ld64.lld.darwinnew"
                                                          if major < 13 else "bin/ld64.lld"))
                                    self.assertEqual(link_args[0], expected_linker)
                                    self.assertEqual(link_args[link_args.index("-syslibroot") + 1],
                                                     str(sdk))
                                    self.assertEqual(link_args[link_args.index("-arch") + 1], arch)
                                    if native_lld:
                                        self.assertEqual(
                                            (self.root / (arch + ".exe")).read_bytes()[:4],
                                            b"\xcf\xfa\xed\xfe")
            finally:
                os.chdir(previous)

    def test_vars_files_honor_command_line_compilers(self):
        scons_dir = Path(__file__).parents[2] / "src/third_party/scons-4.9.1/scons-local-4.9.1"
        with mock.patch.object(sys, "path", [str(scons_dir)] + sys.path):
            import SCons.Environment
            with mock.patch.object(macos_toolchain, "get_toolchain", return_value=(self.root,
                                                                                   self.root)):
                with mock.patch.object(macos_toolchain.subprocess, "check_output",
                                       return_value=b"/Xcode/SDK"):
                    for filename in ["llvm_macosx.vars", "llvm_macosx_arm.vars"]:
                        path = Path(__file__).parents[2] / "etc/scons" / filename
                        variables = sconstruct_variables(
                            [str(path)], args={"CC": "custom-cc", "CXX": "custom-cxx"})
                        env = SCons.Environment.Environment(tools=[])
                        variables.Update(env)
                        self.assertEqual(env["CC"], "custom-cc")
                        self.assertEqual(env["CXX"], "custom-cxx")
                        self.assertIn("-stdlib=libc++", env["CXXFLAGS"])


if __name__ == "__main__":
    unittest.main()
