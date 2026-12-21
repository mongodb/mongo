#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Test the server_parameters plugin: its parser, binder, generator and plugin class."""

import datetime
import io
from collections.abc import Sequence
from textwrap import dedent
from typing import Any

from .. import testcase
from ..context import idl
from .idl_documents import Raw, entry_builder

# Cases below only list what differs from this entry. Pass `None` to drop one of its fields.
server_parameter = entry_builder(
    "server_parameters",
    "foo",
    set_at="startup",
    description="bar",
    redact=False,
    cpp_varname="baz",
)


# A validator naming every comparison and a callback.
FULL_VALIDATOR = dict(gt=0, gte=1, lte=999, lt=1000, callback="qux")


class TestServerParametersParser(testcase.IDLTestcase):
    """Test the parser for the server_parameters plugin."""

    def test_server_parameter_annotations_positive(self) -> None:
        """Positive server parameter annotations tests."""

        # server parameter with annotations mapping.
        self.assert_parse(
            server_parameter(
                annotations=dict(query_knob=dict(wire_name="fooWire", applicability="queryShape"))
            )
        )

    def test_server_parameter_annotations_negative(self) -> None:
        """Negative server parameter annotations tests."""
        for why, annotations in [
            # annotations as a scalar should fail. Must be a mapping.
            ("annotations as a scalar", "some_scalar_value"),
            # annotations as a sequence should fail. Must be a mapping.
            ("annotations as a sequence", ["item1", "item2"]),
            # annotations as null should fail. Must be a mapping.
            ("annotations as null", Raw("null")),
        ]:
            with self.subTest(why):
                self.assert_parse_fail(
                    server_parameter(annotations=annotations), idl.errors.ERROR_ID_IS_NODE_TYPE
                )


