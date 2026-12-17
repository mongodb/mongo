"""Tests for staging declared Windows Clang inputs and returning compile outputs."""

from __future__ import annotations

import io
import json
import os
import pathlib
import tarfile
import tempfile
import unittest
from unittest import mock

from bazel.toolchains.cc.mongo_windows_cross import windows_compile_input_staging as staging


class WindowsCompileInputStagingTest(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name).resolve()
        self.sandbox = self.root / "execroot" / "_main"
        self.pack = self.root / "windows-pack"
        self.cache = self.root / "cache"
        self.exchange = self.root / "exchange"
        self.sandbox.mkdir(parents=True)
        self.exchange.mkdir()
        self.tool = "external/toolchain/wrappers/clang-cl.cmd"

    def _input(self, name: str, contents: str) -> pathlib.Path:
        path = self.root / "inputs" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents, encoding="utf-8")
        return path

    def _manifest(
        self, inputs, files=(), directories=(), *, mnemonic="CppCompile"
    ) -> staging.BazelManifest:
        (self.root / staging._BAZEL_MANIFEST).write_text(
            json.dumps(
                {
                    "version": 2,
                    "mnemonic": mnemonic,
                    "files": {
                        name: None if source is None else str(source)
                        for name, source in inputs.items()
                    },
                    "output_files": list(files),
                    "output_directories": list(directories),
                }
            ),
            encoding="utf-8",
        )
        result = staging.read_bazel_manifest(self.sandbox)
        assert result is not None
        return result

    @unittest.skipIf(os.name == "nt", "The staged compiler runs in the Linux container")
    def test_executes_with_declared_inputs_and_only_returns_declared_outputs(self) -> None:
        tool = self._input(
            "tool",
            "#!/bin/sh\nset -eu\ntest -f empty\ntest ! -s empty\n"
            "cat src/main.cpp > bazel-out/obj/main.obj\n"
            'printf "main.obj: src/main.cpp\\n" > bazel-out/obj/main.d\n'
            "printf scratch > bazel-out/obj/extra\n",
        )
        source = self._input("source", "declared source")
        self._input("undeclared", "not in the manifest")
        params = self._input(
            "params",
            '/Z7 "/Fobazel-out/obj/main.obj" /clang:-fdebug-compilation-dir=. src/main.cpp',
        )
        manifest = self._manifest(
            {self.tool: tool, "src/main.cpp": source, "compile.rsp": params, "empty": None},
            ["bazel-out/obj/main.obj", "bazel-out/obj/main.d"],
        )
        self.assertTrue(staging.should_stage(self.tool, manifest))
        paths = staging.prepare(self.exchange, self.pack, self.tool, ["@compile.rsp"], {}, manifest)
        self.assertEqual(
            paths.debug_flags(pathlib.PurePosixPath("/mnt/z/b/execroot/_main")),
            ["-Xclang", "-object-file-name=/mnt/z/b/execroot/_main/bazel-out/obj/main.obj"],
        )

        scratch = self.root / "scratch"
        scratch.mkdir()
        with (
            mock.patch.object(staging, "_CACHE_ROOT", self.cache),
            mock.patch.dict(os.environ, {"TMPDIR": str(scratch)}),
        ):
            self.assertEqual(
                staging._run_staged(
                    [
                        str(self.exchange),
                        str(self.pack),
                        "a" * 32,
                        "/mnt/z/b/execroot/_main",
                        "0",
                        self.tool,
                    ]
                ),
                0,
            )
        staging.restore_outputs(self.sandbox, self.exchange, manifest)
        self.assertEqual(
            (self.sandbox / "bazel-out/obj/main.obj").read_text(encoding="utf-8"),
            "declared source",
        )
        self.assertTrue((self.sandbox / "bazel-out/obj/main.d").is_file())
        self.assertFalse((self.sandbox / "bazel-out/obj/extra").exists())
        self.assertFalse((self.sandbox / "src").exists())
        self.assertFalse((scratch / "_main/undeclared").exists())

    @unittest.skipIf(os.name == "nt", "The staged execroot uses Linux hard links")
    def test_warm_pack_reuses_bytes_and_only_materializes_current_inputs(self) -> None:
        tool = self._input("tool", "compiler")
        source = self._input("source", "same source")
        other = self._input("other", "same source")
        manifest = self._manifest(
            {self.tool: tool, "a.h": source, "alias.h": source, "b.h": other}, ["obj/main.obj"]
        )
        staging.prepare(self.exchange, self.pack, self.tool, [], {}, manifest)
        first = self.root / "first"
        staging._materialize(self.exchange, self.pack, self.cache, first)
        self.assertTrue((first / "a.h").samefile(first / "alias.h"))
        self.assertFalse((first / "a.h").samefile(first / "b.h"))
        self.assertEqual((first / "a.h").stat().st_mtime_ns, source.stat().st_mtime_ns)
        size = (self.pack / staging._PACK).stat().st_size

        manifest = self._manifest({self.tool: tool, "a.h": source}, ["obj/main.obj"])
        staging.prepare(self.exchange, self.pack, self.tool, [], {}, manifest)
        self.assertEqual((self.pack / staging._PACK).stat().st_size, size)
        (self.pack / staging._PACK).rename(self.pack / "unavailable")
        second = self.root / "second"
        staging._materialize(self.exchange, self.pack, self.cache, second)
        self.assertTrue((first / "a.h").samefile(second / "a.h"))
        self.assertFalse((second / "b.h").exists())

    def test_unsupported_paths_and_action_types_use_the_mounted_layout(self) -> None:
        manifest = self._manifest({self.tool: self._input("tool", "compiler")})
        for arguments in (("/I../other",), ("-ivfsoverlay", "/outside"), ("@missing.rsp",)):
            with self.subTest(arguments=arguments), self.assertRaises(staging.UnsupportedSandbox):
                staging.prepare(self.exchange, self.pack, self.tool, arguments, {}, manifest)
        self.assertFalse(self.pack.exists())
        self.assertFalse(staging.should_stage("tools/clang", manifest))
        self.assertFalse(
            staging.should_stage(self.tool, self._manifest(manifest.inputs, directories=["tree"]))
        )

    def test_include_path_options_stage_only_execroot_relative_paths(self) -> None:
        tool = self._input("tool", "compiler")
        params = self._input("params", '"/clang:-iquote../headers with spaces"')
        manifest = self._manifest({self.tool: tool, "compile.params": params})
        for args in (
            ["/clang:-isystem/mnt/c/execroot/_main/headers"],
            ["/clang:-isystem../headers"],
            ["/clang:-iquote/mnt/c/execroot/_main/headers"],
            ["/clang:-iquote", "/clang:/headers"],
            ["/clang:-idirafter../sdk"],
            ["/clang:-idirafter", "/clang:/sdk"],
            ["-Xclang", "-ivfsoverlay", "-Xclang", "/overlay"],
            ["-Xclang", "-load", "-Xclang", "unrecognized-plugin.so"],
            ["@compile.params"],
        ):
            with self.subTest(args=args), self.assertRaises(staging.UnsupportedSandbox):
                staging.prepare(self.exchange, self.pack, self.tool, args, {}, manifest)

        self.assertFalse(self.pack.exists())
        staging.prepare(
            self.exchange,
            self.pack,
            self.tool,
            [
                "/clang:-isysteminclude/sdk",
                "/clang:-iquoteinclude/local",
                "/clang:-idirafter",
                "/clang:include/sdk",
                "-Xclang",
                "-ivfsoverlay",
                "/nologo",
                "-Xclang",
                "toolchain/overlay.yaml",
                "-resource-dir",
                "toolchain/resources",
            ],
            {},
            manifest,
        )
        self.assertTrue(self.pack.exists())

    def test_fallback_restores_links_and_virtual_empty_inputs(self) -> None:
        header = self._input("header", "source")
        manifest = self._manifest({"include/header.h": header, "empty": None})
        try:
            staging.link_bazel_inputs(self.sandbox, manifest.inputs)
        except OSError as exc:
            if os.name != "nt" or exc.winerror != 1314:
                raise
            self.skipTest("Windows test user cannot create symlinks")
        self.assertTrue((self.sandbox / "include/header.h").samefile(header))
        self.assertEqual((self.sandbox / "empty").read_bytes(), b"")

    def test_wasi_stages_only_supported_compilers_and_preserves_debug_cwd(self) -> None:
        sdk = "external/+setup_wasi_deps+wasi_sdk"
        tool = f"{sdk}/bin/mongo-wasm32-wasip2-clang++"
        manifest = self._manifest({tool: self._input("compiler", "")}, ["out/main.o"])
        self.assertTrue(staging.should_stage(tool, manifest, []))
        self.assertFalse(staging.should_stage(tool.replace(sdk, "other"), manifest, []))
        for args in (
            ["--sysroot=/mnt/z/sdk"],
            ["--sysroot", "/mnt/z/sdk"],
            ["-isystem../headers"],
            ["-cxx-isystem../headers"],
            ["-iprefix../sdk/"],
            ["-iwithprefixbefore../headers"],
            ["-iwithprefix/mnt/z/headers"],
            ["-iprefix.", "-iwithprefixbefore./headers"],
            ["-iprefix", ".", "-iwithprefix", "./headers"],
            ["-fmodule-file=sample=/mnt/z/modules/sample.pcm"],
            ["-MF", "/outside/out.d"],
            ["../outside=main.c"],
            ["-Wp,-I/mnt/z/sdk"],
            ["@compile.params"],
        ):
            with self.subTest(args=args), self.assertRaises(staging.UnsupportedSandbox):
                staging.prepare(self.exchange, self.pack, tool, args, {}, manifest)
        self.assertFalse(self.pack.exists())
        cwd = pathlib.PurePosixPath("/mnt/z/execroot/_main")
        paths = staging.prepare(
            self.exchange,
            self.pack,
            tool,
            [
                "-isystem",
                f"{sdk}/include",
                f"-cxx-isystem{sdk}/include/c++/v1",
                "-fmodule-file=sample=modules/sample.pcm",
            ],
            {},
            manifest,
        )
        assert paths is not None
        self.assertEqual(paths.debug_flags(cwd), [f"-fdebug-compilation-dir={cwd}"])

    def test_archive_stages_regular_members_from_declared_response_files(self) -> None:
        for tool, valid, invalid in (
            (
                "external/toolchain/wrappers/llvm-lib.cmd",
                '/NOLOGO /MACHINE:X64 /OUT:out/lib.a "out/member file.obj"',
                "/OUT:out/lib.a /llvmlibthin out/member.obj",
            ),
            (
                "external/+setup_wasi_deps+wasi_sdk/bin/mongo-llvm-ar",
                "rcsD out/lib.a 'out/member file.obj'",
                "rcsT out/lib.a 'out/member file.obj'",
            ),
        ):
            with self.subTest(tool=tool):
                params = self._input("archive.params", valid)
                manifest = self._manifest(
                    {
                        tool: self._input("archiver", ""),
                        "archive.params": params,
                        "out/member file.obj": self._input("member", ""),
                    },
                    ["out/lib.a"],
                    mnemonic="CppArchive",
                )
                args = ["@archive.params"]
                self.assertTrue(staging.should_stage(tool, manifest, args))
                self.assertIsNone(
                    staging.prepare(self.exchange, self.pack, tool, args, {}, manifest)
                )
                for contents in (invalid, "@archive.params", "@undeclared.params"):
                    params.write_text(contents, encoding="utf-8")
                    with self.assertRaises(staging.UnsupportedSandbox):
                        staging.prepare(self.exchange, self.pack, tool, args, {}, manifest)

    def test_idl_requires_the_declared_generator_and_relative_python_path(self) -> None:
        tool = "external/+setup_mongo_python_toolchains+py_linux_x86_64/bin/python3.13"
        script = "buildscripts/idl/idlc.py"
        args = [script, "--include", "src", "--output", "out/generated.cpp"]
        manifest = self._manifest(
            {tool: self._input("python", ""), script: self._input("idlc", "")},
            ["out/generated.cpp"],
            mnemonic="IdlcGenerator",
        )
        self.assertTrue(staging.should_stage(tool, manifest, args))
        self.assertFalse(staging.should_stage(tool, manifest, ["some_other_script.py"]))
        self.assertIsNone(
            staging.prepare(self.exchange, self.pack, tool, args, {"PYTHONPATH": "src"}, manifest)
        )
        with self.assertRaises(staging.UnsupportedSandbox):
            staging.prepare(
                self.exchange, self.pack, tool, args, {"PYTHONPATH": "/mnt/z/src"}, manifest
            )

    @unittest.skipIf(os.name == "nt", "The staged installer runs in the Linux container")
    def test_wheel_restores_declared_tree_including_empty_directories(self) -> None:
        tool = "bazel-out/exec/bin/external/rules_pycross+/pycross/private/tools/wheel_installer"
        executable = self._input(
            "installer",
            "#!/bin/sh\nset -eu\n"
            'mkdir -p "$1/site-packages/pkg/empty"\n'
            'cat wheel > "$1/site-packages/pkg/data"\n'
            'printf scratch > "$(dirname "$1")/scratch"\n',
        )
        executable.chmod(0o755)
        tree = "out/installed"
        manifest = self._manifest(
            {tool: executable, "wheel": self._input("wheel", "wheel contents")},
            directories=[tree],
            mnemonic="WheelInstall",
        )
        self.assertTrue(staging.should_stage(tool, manifest, [tree]))
        self.assertIsNone(staging.prepare(self.exchange, self.pack, tool, [tree], {}, manifest))
        scratch = self.root / "scratch"
        scratch.mkdir()
        with (
            mock.patch.object(staging, "_CACHE_ROOT", self.cache),
            mock.patch.dict(os.environ, TMPDIR=str(scratch)),
        ):
            self.assertEqual(
                staging._run_staged(
                    [str(self.exchange), str(self.pack), "a" * 32, "/mnt/z/_main", "0", tool, tree]
                ),
                0,
            )
        staging.restore_outputs(self.sandbox, self.exchange, manifest)
        package = self.sandbox / tree / "site-packages/pkg"
        self.assertEqual((package / "data").read_text(encoding="utf-8"), "wheel contents")
        self.assertTrue((package / "empty").is_dir())
        self.assertFalse((self.sandbox / "out/scratch").exists())

    def test_wheel_tree_cannot_overlap_an_input(self) -> None:
        tool = "bazel-out/exec/bin/external/rules_pycross+/pycross/private/tools/wheel_installer"
        manifest = self._manifest(
            {tool: self._input("installer", ""), "out/pkg/wheel": self._input("wheel", "")},
            directories=["out/PKG"],
            mnemonic="WheelInstall",
        )
        with self.assertRaisesRegex(staging.UnsupportedSandbox, "overlaps"):
            staging.prepare(self.exchange, self.pack, tool, [], {}, manifest)
        self.assertFalse(self.pack.exists())

    def test_manifest_rejects_relative_sources_and_windows_path_aliases(self) -> None:
        source = self._input("header", "source")
        for inputs in (
            {"ok": "relative"},
            {"../outside": source},
            {"out/NUL": source},
            {"Header.h": source, "header.h": source},
        ):
            with self.subTest(inputs=inputs), self.assertRaises(ValueError):
                self._manifest(inputs)

    def test_restore_rejects_undeclared_outputs_without_restoring_any(self) -> None:
        manifest = self._manifest({}, ["obj/good.obj"])
        path = self.exchange / staging._OUTPUTS
        for name, kind in (("../escape", tarfile.REGTYPE), ("obj/extra", tarfile.REGTYPE)):
            with self.subTest(name=name):
                with tarfile.open(path, "w") as bundle:
                    bundle.addfile(tarfile.TarInfo("obj/good.obj"), io.BytesIO())
                    bad = tarfile.TarInfo(name)
                    bad.type = kind
                    bundle.addfile(bad, io.BytesIO())
                with self.assertRaises(ValueError):
                    staging.restore_outputs(self.sandbox, self.exchange, manifest)
                self.assertFalse((self.sandbox / "obj/good.obj").exists())
        with tarfile.open(path, "w") as bundle:
            link = tarfile.TarInfo("obj/good.obj")
            link.type = tarfile.SYMTYPE
            link.linkname = "/outside"
            bundle.addfile(link)
        with self.assertRaisesRegex(ValueError, "invalid or undeclared"):
            staging.restore_outputs(self.sandbox, self.exchange, manifest)

    def test_restore_rejects_invalid_tree_members(self) -> None:
        manifest = self._manifest({}, ["out/stamp"], ["out/tree"], mnemonic="WheelInstall")
        for name, kind in (
            ("out/tree", tarfile.REGTYPE),
            ("out/tree/link", tarfile.SYMTYPE),
            ("out/tree-other/file", tarfile.REGTYPE),
            ("out/TREE/dir/file", tarfile.REGTYPE),
            ("out/tree/dir/child", tarfile.REGTYPE),
        ):
            with self.subTest(name=name, kind=kind):
                with tarfile.open(self.exchange / staging._OUTPUTS, "w") as bundle:
                    for entry in ("out/stamp", "out/tree/dir"):
                        bundle.addfile(tarfile.TarInfo(entry), io.BytesIO())
                    bad = tarfile.TarInfo(name)
                    bad.type = kind
                    bundle.addfile(bad, io.BytesIO())
                with self.assertRaises(ValueError):
                    staging.restore_outputs(self.sandbox, self.exchange, manifest)
                self.assertFalse((self.sandbox / "out/stamp").exists())


if __name__ == "__main__":
    unittest.main()
