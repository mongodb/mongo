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

    def _manifest(self, inputs, files=(), directories=()) -> staging.BazelManifest:
        (self.root / staging._BAZEL_MANIFEST).write_text(
            json.dumps(
                {
                    "version": 2,
                    "mnemonic": "CppCompile",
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


if __name__ == "__main__":
    unittest.main()
