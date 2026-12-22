#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Test cases for the metrics IDL binder."""

import unittest
from typing import Any

from .. import testcase
from ..context import idl
from .idl_documents import entry_builder, render_entry

_METRICS_ERROR_ID = idl.errors.ERROR_ID_INVALID_DOCUMENT

_GLOBAL = """global:
    cpp_namespace: "mongo::observability"
"""


def _leaf(**extra: Any) -> dict[str, Any]:
    """The base leaf field, with per-case options."""
    field = dict(description="a", kind="counter", cpp_type="int64_t")
    field.update(extra)
    return field


def _doc(*blocks: str) -> str:
    """Assemble a document from the global preamble and the given rendered blocks."""
    return _GLOBAL + "\n" + "".join(blocks)


def _entries(block: str, *entries: str) -> str:
    """Combine rendered single-entry documents of one block under one block header."""
    return block + ":\n" + "".join(entry.split("\n", 1)[1] for entry in entries)


# Cases below only list what differs from these entries. `fields=` replaces the fields.
m_struct = entry_builder("metrics_structs", "M", description="M", fields={"total": _leaf()})
root_fragment = entry_builder(
    "metrics", "root", description="Fragment metrics", fields={"query": _leaf()}
)


class TestMetricsBinder(testcase.IDLTestcase):
    """Test the metrics IDL binder."""

    def test_metrics_bind(self) -> None:
        """Every valid form binds: leaves, groups, mounts, and section-root mounts."""
        spec = self.assert_bind(
            _doc(
                _entries(
                    "metrics_structs",
                    render_entry(
                        "metrics_structs",
                        "SessionMetrics",
                        dict(
                            description="Session metrics",
                            fields=dict(
                                total=dict(
                                    description="Total sessions",
                                    kind="counter",
                                    cpp_type="int64_t",
                                    unit="count",
                                    export=dict(server_status=True, ftdc=False, otel=True),
                                ),
                                up=dict(
                                    description="Up-down counter",
                                    kind="updowncounter",
                                    cpp_type="int64_t",
                                ),
                                ratio=dict(
                                    description="Double gauge", kind="gauge", cpp_type="double"
                                ),
                                enabled=dict(
                                    description="Bool gauge", kind="gauge", cpp_type="bool"
                                ),
                                peak=dict(
                                    description="High water mark",
                                    kind="high_water_mark",
                                    cpp_type="int64_t",
                                ),
                                latency=dict(
                                    description="Atomic histogram",
                                    kind="atomic_histogram",
                                    cpp_type="int64_t",
                                    buckets=[1.0, 10.0],
                                ),
                                full=dict(
                                    description="Histogram with default buckets",
                                    kind="histogram",
                                    cpp_type="int64_t",
                                    buckets=[],
                                ),
                                name=dict(
                                    description="String value", kind="value", cpp_type="std::string"
                                ),
                                doc=dict(
                                    description="BSON value", kind="value", cpp_type="BSONObj"
                                ),
                                optional_count=dict(
                                    description="Optional counter",
                                    kind="counter",
                                    cpp_type="int64_t",
                                    optional=True,
                                ),
                                pinned=dict(
                                    description="Cache exclusive counter",
                                    kind="counter",
                                    cpp_type="int64_t",
                                    cache_exclusive=True,
                                    cpp_name="pinnedCounter",
                                ),
                                pool=dict(
                                    description="Connection pool group",
                                    version="1.0",
                                    fields=dict(
                                        in_use=dict(
                                            description="In-use connections",
                                            kind="gauge",
                                            cpp_type="int64_t",
                                        ),
                                        available=dict(
                                            description="Available connections",
                                            kind="gauge",
                                            cpp_type="int64_t",
                                        ),
                                    ),
                                ),
                            ),
                        ),
                    ),
                    render_entry(
                        "metrics_structs",
                        "OpCountersStats",
                        dict(
                            description="Opcounter stats",
                            fields={"total": _leaf(description="Total")},
                        ),
                    ),
                ),
                _entries(
                    "metrics",
                    render_entry(
                        "metrics",
                        "opcounters",
                        dict(description="Opcounters metrics", struct_type="OpCountersStats"),
                    ),
                    render_entry(
                        "metrics",
                        "requests",
                        dict(
                            description="Request metrics",
                            fields=dict(
                                query=dict(
                                    description="Query opcounter",
                                    kind="counter",
                                    cpp_type="int64_t",
                                    version="1.0",
                                ),
                                sessions=dict(
                                    description="Session metrics mount",
                                    version="1.0",
                                    struct_type="SessionMetrics",
                                ),
                            ),
                        ),
                    ),
                ),
            ),
            file_name="metrics_test_metrics.idl",
        )
        entries = idl.plugins.metrics.stages._bound_entries(spec)

        self.assertEqual(
            [metrics_struct.name for metrics_struct in entries.structs],
            ["SessionMetrics", "OpCountersStats"],
        )
        session_metrics = entries.structs[0]
        self.assertEqual(session_metrics.description, "Session metrics")
        self.assertEqual(session_metrics.cpp_namespace, "mongo::observability")
        self.assertEqual(
            [field.name for field in session_metrics.fields],
            [
                "total",
                "up",
                "ratio",
                "enabled",
                "peak",
                "latency",
                "full",
                "name",
                "doc",
                "optional_count",
                "pinned",
                "pool",
            ],
        )
        fields = {field.name: field for field in session_metrics.fields}
        self.assertEqual(
            fields["total"].export, {"server_status": True, "ftdc": False, "otel": True}
        )
        self.assertEqual(fields["up"].kind, "updowncounter")
        self.assertEqual(fields["ratio"].cpp_type, "double")
        self.assertEqual(fields["enabled"].cpp_type, "bool")
        self.assertEqual(fields["peak"].kind, "high_water_mark")
        self.assertEqual(fields["latency"].kind, "atomic_histogram")
        self.assertEqual(fields["latency"].buckets, [1.0, 10.0])
        self.assertEqual(fields["full"].buckets, [])
        self.assertEqual(fields["name"].cpp_type, "std::string")
        self.assertEqual(fields["doc"].cpp_type, "BSONObj")
        self.assertTrue(fields["optional_count"].optional)
        self.assertTrue(fields["pinned"].cache_exclusive)
        self.assertEqual(fields["pinned"].cpp_name, "pinnedCounter")
        self.assertEqual(fields["pool"].version, "1.0")
        self.assertEqual([child.name for child in fields["pool"].fields], ["in_use", "available"])
        self.assertIsNone(fields["pool"].kind)

        self.assertEqual(
            [fragment.section_root for fragment in entries.fragments], ["opcounters", "requests"]
        )
        opcounters, requests = entries.fragments
        # A section-root mount's description lands on the mounted root node.
        self.assertEqual(opcounters.nodes[0].description, "Opcounters metrics")
        self.assertEqual(opcounters.nodes[0].name, "opcounters")
        opcounters_mount = opcounters.nodes[0].struct_type
        assert opcounters_mount is not None  # The mount resolved above.
        self.assertEqual(opcounters_mount.name, "OpCountersStats")

        self.assertEqual(requests.description, "Request metrics")
        self.assertEqual([node.name for node in requests.nodes], ["query", "sessions"])
        self.assertEqual(requests.nodes[0].kind, "counter")
        self.assertEqual(requests.nodes[0].version, "1.0")
        self.assertEqual(requests.nodes[1].version, "1.0")
        # A mount binds to the bound struct object, not to a name.
        self.assertIs(requests.nodes[1].struct_type, session_metrics)

    def test_metrics_struct_type_imported(self) -> None:
        """struct_type resolves a metrics struct declared in an imported file."""
        resolver = testcase.DictionaryImportResolver(
            {
                "sessions_metrics.idl": _doc(
                    render_entry(
                        "metrics_structs",
                        "SessionMetrics",
                        dict(
                            description="Session metrics",
                            fields={"total": _leaf(description="Total sessions")},
                        ),
                    )
                )
            }
        )
        spec = self.assert_bind(
            _doc(
                """imports:
    - "sessions_metrics.idl"
""",
                render_entry(
                    "metrics",
                    "root",
                    dict(
                        description="Fragment metrics",
                        fields={
                            "sessions": dict(
                                description="Session metrics mount", struct_type="SessionMetrics"
                            )
                        },
                    ),
                ),
            ),
            resolver,
            file_name="metrics_test_metrics.idl",
        )
        entries = idl.plugins.metrics.stages._bound_entries(spec)

        sessions = entries.fragments[0].nodes[0]
        struct_type = sessions.struct_type
        assert struct_type is not None  # The mount resolved above.
        self.assertEqual(struct_type.name, "SessionMetrics")
        self.assertTrue(struct_type.imported)
        self.assertEqual(struct_type.cpp_namespace, "mongo::observability")

    def test_metrics_struct_type_imported_namespace(self) -> None:
        """An imported struct keeps the cpp_namespace of the file that declares it."""
        resolver = testcase.DictionaryImportResolver(
            {
                "sessions_metrics.idl": 'global:\n    cpp_namespace: "mongo::sessions"\n'
                + render_entry(
                    "metrics_structs",
                    "SessionMetrics",
                    dict(
                        description="Session metrics",
                        fields={"total": _leaf(description="Total sessions")},
                    ),
                ),
            }
        )
        spec = self.assert_bind(
            _doc(
                """imports:
    - "sessions_metrics.idl"
""",
                render_entry(
                    "metrics",
                    "root",
                    dict(
                        description="Fragment metrics",
                        fields={
                            "sessions": dict(
                                description="Session metrics mount", struct_type="SessionMetrics"
                            )
                        },
                    ),
                ),
                m_struct(),
            ),
            resolver,
            file_name="metrics_test_metrics.idl",
        )
        entries = idl.plugins.metrics.stages._bound_entries(spec)

        struct_type = entries.fragments[0].nodes[0].struct_type
        assert struct_type is not None  # The mount resolved above.
        self.assertEqual(struct_type.cpp_namespace, "mongo::sessions")

        # A struct declared in the importing file still gets the importing file's namespace.
        self.assertEqual(entries.structs[0].cpp_namespace, "mongo::observability")

    def test_metrics_mount_resolves_struct_declared_later(self) -> None:
        """A mount resolves a struct regardless of the order the blocks appear in."""
        spec = self.assert_bind(
            _doc(
                render_entry(
                    "metrics",
                    "root",
                    dict(
                        description="Fragment metrics",
                        fields={"mount": dict(description="A mount", struct_type="M")},
                    ),
                ),
                m_struct(),
            ),
            file_name="metrics_test_metrics.idl",
        )

        mount = idl.plugins.metrics.stages._bound_entries(spec).fragments[0].nodes[0]
        struct_type = mount.struct_type
        assert struct_type is not None  # The mount resolved above.
        self.assertEqual(struct_type.name, "M")

    def test_metrics_bind_failures(self) -> None:
        """Negative binder cases: form violations, unsupported constructs, and unknown mounts."""
        cases = [
            (
                "leaf missing its kind",
                _doc(m_struct(fields={"a": dict(description="a", cpp_type="int64_t")})),
                "a leaf requires both 'kind' and 'cpp_type'",
            ),
            (
                "node with no form keys",
                _doc(m_struct(fields={"a": dict(description="a")})),
                "does not match a valid node form",
            ),
            (
                "mount carrying leaf keys",
                _doc(
                    root_fragment(
                        fields={
                            "a": dict(
                                description="a", struct_type="M", kind="counter", cpp_type="int64_t"
                            )
                        }
                    )
                ),
                "a mount ('struct_type') forbids 'kind', 'cpp_type', and 'fields'",
            ),
            (
                "mount with children",
                _doc(
                    root_fragment(
                        fields={
                            "a": dict(
                                description="a",
                                struct_type="M",
                                fields={"x": _leaf(description="x")},
                            )
                        }
                    )
                ),
                "a mount ('struct_type') forbids 'kind', 'cpp_type', and 'fields'",
            ),
            (
                "leaf with children",
                _doc(
                    m_struct(
                        fields={
                            "a": dict(
                                description="a",
                                kind="counter",
                                cpp_type="int64_t",
                                fields={"x": _leaf(description="x")},
                            )
                        }
                    )
                ),
                "a leaf ('kind' + 'cpp_type') forbids 'fields'",
            ),
            (
                "mount directly inside a struct",
                _doc(m_struct(fields={"a": dict(description="a", struct_type="M")})),
                "Mounts inside metrics structs are not supported",
            ),
            (
                "mount inside a group",
                _doc(
                    m_struct(
                        fields={
                            "pool": dict(
                                description="pool",
                                fields={"a": dict(description="a", struct_type="M")},
                            )
                        }
                    )
                ),
                "Mounts inside metrics structs are not supported",
            ),
            (
                "unknown struct_type at a fragment root",
                _doc(
                    root_fragment(fields={"a": dict(description="a", struct_type="NoSuchStruct")})
                ),
                "mounts unknown metrics struct 'NoSuchStruct'",
            ),
            (
                "section-root mount of an unknown struct",
                _doc(
                    render_entry(
                        "metrics",
                        "opcounters",
                        dict(description="Opcounters metrics", struct_type="NotDeclared"),
                    )
                ),
                "mounts unknown metrics struct 'NotDeclared'",
            ),
            (
                "cpp_accessor on a leaf",
                _doc(m_struct(fields={"a": _leaf(cpp_accessor="getValue")})),
                "State binding override ('cpp_accessor') is not supported",
            ),
        ]

        # optional/cache_exclusive/unit are forbidden on group and mount forms. The mount cases
        # declare M so the wrapper key is the only fault.
        for key in ("optional", "cache_exclusive", "unit"):
            group_field: dict[str, Any] = dict(description="pool")
            group_field[key] = True
            group_field["fields"] = {"a": _leaf()}
            cases.append(
                (
                    "%s on a group" % (key,),
                    _doc(m_struct(fields={"pool": group_field})),
                    "'%s' is not allowed on a group node" % (key,),
                )
            )
            mount_field: dict[str, Any] = dict(description="mount")
            mount_field[key] = True
            mount_field["struct_type"] = "M"
            cases.append(
                (
                    "%s on a mount" % (key,),
                    _doc(m_struct(), root_fragment(fields={"mount": mount_field})),
                    "'%s' is not allowed on a mount node" % (key,),
                )
            )

        for label, doc, error_substr in cases:
            with self.subTest(case=label):
                self.assert_bind_fail(
                    doc,
                    _METRICS_ERROR_ID,
                    error_substr=error_substr,
                    file_name="metrics_test_metrics.idl",
                )

    def test_metrics_bind_reports_all_errors(self) -> None:
        """
        The validation pass runs once over the whole parsed tree, so faults in struct leaves and
        fragment leaves are all reported by a single compile.
        """
        doc = _doc(
            render_entry(
                "metrics_structs",
                "M",
                dict(
                    description="M",
                    fields=dict(
                        A=dict(
                            description="invalid cpp_name",
                            kind="counter",
                            cpp_type="int64_t",
                            cpp_name="a-b",
                        ),
                        b=dict(
                            description="unknown unit",
                            kind="counter",
                            cpp_type="int64_t",
                            unit="parsecs",
                        ),
                    ),
                ),
            ),
            render_entry(
                "metrics",
                "opcounters",
                dict(
                    description="Fragment metrics",
                    fields={
                        "c": dict(
                            description="unknown unit in a fragment leaf",
                            kind="gauge",
                            cpp_type="int64_t",
                            unit="leagues",
                        )
                    },
                ),
            ),
        )
        parsed_doc = self._parse(doc, testcase.NothingImportResolver(), "metrics_test_metrics.idl")
        bound_doc = idl.binder.bind(parsed_doc.get_spec())

        self.assertIsNone(bound_doc.spec, "Expected no bound doc")
        self.assertIsNotNone(bound_doc.errors, "Expected binder errors")
        assert bound_doc.errors is not None  # Checked by the assertion above.
        self.assertEqual(bound_doc.errors.count(), 3)
        self.assertTrue(bound_doc.errors.contains(_METRICS_ERROR_ID))


if __name__ == "__main__":
    unittest.main()