class TestServerParametersBinder(testcase.IDLTestcase):
    """Test the binder for the server_parameters plugin."""

    def test_server_parameter_positive(self) -> None:
        """Positive server parameter test cases."""
        cases: list[tuple[str, dict[str, Any]]] = [
            # server parameter with storage.
            # Also try valid set_at values.
            ("set_at startup", dict(set_at="startup")),
            ("set_at runtime", dict(set_at="runtime")),
            ("set_at startup and runtime", dict(set_at=["startup", "runtime"])),
            ("set_at cluster", dict(set_at="cluster", omit_in_ftdc=False)),
            # server parameter with storage and optional fields.
            (
                "storage with optional fields",
                dict(default=42, on_update="buzz", validator=FULL_VALIDATOR),
            ),
            # Cluster server parameter with storage.
            (
                "cluster storage",
                dict(
                    set_at="cluster",
                    cpp_vartype="bazStorage",
                    on_update="buzz",
                    omit_in_ftdc=False,
                    validator=FULL_VALIDATOR,
                ),
            ),
            # Bound setting with arbitrary expression default and validators.
            (
                "expression default and validators",
                dict(
                    default=dict(expr="kDefaultValue"),
                    validator=dict(
                        gte=dict(expr="kMinimumValue", is_constexpr=True),
                        lte=dict(expr="kMaximumValue", is_constexpr=False),
                        gt=0,
                        lt=255,
                    ),
                ),
            ),
            # Specialized SCPs.
            ("cpp_class name", dict(cpp_varname=None, cpp_class="baz")),
            ("cpp_class mapping", dict(cpp_varname=None, cpp_class=dict(name="baz"))),
            (
                "cpp_class with every option",
                dict(
                    cpp_varname=None,
                    cpp_class=dict(
                        name="baz",
                        data="bling",
                        override_set=True,
                        override_ctor=False,
                        override_validate=True,
                    ),
                ),
            ),
            (
                "cpp_class with condition, redact, test_only and deprecated_name",
                dict(
                    cpp_varname=None,
                    cpp_class="baz",
                    condition=dict(expr="true"),
                    redact=True,
                    test_only=True,
                    deprecated_name="bling",
                ),
            ),
            (
                "cluster cpp_class with omit_in_ftdc",
                dict(
                    set_at="cluster",
                    cpp_varname=None,
                    cpp_class=dict(name="baz", override_validate=True),
                    condition=dict(expr="true"),
                    redact=True,
                    omit_in_ftdc=True,
                    test_only=True,
                    deprecated_name="bling",
                ),
            ),
            # Default without data.
            ("cpp_class with a default", dict(cpp_varname=None, cpp_class="baz", default="blong")),
        ]
        for why, overrides in cases:
            with self.subTest(why):
                self.assert_bind(server_parameter(**overrides))

    def test_server_parameter_negative(self) -> None:
        """Negative server parameter test cases."""
        cases: list[tuple[str, dict[str, Any], str]] = [
            (
                "invalid set_at",
                dict(set_at="shutdown"),
                idl.errors.ERROR_ID_BAD_SETAT_SPECIFIER,
            ),
            (
                "specialized mixed with bound storage",
                dict(cpp_class="baz", cpp_varname="bling"),
                idl.errors.ERROR_ID_SERVER_PARAMETER_INVALID_ATTR,
            ),
            (
                "startup with omit_in_ftdc=true",
                dict(set_at="startup", omit_in_ftdc=True),
                idl.errors.ERROR_ID_SERVER_PARAMETER_INVALID_ATTR,
            ),
            (
                "startup with omit_in_ftdc=false",
                dict(set_at="startup", omit_in_ftdc=False),
                idl.errors.ERROR_ID_SERVER_PARAMETER_INVALID_ATTR,
            ),
            (
                "runtime with omit_in_ftdc=true",
                dict(set_at="runtime", omit_in_ftdc=True),
                idl.errors.ERROR_ID_SERVER_PARAMETER_INVALID_ATTR,
            ),
            (
                "runtime with omit_in_ftdc=false",
                dict(set_at="runtime", omit_in_ftdc=False),
                idl.errors.ERROR_ID_SERVER_PARAMETER_INVALID_ATTR,
            ),
            (
                "cluster with omit_in_ftdc unspecified",
                dict(
                    set_at="cluster",
                    cpp_vartype="bazStorage",
                    on_update="buzz",
                    validator=FULL_VALIDATOR,
                ),
                idl.errors.ERROR_ID_SERVER_PARAMETER_REQUIRED_ATTR,
            ),
        ]
        for why, overrides, error_id in cases:
            with self.subTest(why):
                self.assert_bind_fail(server_parameter(**overrides), error_id)

    def test_server_parameter_annotations_positive(self) -> None:
        """Positive server parameter annotations test cases."""
        cases: list[tuple[str, dict[str, Any]]] = [
            (
                "cpp_varname and simple annotations",
                dict(
                    annotations=dict(
                        query_knob=dict(wire_name="fooWire", applicability="queryShape")
                    )
                ),
            ),
            (
                "cpp_class and annotations",
                dict(
                    cpp_varname=None,
                    cpp_class="baz",
                    annotations=dict(query_knob=dict(wire_name="fooWire")),
                ),
            ),
            (
                "annotations with nested mapping (fcv sub-block)",
                dict(
                    annotations=dict(
                        query_knob=dict(
                            wire_name="fooWire",
                            applicability="queryShape",
                            fcv=dict(min="9.0"),
                        )
                    )
                ),
            ),
            (
                "multiple annotation keys",
                dict(
                    annotations=dict(
                        query_knob=dict(wire_name="fooWire"),
                        security=dict(audit=True),
                    )
                ),
            ),
        ]
        for why, overrides in cases:
            with self.subTest(why):
                self.assert_bind(server_parameter(**overrides))


class TestServerParametersImport(testcase.IDLTestcase):
    """Test how the server_parameters plugin interacts with imports."""

    def test_import_drops_server_parameters(self) -> None:
        """Imported files' server parameters are not merged into the root spec."""
        parsed_doc = self._parse(
            dedent("""
            imports:
                - "params.idl"

            global:
                cpp_namespace: 'mongo'
            """),
            testcase.DictionaryImportResolver(
                {"params.idl": server_parameter(entry_name="importedParam")}
            ),
        )

        self._assert_parse(doc_str="", parsed_doc=parsed_doc)
        assert parsed_doc.spec is not None  # Checked by _assert_parse.
        self.assertEqual(idl.plugins.server_parameters.model.entries(parsed_doc.spec).params, [])


