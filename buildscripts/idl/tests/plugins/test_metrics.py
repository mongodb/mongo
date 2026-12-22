#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Test the metrics plugin: its parser, its naming policy, and its validation pass."""

import os
import textwrap
import unittest
from pathlib import Path
from typing import Any

import yaml
from jsonschema import Draft202012Validator

from .. import testcase
from ..context import idl
from .idl_documents import Raw, entry_builder

_METRICS_ERROR_ID = idl.errors.ERROR_ID_INVALID_DOCUMENT

_DEFERRED_ERROR_SUBSTR = "not supported by the metrics framework yet"

_METRICS_SECTIONS_DOC = textwrap.dedent("""
global:
    cpp_namespace: "mongo::observability"
metrics_section:
    opcounters:
        description: "opcounters metrics"
        include_by_default: true
""")

_METRICS_STRUCTS_M_DOC = textwrap.dedent("""
global:
    cpp_namespace: "mongo::observability"
metrics_structs:
    M:
        description: "M"
        fields:
            total:
                description: "Total"
                kind: counter
                cpp_type: int64_t
""")

_GATES_DOC = textwrap.dedent("""
gates:
    otelMetrics:
        description: "OTel metrics pipeline is enabled."
        flag: featureFlagOtelMetrics
""")


def _bar(name: str = "bar", **extra: Any) -> dict[str, Any]:
    """A fields mapping holding the base leaf field (under `name`), with per-test options."""
    field = dict(description="bar", kind="counter", cpp_type="int64_t")
    field.update(extra)
    return {name: field}


def _make_duplicate_struct() -> idl.plugins.metrics.model.MetricsStruct:
    duplicate = idl.plugins.metrics.model.MetricsStruct("unknown", 0, 0)
    duplicate.name = "ConnectionMetrics"
    return duplicate


def _make_duplicate_section() -> idl.plugins.metrics.model.MetricsSection:
    duplicate = idl.plugins.metrics.model.MetricsSection("unknown", 0, 0)
    duplicate.name = "opcounters"
    return duplicate


# Cases below only list what differs from this entry. Pass `fields=` to replace the fields;
# `None` drops a field from the rendered document.
leaf_struct = entry_builder("metrics_structs", "Foo", description="foo", fields=_bar())

fragment = entry_builder(
    "metrics",
    "opcounters",
    description="Opcounters metrics",
    fields=_bar(name="query", description="Query opcounter"),
)


class MetricsTestcase(testcase.IDLTestcase):
    """Metrics tests, over the base harness's `file_name` and `error_substr` parameters.

    The naming policy needs to control the parsed file's name, and the assertions carry text,
    so every helper delegates to the base with those parameters. The parse and bind helpers
    also return the parsed spec, since the metrics tests read their entries off the parsed
    spec after the bind-stage propagation and validation ran.
    """

    def assert_metrics_parse(
        self,
        doc_str: str,
        file_name: str,
        resolver: idl.parser.ImportResolverBase = testcase.NothingImportResolver(),
    ) -> idl.syntax.IDLSpec:
        """Assert a document parses without errors and return its spec."""
        parsed_doc = self.assert_parse(doc_str, resolver=resolver, file_name=file_name)
        return parsed_doc.get_spec()

    def assert_metrics_bind(
        self,
        doc_str: str,
        file_name: str,
        resolver: idl.parser.ImportResolverBase = testcase.NothingImportResolver(),
    ) -> idl.syntax.IDLSpec:
        """Assert a document parses and binds without errors and return its parsed spec."""
        parsed_doc = self.assert_parse(doc_str, resolver=resolver, file_name=file_name)
        bound_doc = idl.binder.bind(parsed_doc.get_spec())
        self.assertIsNone(
            bound_doc.errors,
            "Expected no binder errors\nFor document:\n%s\nReceived errors:\n\n%s"
            % (doc_str, testcase.errors_to_str(bound_doc.errors)),
        )
        return parsed_doc.get_spec()

    def assert_metrics_parse_fail(
        self,
        doc_str: str,
        file_name: str,
        error_id: str = _METRICS_ERROR_ID,
        error_substr: str | None = None,
        multiple: bool = False,
        resolver: idl.parser.ImportResolverBase = testcase.NothingImportResolver(),
    ) -> None:
        """Assert a document fails to parse with one error (or more with `multiple`)."""
        self.assert_parse_fail(
            doc_str,
            error_id,
            multiple=multiple,
            resolver=resolver,
            file_name=file_name,
            error_substr=error_substr,
        )

    def assert_metrics_bind_fail(
        self,
        doc_str: str,
        file_name: str,
        error_id: str = _METRICS_ERROR_ID,
        error_substr: str | None = None,
        multiple: bool = False,
        resolver: idl.parser.ImportResolverBase = testcase.NothingImportResolver(),
    ) -> None:
        """Assert a document parses but fails to bind with one error (or more with `multiple`)."""
        self.assert_bind_fail(
            doc_str,
            error_id,
            multiple=multiple,
            resolver=resolver,
            file_name=file_name,
            error_substr=error_substr,
        )


