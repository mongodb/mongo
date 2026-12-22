#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""End-to-end test cases for the built-in IDL plugins working together.

Each plugin's own grammar, binding and generated code is tested in its `tests/` directory. These
tests check the big picture: all the plugins in one document, and how they interact.
"""

import textwrap
import unittest

from . import testcase
from .context import idl

# One document that uses every built-in plugin, plus a struct from the core grammar.
ALL_PLUGINS_IDL = textwrap.dedent("""
    global:
        cpp_namespace: "mongo"
        cpp_includes:
            - "mongo/db/some_header.h"
        configs:
            section: "Test Options"
            source: cli
            initializer:
                register: addTestOptions

    feature_flags:
        featureFlagToaster:
            description: "Make toast"
            cpp_varname: gToaster
            default: false
            fcv_gated: false

    server_parameters:
        someParam:
            description: "A parameter"
            set_at: startup
            cpp_varname: gSomeParam
            cpp_vartype: int
            redact: false

    configs:
        "test.option":
            description: "An option"
            arg_vartype: Switch

    structs:
        Widget:
            description: "A struct"
            fields:
                a: random_type_not_view
    """)


class TestPluginInteractions(testcase.IDLTestcase):
    """Test the built-in plugins together."""

    @property
    def all_plugins_idl(self) -> str:
        """The document using every plugin, with the types its struct needs."""
        return self.view_test_common_types + ALL_PLUGINS_IDL

    def test_all_plugins_generate_in_one_document(self) -> None:
        """A document using every plugin and a struct compiles end to end."""
        header, source = self.assert_generate(self.all_plugins_idl)

        self.assertStringsInFile(
            header,
            [
                "class Widget {",
                "extern ::mongo::BinaryCompatibleFeatureFlag gToaster;",
                "extern int gSomeParam;",
                "Status addTestOptions(optionenvironment::OptionSection*);",
                '#include "mongo/db/some_header.h"',
            ],
        )
        self.assertStringsInFile(
            source,
            [
                "Widget::Widget(",
                "::mongo::BinaryCompatibleFeatureFlag gToaster{false};",
                "int gSomeParam;",
                'moe::OptionSection section("Test Options");',
                '.addOptionChaining("test.option",',
            ],
        )

    def test_feature_flag_is_emitted_as_a_server_parameter(self) -> None:
        """A feature flag shares the one registration block with the server parameters."""
        _, source = self.assert_generate(self.all_plugins_idl)

        self.assertEqual(source.count("MONGO_SERVER_PARAMETER_REGISTER("), 1)
        self.assertStringsInFile(
            source,
            [
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
                'IDLServerParameterWithStorage<ServerParameterType::kStartupOnly,decltype(gSomeParam)>>("someParam", gSomeParam);',
            ],
        )

    def test_emission_follows_registry_order(self) -> None:
        """Each stage visits the plugins in `REGISTRY` order: flags, metrics, parameters, configs."""
        self.assertEqual(
            [plugin.name for plugin in idl.plugins.registry.REGISTRY],
            ["feature_flags", "metrics", "server_parameters", "configs"],
        )

        header, source = self.assert_generate(self.all_plugins_idl)

        for text, markers in (
            (
                header,
                ["kFeatureFlagToasterName =", "kSomeParamName =", "Status addTestOptions("],
            ),
            (
                source,
                ["gToaster{false};", "int gSomeParam;", "Status addTestOptions("],
            ),
        ):
            positions = [text.index(marker) for marker in markers]
            self.assertEqual(positions, sorted(positions), markers)

        bound_spec = self.assert_bind(self.all_plugins_idl)
        self.assertEqual(
            [
                param.name
                for param in idl.plugins.server_parameters.stages.contributions(bound_spec)
            ],
            ["featureFlagToaster", "someParam"],
        )

    def test_global_configs_key_parses_alongside_core_global_keys(self) -> None:
        """The plugin-owned `global.configs` key and the core's own `global` keys bind together."""
        bound_spec = self.assert_bind(self.all_plugins_idl)

        self.assertEqual(bound_spec.globals.cpp_namespace, "mongo")
        self.assertEqual(bound_spec.globals.cpp_includes, ["mongo/db/some_header.h"])
        initializer = idl.plugins.configs.stages.bound_initializer(bound_spec)
        assert initializer is not None  # The bound spec has a configs section.
        self.assertEqual(initializer.register, "addTestOptions")

    def test_imported_plugin_blocks_are_not_merged_for_any_plugin(self) -> None:
        """Only the root file's blocks reach the spec: imported ones are dropped by every plugin."""
        parsed_doc = self._parse(
            textwrap.dedent("""
            imports:
                - "imported.idl"
            """)
            + self.all_plugins_idl,
            testcase.DictionaryImportResolver(
                {
                    "imported.idl": textwrap.dedent("""
                    global:
                        cpp_namespace: "mongo"

                    feature_flags:
                        importedFlag:
                            description: foo
                            default: false
                            fcv_gated: false

                    server_parameters:
                        importedParam:
                            description: foo
                            set_at: startup
                            cpp_varname: importedParam
                            cpp_vartype: int
                            redact: false

                    configs:
                        "imported.option":
                            description: foo
                            arg_vartype: Switch
                            source: cli
                    """)
                }
            ),
        )
        self._assert_parse("", parsed_doc)

        spec = parsed_doc.spec
        assert spec is not None  # Checked by _assert_parse.
        self.assertEqual(
            [flag.name for flag in idl.plugins.feature_flags.model.entries(spec).flags],
            ["featureFlagToaster"],
        )
        self.assertEqual(
            [param.name for param in idl.plugins.server_parameters.model.entries(spec).params],
            ["someParam"],
        )
        self.assertEqual(
            [option.name for option in idl.plugins.configs.model.entries(spec).options],
            ["test.option"],
        )

    def test_module_visibility_of_any_plugin_tags_the_header(self) -> None:
        """An entry of any one plugin with a module visibility makes the header include modules.h."""
        entries = {
            "feature_flags": """
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    default: false
                    fcv_gated: false
                    mod_visibility: private
                """,
            "server_parameters": """
                someParam:
                    description: "A parameter"
                    set_at: startup
                    cpp_varname: gSomeParam
                    cpp_vartype: int
                    redact: false
                    mod_visibility: private
                """,
            "configs": """
                "test.option":
                    description: "An option"
                    arg_vartype: Switch
                    source: cli
                    mod_visibility: private
                """,
        }
        for block, entry in entries.items():
            with self.subTest(plugin=block):
                header, _ = self.assert_generate(
                    'global:\n    cpp_namespace: "mongo"\n'
                    + f"{block}:{textwrap.indent(textwrap.dedent(entry), '    ')}"
                )
                self.assertIn("mongo/util/modules.h", header)


if __name__ == "__main__":
    unittest.main()