class TestServerParametersGenerator(testcase.IDLTestcase):
    """Test the generator for the server_parameters plugin."""

    def generate(self, **overrides: object) -> tuple[str, str]:
        """Generate a parameter settable at startup and runtime, and return the header and source."""
        generating = dict(set_at=["startup", "runtime"], cpp_varname="testParameter") | overrides
        return self.assert_generate(self.view_test_common_types + server_parameter(**generating))

    def assert_parameter_generates(
        self,
        header: Sequence[str] = (),
        source: Sequence[str] = (),
        source_absent: Sequence[str] = (),
        **overrides: object,
    ) -> None:
        """Generate `server_parameter(**overrides)` and check the strings in or not in each file."""
        generated_header, generated_source = self.generate(**overrides)
        self.assertStringsInFile(generated_header, header)
        self.assertStringsInFile(generated_source, source)
        for text in source_absent:
            self.assertStringNotInFile(generated_source, text)

    def test_server_parameter_constant_name(self) -> None:
        """Test generation of constants of server parameter names."""
        self.assert_parameter_generates(
            entry_name="testServerParameter",
            header=[
                'constexpr inline std::string_view kTestServerParameterName = "testServerParameter";'
            ],
        )

    def test_server_parameter_annotations_generates_set_call(self) -> None:
        """Test generation of setAnnotations call for annotated server parameter."""
        self.assert_parameter_generates(
            annotations=dict(query_knob=dict(wire_name="testWire", applicability="queryShape")),
            source=[
                # The BSON builder lambda.
                "kAnnotations",
                "BSONObjBuilder builder",
                '"query_knob"',
                '"wire_name"',
                '"testWire"',
                '"applicability"',
                '"queryShape"',
                # The setAnnotations call.
                "setAnnotations(kAnnotations)",
            ],
        )

    def test_server_parameter_no_annotations_no_set_call(self) -> None:
        """Test that server parameter without annotations does not generate setAnnotations."""
        self.assert_parameter_generates(source_absent=["setAnnotations", "kAnnotations"])

    def test_server_parameter_nested_annotations_bson(self) -> None:
        """Test nested annotation values produce correct nested BSON output."""
        self.assert_parameter_generates(
            annotations=dict(
                query_knob=dict(
                    wire_name="testNestedWire", applicability="queryShape", fcv=dict(min="9.0")
                )
            ),
            source=[
                # The nested BSON structure.
                "kAnnotations",
                "subobjStart",
                '"fcv"',
                '"min"',
                '"9.0"',
                # The setAnnotations call.
                "setAnnotations(kAnnotations)",
            ],
        )

    def test_server_parameter_annotations_mixed_types_bson(self) -> None:
        """Test annotation values of different YAML types produce correct BSON output."""
        self.assert_parameter_generates(
            annotations=dict(
                query_knob=dict(
                    wire_name="testMixedWire",
                    pqs_settable=True,
                    max_retries=3,
                    applicability=["queryShape", "opCtx"],
                )
            ),
            source=[
                # A string value.
                '"testMixedWire"',
                # A boolean value appended.
                'append("pqs_settable", true)',
                # An integer value appended.
                'append("max_retries", 3)',
                # An array value.
                "subarrayStart",
                '"queryShape"',
                '"opCtx"',
                # The setAnnotations call.
                "setAnnotations(kAnnotations)",
            ],
        )

    def test_server_parameter_annotations_rejects_unquoted_date(self) -> None:
        """YAML auto-coerces unquoted dates to datetime.date; the generator must reject them."""
        with self.assertRaises(ValueError):
            self.generate(annotations=dict(wire_name=Raw("2026-04-14")))

    def test_server_parameter_annotations_accepts_quoted_date(self) -> None:
        """A quoted date stays a string and flows through as a C++ string literal."""
        self.assert_parameter_generates(
            annotations=dict(wire_name="2026-04-14"),
            source=['"2026-04-14"', "setAnnotations(kAnnotations)"],
        )