class TestMetricsParser(MetricsTestcase):
    """Test the parser for the metrics plugin."""

    def test_parse_metrics_section(self) -> None:
        """Test parsing a metrics_section block."""
        spec = self.assert_metrics_bind(_METRICS_SECTIONS_DOC, file_name="metrics_sections.idl")

        sections = idl.plugins.metrics.model.entries(spec).sections
        self.assertEqual(len(sections), 1)
        section = sections[0]
        self.assertEqual(section.name, "opcounters")
        self.assertEqual(section.description, "opcounters metrics")
        self.assertTrue(section.include_by_default)
        self.assertEqual(section.cpp_namespace, "mongo::observability")

    def test_parse_metrics_struct(self) -> None:
        """Test parsing a metrics_structs block with a leaf, a group, and a mount."""
        spec = self.assert_metrics_bind(
            textwrap.dedent("""
            global:
                cpp_namespace: "mongo::observability"
            metrics_structs:
                ConnectionMetrics:
                    description: "Connection metrics"
                    fields:
                        total:
                            description: "Total connections"
                            kind: counter
                            cpp_type: int64_t
                        pool:
                            description: "Connection pool metrics"
                            fields:
                                in_use:
                                    description: "In-use connections"
                                    kind: gauge
                                    cpp_type: int64_t
                        sessions:
                            description: "Session metrics"
                            struct_type: SessionMetrics
            """),
            file_name="metrics_test_metrics.idl",
        )

        metrics_structs = idl.plugins.metrics.model.entries(spec).structs
        self.assertEqual(len(metrics_structs), 1)
        metrics_struct = metrics_structs[0]
        self.assertEqual(metrics_struct.name, "ConnectionMetrics")
        self.assertEqual(metrics_struct.description, "Connection metrics")
        self.assertEqual(metrics_struct.cpp_namespace, "mongo::observability")

        fields = metrics_struct.fields
        assert fields is not None  # Parsed above.
        self.assertEqual([field.name for field in fields], ["total", "pool", "sessions"])

        total = fields[0]
        self.assertEqual(total.kind, "counter")
        self.assertEqual(total.cpp_type, "int64_t")
        self.assertIsNone(total.struct_type)
        self.assertIsNone(total.fields)
        self.assertEqual(total.export, {"server_status": True, "ftdc": True, "otel": True})

        pool = fields[1]
        self.assertIsNone(pool.kind)
        assert pool.fields is not None  # Parsed above.
        self.assertEqual([child.name for child in pool.fields], ["in_use"])
        self.assertEqual(pool.fields[0].kind, "gauge")

        sessions = fields[2]
        self.assertEqual(sessions.struct_type, "SessionMetrics")
        self.assertIsNone(sessions.kind)

    def test_parse_metrics_fragment_forms(self) -> None:
        """Parse the three fragment forms: fields, a child named struct_type, and a root mount."""
        with self.subTest("fields form"):
            spec = self.assert_metrics_parse(
                fragment(
                    fields=dict(
                        query=dict(
                            description="Query opcounter", kind="counter", cpp_type="int64_t"
                        ),
                        sessions=dict(description="Session metrics", struct_type="SessionMetrics"),
                    )
                ),
                file_name="metrics_test_metrics.idl",
            )

            fragments = idl.plugins.metrics.model.entries(spec).fragments
            self.assertEqual(len(fragments), 1)
            parsed_fragment = fragments[0]
            self.assertEqual(parsed_fragment.section_root, "opcounters")
            self.assertEqual(parsed_fragment.description, "Opcounters metrics")
            nodes = parsed_fragment.nodes
            assert nodes is not None  # Parsed above.
            self.assertEqual([node.name for node in nodes], ["query", "sessions"])
            self.assertEqual(nodes[0].kind, "counter")
            self.assertEqual(nodes[0].cpp_type, "int64_t")
            self.assertEqual(nodes[1].struct_type, "SessionMetrics")

        with self.subTest("child named struct_type is a child, not a mount"):
            spec = self.assert_metrics_parse(
                fragment(
                    fields=_bar(
                        name="struct_type",
                        description="A child metric that happens to be named struct_type",
                    )
                ),
                file_name="metrics_test_metrics.idl",
            )

            fragments = idl.plugins.metrics.model.entries(spec).fragments
            self.assertEqual(len(fragments), 1)
            nodes = fragments[0].nodes
            assert nodes is not None  # Parsed above.
            self.assertEqual(len(nodes), 1)
            self.assertEqual(nodes[0].name, "struct_type")
            self.assertIsNone(nodes[0].struct_type)
            self.assertEqual(nodes[0].kind, "counter")

        with self.subTest("root mount"):
            spec = self.assert_metrics_parse(
                fragment(struct_type="OpCountersStats", fields=None),
                file_name="metrics_test_metrics.idl",
            )

            fragments = idl.plugins.metrics.model.entries(spec).fragments
            self.assertEqual(len(fragments), 1)
            self.assertEqual(fragments[0].section_root, "opcounters")
            nodes = fragments[0].nodes
            assert nodes is not None  # Parsed above.
            self.assertEqual(len(nodes), 1)
            self.assertEqual(nodes[0].name, "opcounters")
            self.assertEqual(nodes[0].description, "Opcounters metrics")
            self.assertEqual(nodes[0].struct_type, "OpCountersStats")

    def test_parse_metrics_deferred(self) -> None:
        """Deferred metrics options and blocks report the standard deferral error."""
        cases: list[tuple[str, str, str]] = [
            (
                "option on a leaf field",
                leaf_struct(fields=_bar(when=dict(gates=["someGate"]))),
                _DEFERRED_ERROR_SUBSTR,
            ),
            ("top-level gates block", _GATES_DOC, _DEFERRED_ERROR_SUBSTR),
            (
                "option on a root-level mount",
                fragment(struct_type="OpCountersStats", when=dict(gte="8.3.0")),
                _DEFERRED_ERROR_SUBSTR,
            ),
            (
                "option at a fields-bearing section root",
                fragment(when=dict(gte="8.3.0")),
                _DEFERRED_ERROR_SUBSTR,
            ),
            (
                "option on a metrics_structs entry",
                leaf_struct(when=dict(gte="8.3.0")),
                _DEFERRED_ERROR_SUBSTR,
            ),
            (
                "option on a nested group child",
                leaf_struct(
                    fields=dict(
                        pool=dict(
                            description="pool",
                            fields=_bar(when=dict(gte="8.3.0")),
                        ),
                    )
                ),
                _DEFERRED_ERROR_SUBSTR,
            ),
            (
                "otel export configured as a mapping (family-only)",
                leaf_struct(fields=_bar(export=dict(otel=dict(model="attributes")))),
                "not supported yet (model is family-only)",
            ),
        ]
        for why, doc, substr in cases:
            with self.subTest(why):
                self.assert_metrics_parse_fail(
                    doc, file_name="metrics_test_metrics.idl", error_substr=substr
                )

        with self.subTest("gates block in a mis-named file reports the deferral"):
            self.assert_metrics_parse_fail(
                _GATES_DOC,
                file_name="foo.idl",
                error_substr=_DEFERRED_ERROR_SUBSTR,
            )

        # An unknown key next to a deferred option is reported too, not swallowed by the
        # deferred-option short circuit: both errors appear.
        with self.subTest("unknown key next to a deferred option"):
            parsed_doc = self._parse(
                leaf_struct(fields=_bar(when=dict(gte="8.3.0"), bogus=True)),
                testcase.NothingImportResolver(),
                "metrics_test_metrics.idl",
            )
            assert parsed_doc.errors is not None  # The deferral is expected below.
            self.assertEqual(parsed_doc.errors.count(), 2)
            for substr in (
                _DEFERRED_ERROR_SUBSTR,
                "Unknown IDL node 'bogus' for YAML entity 'bar'",
            ):
                self.assertTrue(
                    any(substr in line for line in parsed_doc.errors.to_list()),
                    "Expected error text '%s' but received only errors:\n\n%s"
                    % (substr, testcase.errors_to_str(parsed_doc.errors)),
                )

    def test_parse_metrics_rejected(self) -> None:
        """Malformed metrics documents are rejected with one descriptive error each."""
        parse_cases: list[tuple[str, str, str, str | None, str | None]] = [
            (
                "fields-bearing fragment root without description",
                "metrics_test_metrics.idl",
                fragment(
                    fields=_bar(name="query", description="Query opcounter"), description=None
                ),
                idl.errors.ERROR_ID_MISSING_REQUIRED_FIELD,
                "IDL node 'opcounters' is missing required scalar 'description'",
            ),
            (
                "section root without a fields mapping",
                "metrics_test_metrics.idl",
                # A bare child (no 'fields' key) lands as a root mapping without fields.
                fragment(fields=None, query=dict(description="Query opcounter")),
                None,
                "must carry a 'fields' mapping",
            ),
            (
                "unknown option at a section root",
                "metrics_test_metrics.idl",
                fragment(bogus_option=True),
                idl.errors.ERROR_ID_UNKNOWN_NODE,
                None,
            ),
            (
                "leaf option at a section root",
                "metrics_test_metrics.idl",
                fragment(version="1.0"),
                idl.errors.ERROR_ID_UNKNOWN_NODE,
                None,
            ),
            (
                "unknown key on a mount-form root",
                "metrics_test_metrics.idl",
                fragment(struct_type="OpCountersStats", bogus_option=True),
                idl.errors.ERROR_ID_UNKNOWN_NODE,
                None,
            ),
            (
                "unknown key in an export mapping",
                "metrics_test_metrics.idl",
                leaf_struct(fields=_bar(export=dict(bogus=True))),
                idl.errors.ERROR_ID_UNKNOWN_NODE,
                None,
            ),
            (
                "bool struct_type is not a mount",
                "metrics_test_metrics.idl",
                fragment(struct_type=True, fields=None),
                None,
                "must carry a 'fields' mapping",
            ),
            (
                "null struct_type is not a mount",
                "metrics_test_metrics.idl",
                fragment(struct_type=Raw("null"), fields=None),
                None,
                "must carry a 'fields' mapping",
            ),
            (
                "duplicate keys at a section root",
                "metrics_test_metrics.idl",
                textwrap.dedent("""
                metrics:
                    opcounters:
                        description: "Opcounters metrics"
                        fields:
                            query:
                                description: "Query opcounter"
                                kind: counter
                                cpp_type: int64_t
                        fields:
                            insert:
                                description: "Insert opcounter"
                                kind: counter
                                cpp_type: int64_t
                """),
                idl.errors.ERROR_ID_DUPLICATE_NODE,
                None,
            ),
            (
                "duplicate keys in a fields mapping",
                "metrics_test_metrics.idl",
                textwrap.dedent("""
                metrics_structs:
                    Foo:
                        description: foo
                        fields:
                            total:
                                description: "First"
                                kind: counter
                                cpp_type: int64_t
                            total:
                                description: "Second"
                                kind: gauge
                                cpp_type: double
                                cpp_name: otherTotal
                """),
                idl.errors.ERROR_ID_DUPLICATE_NODE,
                None,
            ),
            (
                "duplicate keys in an export mapping",
                "metrics_test_metrics.idl",
                textwrap.dedent("""
                metrics_structs:
                    Foo:
                        description: foo
                        fields:
                            bar:
                                description: bar
                                kind: counter
                                cpp_type: int64_t
                                export:
                                    otel: true
                                    otel: false
                """),
                idl.errors.ERROR_ID_DUPLICATE_NODE,
                None,
            ),
            (
                "duplicate metrics_structs names",
                "metrics_test_metrics.idl",
                textwrap.dedent("""
                metrics_structs:
                    ConnectionMetrics:
                        description: "First definition"
                        fields:
                            total:
                                description: "Total connections"
                                kind: counter
                                cpp_type: int64_t
                    ConnectionMetrics:
                        description: "Second definition"
                        fields:
                            total:
                                description: "Total connections"
                                kind: counter
                                cpp_type: int64_t
                """),
                None,
                "Duplicate metrics struct",
            ),
            (
                "include_by_default as a mapping",
                "metrics_sections.idl",
                textwrap.dedent("""
                metrics_section:
                    opcounters:
                        description: "opcounters metrics"
                        include_by_default:
                            nested: true
                """),
                idl.errors.ERROR_ID_IS_NODE_TYPE,
                None,
            ),
            (
                "duplicate metrics_section names",
                "metrics_sections.idl",
                textwrap.dedent("""
                metrics_section:
                    opcounters:
                        description: "First definition"
                        include_by_default: true
                    opcounters:
                        description: "Second definition"
                        include_by_default: false
                """),
                None,
                "Duplicate metrics section",
            ),
        ]
        for why, file_name, doc, error_id, substr in parse_cases:
            with self.subTest(why):
                self.assert_metrics_parse_fail(
                    doc,
                    file_name=file_name,
                    error_id=error_id if error_id is not None else _METRICS_ERROR_ID,
                    error_substr=substr,
                )

        # This one is a bind-time rejection: fragment roots collide only after both parse.
        bind_cases: list[tuple[str, str, str]] = [
            (
                "duplicate fragment section roots",
                textwrap.dedent("""
                metrics:
                    opcounters:
                        description: "First"
                        fields:
                            query:
                                description: "Query opcounter"
                                kind: counter
                                cpp_type: int64_t
                    opcounters:
                        description: "Second"
                        fields:
                            insert:
                                description: "Insert opcounter"
                                kind: counter
                                cpp_type: int64_t
                """),
                "Duplicate metrics fragment section root found for 'opcounters'",
            ),
            (
                "two fragment roots deriving the same struct name",
                textwrap.dedent("""
                metrics:
                    op_counters:
                        description: "First"
                        fields:
                            query:
                                description: "Query opcounter"
                                kind: counter
                                cpp_type: int64_t
                    opCounters:
                        description: "Second"
                        fields:
                            insert:
                                description: "Insert opcounter"
                                kind: counter
                                cpp_type: int64_t
                """),
                "Duplicate metrics fragment-derived struct found for 'OpCountersMetrics'",
            ),
        ]
        for why, doc, substr in bind_cases:
            with self.subTest(why):
                self.assert_metrics_bind_fail(
                    doc, file_name="metrics_test_metrics.idl", error_substr=substr
                )

        # The registry-file policy: a metrics_section block outside metrics_sections.idl.
        with self.subTest("metrics_section outside the framework registry"):
            self.assert_metrics_parse_fail(
                textwrap.dedent("""
                metrics_section:
                    opcounters:
                        description: "opcounters metrics"
                        include_by_default: true
                """),
                file_name="metrics_test_metrics.idl",
                error_substr="metrics_section blocks may only be declared in metrics_sections.idl",
            )

        # "The duplicate is not appended" is pinned by driving the plugin model directly.
        with self.subTest("structs"):
            metrics_entries = idl.plugins.metrics.model.MetricsEntries()
            ctxt = idl.errors.ParserContext("unknown", idl.errors.ParserErrorCollection())
            idl.plugins.metrics.stages._add_metrics_struct(
                metrics_entries, ctxt, _make_duplicate_struct()
            )
            idl.plugins.metrics.stages._add_metrics_struct(
                metrics_entries, ctxt, _make_duplicate_struct()
            )
            self.assertEqual(len(metrics_entries.structs), 1)

        with self.subTest("sections"):
            metrics_entries = idl.plugins.metrics.model.MetricsEntries()
            ctxt = idl.errors.ParserContext("unknown", idl.errors.ParserErrorCollection())
            idl.plugins.metrics.stages._add_metrics_section(
                metrics_entries, ctxt, _make_duplicate_section()
            )
            idl.plugins.metrics.stages._add_metrics_section(
                metrics_entries, ctxt, _make_duplicate_section()
            )
            self.assertEqual(len(metrics_entries.sections), 1)

    def test_parse_metrics_bucket_literals(self) -> None:
        """Bucket boundaries parse exactly or are rejected, per the numeric grammar.

        Integer literals parse exactly at any magnitude; decimal and exponential floats go
        through float(); Python-only forms are not numbers at all.
        """
        not_numbers = ('"a"', "1_0", "inf", "nan")
        unrenderable = (
            "1e309",
            "-1e309",
            "9223372036854775808",
            "-9223372036854775809",
            "9007199254740993.0",
            "-9007199254740993.0",
            "1" + "0" * 400,
        )
        for value in not_numbers:
            with self.subTest("not a number", value=value):
                self.assert_metrics_parse_fail(
                    leaf_struct(fields=_bar(kind="atomic_histogram", buckets=[Raw(value)])),
                    file_name="metrics_test_metrics.idl",
                    error_id=idl.errors.ERROR_ID_VALUE_NOT_NUMERIC,
                )
        for value in unrenderable:
            with self.subTest("unrenderable", value=value):
                self.assert_metrics_bind_fail(
                    leaf_struct(fields=_bar(kind="atomic_histogram", buckets=[Raw(value)])),
                    file_name="metrics_test_metrics.idl",
                    error_substr="cannot render losslessly",
                )
        with self.subTest("exact signed 64-bit edges"):
            self.assert_metrics_bind(
                leaf_struct(
                    fields=_bar(
                        kind="histogram", buckets=[-9223372036854775808, 9223372036854775807]
                    )
                ),
                file_name="metrics_test_metrics.idl",
            )

    def test_parse_metrics_file_name(self) -> None:
        """Metrics blocks are only accepted in a `<lowercase_identifier>_metrics.idl` file."""
        # A metrics block in an ordinary `.idl` file is rejected, once, on the first block.
        with self.subTest("ordinary .idl file"):
            self.assert_metrics_parse_fail(
                _METRICS_STRUCTS_M_DOC,
                file_name="foo.idl",
                error_substr="metrics definitions must be declared in a file named "
                "*_metrics.idl",
            )
        with self.subTest("first block only"):
            self.assert_metrics_parse_fail(
                _METRICS_STRUCTS_M_DOC + fragment(struct_type="OpCountersStats", fields=None),
                file_name="foo.idl",
                error_substr="metrics definitions must be declared in a file named *_metrics.idl",
            )

        # The same body under a `*_metrics.idl` name parses.
        self.assert_metrics_parse(_METRICS_STRUCTS_M_DOC, file_name="foo_metrics.idl")

        # The framework-owned registry is allowlisted even though it is not `*_metrics.idl`, for
        # every block, not just metrics_section.
        self.assert_metrics_parse(_METRICS_SECTIONS_DOC, file_name="metrics_sections.idl")
        self.assert_metrics_parse(_METRICS_STRUCTS_M_DOC, file_name="metrics_sections.idl")

        # The stem becomes a C++ namespace, so it must be a lowercase identifier.
        for bad_stem in ("my-file_metrics.idl", "MyFeature_metrics.idl"):
            with self.subTest("bad stem", stem=bad_stem):
                self.assert_metrics_parse_fail(
                    _METRICS_STRUCTS_M_DOC,
                    file_name=bad_stem,
                    error_substr="cannot name the namespace",
                )

        # A scalar-valued metrics block never reaches the plugin's parser, so only the
        # not-a-mapping error fires, whatever the file is named.
        for file_name in ("foo.idl", "foo_metrics.idl"):
            self.assert_metrics_parse_fail(
                "metrics: foo",
                file_name=file_name,
                error_id=idl.errors.ERROR_ID_IS_NODE_TYPE,
            )

        # The policy also fires for a mis-named imported file, anchored in that file.
        with self.subTest("mis-named imported file"):
            resolver = testcase.DictionaryImportResolver({"structs.idl": _METRICS_STRUCTS_M_DOC})
            self.assert_metrics_parse_fail(
                textwrap.dedent("""
                imports:
                    - "structs.idl"
                global:
                    cpp_namespace: "mongo::observability"
                """),
                file_name="main.idl",
                error_substr="metrics definitions must be declared in a file named *_metrics.idl",
                resolver=resolver,
            )


