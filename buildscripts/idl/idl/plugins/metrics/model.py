# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Metrics IDL plugin's parsed entries.

Holds the syntax classes for the `metrics_section`, `metrics_structs`, and `metrics` blocks,
their accessor, and the shared constants and naming helpers the generated C++ derives from.
"""

from ... import common, syntax

# ============================================================================
# Parsed entries
# ============================================================================

PLUGIN_NAME = "metrics"


class MetricsEntries:
    """The metrics entries parsed for one IDL file."""

    def __init__(self) -> None:
        """Construct empty entries."""
        self.fragments: list[MetricsFragment] = []
        self.sections: list[MetricsSection] = []
        self.structs: list[MetricsStruct] = []

        # Whether or not the file name has been checked for compliance with the metrics naming convention.
        self.file_name_checked: bool = False


def entries(spec: syntax.IDLSpec) -> MetricsEntries:
    """The metrics plugin's entries of a parsed spec, created on first access."""
    return spec.plugins.setdefault(PLUGIN_NAME, MetricsEntries())


# ============================================================================
# Syntax
# ============================================================================


def upper_camel_case(name: str) -> str:
    """Return an UpperCamelCased version of a snake_case string, preserving interior casing."""
    return "".join(part[:1].upper() + part[1:] for part in name.split("_"))


# Metrics IDL files carry this suffix so idlc's default `_gen` output produces the desired
# `<feature>_metrics_gen.{h,cpp}` names without any extra build plumbing.
METRICS_FILE_SUFFIX = "_metrics.idl"

# A metrics node exports to every target until the IDL opts one out.
DEFAULT_EXPORT = {"server_status": True, "ftdc": True, "otel": True}


def fragment_struct_name(section_root: str) -> str:
    """The C++ struct name the generator derives from a metrics fragment's section root."""
    return upper_camel_case(section_root) + "Metrics"


class MetricsSection(common.SourceLocation):
    """IDL metrics_section information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a MetricsSection."""
        super().__init__(file_name, line, column)

        self.name: str
        self.description: str | None = None
        self.include_by_default: bool | None = None

        # Internal property: cpp_namespace from globals section
        self.cpp_namespace: str | None = None


class MetricsNode(common.SourceLocation):
    """
    A single node in a metrics struct or metrics fragment.

    The parser assigns `name`; the remaining fields are optional and None until parsed.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a MetricsNode."""
        super().__init__(file_name, line, column)

        self.name: str
        self.description: str | None = None
        self.kind: str | None = None
        self.cpp_type: str | None = None
        self.cpp_name: str | None = None
        self.unit: str | None = None
        self.optional: bool | None = None
        self.cache_exclusive: bool | None = None
        self.buckets: list[int | float] | None = None
        self.export: dict[str, bool] = dict(DEFAULT_EXPORT)
        self.version: str | None = None
        self.fields: list[MetricsNode] | None = None
        self.struct_type: str | None = None
        self.cpp_accessor: str | None = None


class MetricsStruct(common.SourceLocation):
    """
    IDL metrics_structs information.

    The parser assigns `name`; the remaining fields are optional and None until parsed.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a MetricsStruct."""
        super().__init__(file_name, line, column)

        self.name: str
        self.description: str | None = None
        self.fields: list[MetricsNode] | None = None

        # Internal property that is not represented as syntax. An imported metrics struct is read
        # from an imported file, and no code is generated for it.
        self.imported: bool = False

        # Internal property: cpp_namespace from globals section
        self.cpp_namespace: str | None = None


class MetricsFragment(common.SourceLocation):
    """
    IDL metrics fragment information.

    A fragment attaches a group of metrics nodes to a section root.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a MetricsFragment."""
        super().__init__(file_name, line, column)

        self.section_root: str
        self.description: str | None = None
        self.nodes: list[MetricsNode] | None = None


def metrics_node_is_group(node: MetricsNode) -> bool:
    """True when a node is a group: a container of children rather than a leaf or a mount."""
    return node.struct_type is None and node.kind is None