class TestAnnotationsGenerator(testcase.IDLTestcase):
    """Direct unit tests for the _gen_annotations_* helpers of the server parameter generator plugin."""

    def _emit(self, key: str | None, value: object, depth: int = 0) -> str:
        """Run _gen_annotations_elem on a fresh writer and return the generated text."""
        stream = io.StringIO()
        source_writer = idl.generator._CppSourceFileWriter(
            idl.writer.IndentedTextWriter(stream), target_arch=""
        )
        idl.plugins.server_parameters.stages._gen_annotations_elem(
            source_writer, "builder", key, value, depth=depth
        )
        return stream.getvalue()

    def test_scalar_string_keyed(self):
        self.assertEqual(self._emit('"k"', "hello"), 'builder.append("k", "hello");\n')

    def test_scalar_string_unkeyed(self):
        self.assertEqual(self._emit(None, "hello"), 'builder.append("hello");\n')

    def test_scalar_bool_true(self):
        self.assertEqual(self._emit('"k"', True), 'builder.append("k", true);\n')

    def test_scalar_bool_false(self):
        self.assertEqual(self._emit('"k"', False), 'builder.append("k", false);\n')

    def test_scalar_int(self):
        self.assertEqual(self._emit('"k"', 3), 'builder.append("k", 3);\n')

    def test_scalar_float(self):
        self.assertEqual(self._emit('"k"', 3.25), 'builder.append("k", 3.25);\n')

    def test_null_keyed(self):
        self.assertEqual(self._emit('"k"', None), 'builder.appendNull("k");\n')

    def test_null_unkeyed(self):
        self.assertEqual(self._emit(None, None), "builder.appendNull();\n")

    def test_empty_dict(self):
        expected = dedent("""\
            {
                BSONObjBuilder sub0(builder.subobjStart("k"));
            }
            """)
        self.assertEqual(self._emit('"k"', {}), expected)

    def test_flat_dict(self):
        expected = dedent("""\
            {
                BSONObjBuilder sub0(builder.subobjStart("k"));
                sub0.append("a", 1);
            }
            """)
        self.assertEqual(self._emit('"k"', {"a": 1}), expected)

    def test_nested_dict_depth_counter(self):
        # Depth increments so nested sub-builder names don't collide.
        expected = dedent("""\
            {
                BSONObjBuilder sub0(builder.subobjStart("root"));
                {
                    BSONObjBuilder sub1(sub0.subobjStart("outer"));
                    sub1.append("inner", 1);
                }
            }
            """)
        self.assertEqual(self._emit('"root"', {"outer": {"inner": 1}}), expected)

    def test_empty_list(self):
        expected = dedent("""\
            {
                BSONArrayBuilder arr0(builder.subarrayStart("k"));
            }
            """)
        self.assertEqual(self._emit('"k"', []), expected)

    def test_flat_list(self):
        expected = dedent("""\
            {
                BSONArrayBuilder arr0(builder.subarrayStart("k"));
                arr0.append(1);
                arr0.append(2);
            }
            """)
        self.assertEqual(self._emit('"k"', [1, 2]), expected)

    def test_list_of_dicts(self):
        # Items inside a list use the unkeyed subobjStart form and advance depth.
        expected = dedent("""\
            {
                BSONArrayBuilder arr0(builder.subarrayStart("k"));
                {
                    BSONObjBuilder sub1(arr0.subobjStart());
                    sub1.append("a", 1);
                }
                {
                    BSONObjBuilder sub1(arr0.subobjStart());
                    sub1.append("b", 2);
                }
            }
            """)
        self.assertEqual(self._emit('"k"', [{"a": 1}, {"b": 2}]), expected)

    def test_scalar_rejects_date(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', datetime.date(2026, 4, 14))

    def test_scalar_rejects_datetime(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', datetime.datetime(2026, 4, 14, 10, 30))

    def test_scalar_rejects_nan(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', float("nan"))

    def test_scalar_rejects_positive_inf(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', float("inf"))

    def test_scalar_rejects_negative_inf(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', float("-inf"))

    def test_scalar_rejects_bytes(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', b"hello")

    def test_scalar_rejects_set(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', {"a", "b"})


class TestServerParametersPlugin(testcase.IDLTestcase):
    """Test the stage methods of the server_parameters plugin that are not parse, bind or generate."""

    def test_has_mod_visibility_method(self) -> None:
        """Only a bound server parameter carrying a module tag makes the plugin report one."""
        plugin = idl.plugins.registry.get_plugin("server_parameters")

        self.assertFalse(plugin.has_mod_visibility(self.assert_bind(server_parameter())))
        self.assertTrue(
            plugin.has_mod_visibility(self.assert_bind(server_parameter(mod_visibility="private")))
        )