class TestMetricsValidator(MetricsTestcase):
    """Test the plugin's bind-stage validation pass over the parsed metrics tree."""

    def test_validation_rules(self) -> None:
        """Each bind-stage validation rule reports its own descriptive error."""
        cases: list[tuple[str, str, str, str]] = [
            (
                "unknown kind",
                leaf_struct(fields=_bar(kind="bogus")),
                "metrics_test_metrics.idl",
                "has unknown kind 'bogus'",
            ),
            (
                "unknown cpp_type",
                leaf_struct(fields=_bar(cpp_type="Foo*")),
                "metrics_test_metrics.idl",
                "has unknown cpp_type 'Foo*'",
            ),
            (
                "kind and cpp_type mismatch",
                leaf_struct(fields=_bar(cpp_type="bool")),
                "metrics_test_metrics.idl",
                "with kind 'counter' does not support cpp_type 'bool'",
            ),
            (
                "unknown unit",
                leaf_struct(fields=_bar(unit="parsecs")),
                "metrics_test_metrics.idl",
                "has unknown unit 'parsecs'",
            ),
            (
                "reserved name as a member",
                leaf_struct(fields=_bar(cpp_name="appendTo")),
                "metrics_test_metrics.idl",
                "is reserved: generated metrics code declares that name",
            ),
            (
                "quoted key with a trailing newline",
                leaf_struct(fields=_bar(name=Raw('"total\\n"'))),
                "metrics_test_metrics.idl",
                "is not a valid identifier",
            ),
            (
                "histogram without buckets",
                leaf_struct(fields=_bar(kind="histogram")),
                "metrics_test_metrics.idl",
                "with kind 'histogram' requires 'buckets'",
            ),
            (
                "buckets on a non-histogram",
                leaf_struct(fields=_bar(buckets=[1])),
                "metrics_test_metrics.idl",
                "declares 'buckets', which is only allowed",
            ),
            (
                "buckets not sorted ascending",
                leaf_struct(fields=_bar(kind="histogram", buckets=[10, 5])),
                "metrics_test_metrics.idl",
                "after '10'; boundaries must be sorted strictly ascending",
            ),
            (
                "duplicate bucket boundaries",
                leaf_struct(fields=_bar(kind="histogram", buckets=[5, 5])),
                "metrics_test_metrics.idl",
                "after '5'; boundaries must be sorted strictly ascending",
            ),
            (
                "sibling member collision",
                leaf_struct(
                    fields={
                        **_bar(),
                        "other": dict(
                            description="other", kind="counter", cpp_type="int64_t", cpp_name="bar"
                        ),
                    }
                ),
                "metrics_test_metrics.idl",
                "collides with a sibling metrics member",
            ),
            (
                "cpp_name deriving a group's own type name",
                leaf_struct(
                    fields=dict(
                        pool=dict(
                            description="pool",
                            cpp_name="Pool",
                            fields=_bar(),
                        ),
                    )
                ),
                "metrics_test_metrics.idl",
                "Duplicate metrics type name found for 'Pool'",
            ),
            (
                "member name vs an enclosing group's derived type",
                leaf_struct(
                    fields={
                        **_bar(cpp_name="Pool"),
                        "pool": dict(
                            description="pool",
                            fields=dict(
                                inner=dict(description="in", kind="counter", cpp_type="int64_t")
                            ),
                        ),
                    }
                ),
                "metrics_test_metrics.idl",
                "Duplicate metrics type name found for 'Pool'",
            ),
            (
                "fragment-derived struct vs a declared struct",
                textwrap.dedent("""
                metrics_structs:
                    OpcountersMetrics:
                        description: "Declared first"
                        fields:
                            total:
                                description: "Total"
                                kind: counter
                                cpp_type: int64_t
                metrics:
                    opcounters:
                        description: "Opcounters metrics"
                        fields:
                            query:
                                description: "Query opcounter"
                                kind: counter
                                cpp_type: int64_t
                """),
                "metrics_test_metrics.idl",
                "Duplicate metrics fragment-derived struct found for 'OpcountersMetrics'",
            ),
            (
                "section constant collision",
                textwrap.dedent("""
                metrics_section:
                    a_b:
                        description: "First"
                        include_by_default: true
                    aB:
                        description: "Second"
                        include_by_default: true
                """),
                "metrics_sections.idl",
                "Duplicate metrics section constant found for 'kABSection'",
            ),
            (
                "section name that is not an identifier",
                textwrap.dedent("""
                metrics_section:
                    op-counters:
                        description: "Opcounters metrics"
                        include_by_default: true
                """),
                "metrics_sections.idl",
                "Metrics section name 'op-counters' is not a valid C++ identifier",
            ),
            (
                "fragment section root that is not an identifier",
                textwrap.dedent("""
                metrics:
                    op-counters:
                        description: "Opcounters metrics"
                        fields:
                            query:
                                description: "Query opcounter"
                                kind: counter
                                cpp_type: int64_t
                """),
                "metrics_test_metrics.idl",
                "is not a valid C++ identifier",
            ),
        ]
        for why, doc, file_name, substr in cases:
            with self.subTest(why):
                self.assert_metrics_bind_fail(doc, file_name=file_name, error_substr=substr)


class TestMetricsImports(MetricsTestcase):
    """Test how imported metrics files merge into the importing file's entries."""

    _imported_doc = textwrap.dedent("""
    global:
        cpp_namespace: "mongo::telemetry"
    metrics_structs:
        SessionMetrics:
            description: "Session metrics"
            fields:
                total:
                    description: "Total sessions"
                    kind: counter
                    cpp_type: int64_t
    """)

    _root_doc = textwrap.dedent("""
    imports:
        - "sessions_metrics.idl"
    global:
        cpp_namespace: "mongo::observability"
    metrics:
        root:
            description: "Root metrics"
            fields:
                sessions:
                    description: "Session metrics mount"
                    struct_type: SessionMetrics
    """)

    def test_imported_structs(self) -> None:
        """Imported metrics structs merge into the importing file, with collision rules."""
        resolver = testcase.DictionaryImportResolver({"sessions_metrics.idl": self._imported_doc})

        with self.subTest("imported struct merges as imported"):
            spec = self.assert_metrics_bind(
                self._root_doc, file_name="main_metrics.idl", resolver=resolver
            )

            structs = idl.plugins.metrics.model.entries(spec).structs
            self.assertEqual(len(structs), 1)
            self.assertEqual(structs[0].name, "SessionMetrics")
            self.assertTrue(structs[0].imported)
            # Propagation stamps the root file's globals onto the merged struct.
            self.assertEqual(structs[0].cpp_namespace, "mongo::observability")

        with self.subTest("local struct duplicating an import"):
            doc = textwrap.dedent("""
            imports:
                - "sessions_metrics.idl"
            global:
                cpp_namespace: "mongo::observability"
            metrics_structs:
                SessionMetrics:
                    description: "Local definition"
                    fields:
                        total:
                            description: "Total"
                            kind: counter
                            cpp_type: int64_t
            """)
            self.assert_metrics_bind_fail(
                doc,
                file_name="main_metrics.idl",
                error_substr="Duplicate metrics struct found for 'SessionMetrics'",
                resolver=resolver,
            )

        with self.subTest("fragment-derived struct duplicating an import"):
            doc = textwrap.dedent("""
            imports:
                - "sessions_metrics.idl"
            global:
                cpp_namespace: "mongo::observability"
            metrics:
                session:
                    description: "Session metrics"
                    fields:
                        total:
                            description: "Total"
                            kind: counter
                            cpp_type: int64_t
            """)
            self.assert_metrics_bind_fail(
                doc,
                file_name="main_metrics.idl",
                error_substr="Duplicate metrics fragment-derived struct found for 'SessionMetrics'",
                resolver=resolver,
            )

        with self.subTest("an import's fragments are dropped"):
            # Only structs merge: a fragment belongs to the file that declares it.
            imported_with_fragment = textwrap.dedent("""
            global:
                cpp_namespace: "mongo::telemetry"
            metrics_structs:
                SessionMetrics:
                    description: "Session metrics"
                    fields:
                        total:
                            description: "Total sessions"
                            kind: counter
                            cpp_type: int64_t
            metrics:
                opcounters:
                    description: "Opcounters metrics"
                    fields:
                        query:
                            description: "Query opcounter"
                            kind: counter
                            cpp_type: int64_t
            """)
            resolver = testcase.DictionaryImportResolver(
                {"sessions_metrics.idl": imported_with_fragment}
            )
            spec = self.assert_metrics_bind(
                self._root_doc, file_name="main_metrics.idl", resolver=resolver
            )

            entries = idl.plugins.metrics.model.entries(spec)
            self.assertEqual(len(entries.structs), 1)
            self.assertEqual([fragment.section_root for fragment in entries.fragments], ["root"])


class TestMetricsFileNames(testcase.IDLTestcase):
    """Test that metrics IDL files are named correctly."""

    @property
    def _base_dir(self) -> str:
        """Get the path to the project folder."""
        return str(Path(__file__).resolve().parents[4])

    def test_metrics_idl_files_are_named_correctly(self) -> None:
        """Every .idl file declaring a top-level metrics block must be named *_metrics.idl.

        The framework-owned `metrics_sections.idl` registry is the sole exception.
        """
        # TODO(SERVER-138506): once the legacy *_metrics.idl occupants are renamed, also assert the
        # reverse: every *_metrics.idl file declares at least one metrics block.
        metrics_blocks = ("metrics_section:", "metrics_structs:", "metrics:")
        offenders = []

        for root, dirs, files in os.walk(self._base_dir):
            # Hidden directories hold checkouts that are not part of the tree under test.
            dirs[:] = [d for d in dirs if not d.startswith(".")]
            for file in files:
                if not file.endswith(".idl"):
                    continue
                abs_file_path = os.path.join(root, file)
                with open(abs_file_path, "r", encoding="utf8") as f:
                    lines = f.read().splitlines()
                declares_metrics = any(
                    line.startswith(block) for line in lines for block in metrics_blocks
                )
                if not declares_metrics:
                    continue
                if file == "metrics_sections.idl" or file.endswith("_metrics.idl"):
                    continue
                offenders.append(abs_file_path)

        if offenders:
            self.fail(
                "metrics definitions must be declared in a file named *_metrics.idl, but these "
                "files declare a metrics block: %s" % ", ".join(sorted(offenders))
            )


class TestMetricsRootMountSchema(testcase.IDLTestcase):
    """A root-mount metrics fragment must validate against both IDL schemas."""

    _doc = textwrap.dedent("""
    global:
        cpp_namespace: "mongo::observability"
    metrics:
        opcounters:
            description: "Root mount onto a section root."
            struct_type: other_metrics.SomeRoot
    """)

    def test_root_mount_fragment_validates(self) -> None:
        """The root-mount form (description plus a scalar struct_type) passes schema validation."""
        idl_dir = Path(__file__).resolve().parents[2]
        schema_paths = (
            idl_dir / "idl_schema.yml",
            idl_dir / "idl" / "plugins" / "metrics" / "metrics_schema.yml",
        )
        doc = yaml.safe_load(self._doc)
        for schema_path in schema_paths:
            with self.subTest(schema=schema_path.name):
                with open(schema_path, "r", encoding="utf8") as f:
                    schema = yaml.safe_load(f)
                validator = Draft202012Validator(
                    schema, registry=testcase.load_idl_schema_registry()
                )
                validator.validate(doc)


if __name__ == "__main__":
    unittest.main()
