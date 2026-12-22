# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Metrics IDL plugin.

Parses the `metrics_section`, `metrics_structs`, and `metrics` blocks into the metrics syntax
tree and binds them into the bound spec.
"""

import os
import re
from typing import Any

import yaml

from ... import ast as idl_ast
from ... import common, errors, parse_common
from ... import syntax as idl_syntax
from ..plugin import BlockDesc, IDLPlugin
from . import errors as metrics_errors
from . import metrics_validation
from . import model as metrics_model

# ============================================================================
# Bound entries
# ============================================================================


class BoundMetricsEntries:
    """The metrics entries bound for one IDL file."""

    def __init__(self) -> None:
        """Construct empty entries."""
        self.fragments: list[BoundMetricsFragment] = []
        self.sections: list[BoundMetricsSection] = []
        self.structs: list[BoundMetricsStruct] = []


def _bound_entries(spec: idl_ast.IDLAST) -> BoundMetricsEntries:
    """The metrics plugin's bound entries of a bound spec, created on first use."""
    return spec.plugins.setdefault(metrics_model.PLUGIN_NAME, BoundMetricsEntries())


class BoundMetricsNode(common.SourceLocation):
    """
    A bound node in a metrics struct or metrics fragment.

    A node is one of three forms: a leaf (a metric with a `kind` and `cpp_type`), a mount (a
    `struct_type` reference to another metrics struct), or a group (a `fields` container of
    children).
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a BoundMetricsNode."""
        super().__init__(file_name, line, column)

        self.name: str
        self.description: str | None = None
        self.kind: str | None = None
        self.cpp_type: str | None = None
        self.cpp_name: str | None = None
        self.unit: str | None = None
        self.optional: bool = False
        self.cache_exclusive: bool = False
        self.buckets: list[float] | None = None
        self.export: dict[str, bool] = dict(metrics_model.DEFAULT_EXPORT)
        self.version: str | None = None
        self.fields: list[BoundMetricsNode] = []
        # `struct_type` holds the bound BoundMetricsStruct the mount refers to.
        self.struct_type: BoundMetricsStruct | None = None
        self.cpp_accessor: str | None = None


class BoundMetricsStruct(common.SourceLocation):
    """
    A metrics struct bound from an IDL file, either declared in a `metrics_struct` block or
    imported from another file. An imported struct is bound only for `struct_type` resolution:
    no code is generated for it and its fields are not bound.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a BoundMetricsStruct."""
        super().__init__(file_name, line, column)

        self.name: str
        self.description: str | None = None
        self.cpp_namespace: str | None = None
        self.imported: bool = False
        self.fields: list[BoundMetricsNode] = []


class BoundMetricsFragment(common.SourceLocation):
    """A bound metrics fragment that attaches a group of nodes to a section root."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a BoundMetricsFragment."""
        super().__init__(file_name, line, column)

        self.section_root: str
        self.description: str | None = None
        self.nodes: list[BoundMetricsNode] = []


class BoundMetricsSection(common.SourceLocation):
    """A bound metrics section declared in a `metrics_section` block."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a BoundMetricsSection."""
        super().__init__(file_name, line, column)

        self.name: str
        self.description: str | None = None
        self.include_by_default: bool = False


# ============================================================================
# Parser
# ============================================================================

_METRICS_DEFERRED_FILE_BLOCKS = {"gates"}

# The framework-owned metrics section registry is the only file that may declare a
# `metrics_section` block.
_METRICS_FRAMEWORK_FILE_NAME = "metrics_sections.idl"

# The feature stem becomes a C++ namespace for the generated types, so it must be a lowercase
# identifier.
_METRICS_FILE_STEM_RE = re.compile(r"^[a-z_][a-z0-9_]*$")

# An integer literal, which parses exactly at any magnitude.
_INT_RE = re.compile(r"-?[0-9]+")

# A non-integer decimal or exponential float literal. Strict, so Python-only forms ('1_0',
# 'inf', 'nan') are rejected as non-numeric.
_FLOAT_RE = re.compile(r"-?[0-9]+(?:\.[0-9]*)?(?:[eE][-+]?[0-9]+)?|-?\.[0-9]+(?:[eE][-+]?[0-9]+)?")


def _check_metrics_file_name(
    ctxt: errors.ParserContext,
    spec: idl_syntax.IDLSpec,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Enforce that metrics definitions only appear in a `*_metrics.idl` file.

    Checks that a filename is valid so that the file stem can be used as a C++ namespace.

    Does NOT run for the framework-owned section registry file.

    TODO(SERVER-138506): also enforce the reverse — that a `*_metrics.idl` file declares at least
    one metrics block — once the legacy `*_metrics.idl` occupants have been renamed.
    """
    metrics_entries = metrics_model.entries(spec)
    if metrics_entries.file_name_checked:
        return
    metrics_entries.file_name_checked = True

    base_name = os.path.basename(ctxt.file_name)
    if base_name == _METRICS_FRAMEWORK_FILE_NAME:
        return

    if not base_name.endswith(metrics_model.METRICS_FILE_SUFFIX):
        metrics_errors.bad_file_name(ctxt, node, base_name)
        return

    stem = base_name[: -len(metrics_model.METRICS_FILE_SUFFIX)]
    if not _METRICS_FILE_STEM_RE.fullmatch(stem):
        metrics_errors.bad_file_stem(ctxt, node, base_name, stem)


_METRICS_DEFERRED_OPTIONS = {
    # TODO(SERVER-138450): support 'attributes'.
    "attributes",
    "gates",
    "when",
    "state",
    "compose",
    "derived",
    "alias_of",
    "type",
    "collection",
    "sample",
    "cost",
    "render_options",
    "emit_empty",
    "deprecated",
    # TODO(SERVER-138334): 'otel_name' instrument-name override (bind path).
    "otel_name",
    # TODO(SERVER-138334): 'appender' custom BSON renderer (configAppender variant).
    "appender",
}


def _check_metrics_options(
    ctxt: errors.ParserContext,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> bool:
    """Report deferred metrics options and return True if any were found."""
    found = False
    for [first_node, _second_node] in node.value:
        if first_node.value in _METRICS_DEFERRED_OPTIONS:
            metrics_errors.unsupported(
                ctxt,
                first_node,
                f"The '{first_node.value}' option is not supported by the metrics framework yet",
            )
            found = True
    return found


def _parse_metrics_buckets(
    ctxt: errors.ParserContext, node: yaml.nodes.SequenceNode
) -> list[int | float]:
    """Parse a metrics histogram 'buckets' sequence in the IDL file.

    Only plain decimal integers parse exactly (the grammar deliberately excludes hex, octal,
    and explicit-sign forms): a boundary at the edge of the signed 64-bit range must survive,
    and a float literal of 2^53 or more cannot hold every integer exactly. The int/float split
    is load-bearing: the validator rejects rounded float literals by type.
    """
    buckets: list[int | float] = []
    for seq_node in node.value:
        if not ctxt.is_scalar_node(seq_node, "buckets"):
            continue

        try:
            if _INT_RE.fullmatch(seq_node.value):
                boundary: int | float = int(seq_node.value)
            elif _FLOAT_RE.fullmatch(seq_node.value):
                boundary = float(seq_node.value)
            else:
                raise ValueError(seq_node.value)
        except ValueError:
            location = common.SourceLocation(
                ctxt.file_name, seq_node.start_mark.line, seq_node.start_mark.column
            )
            ctxt.add_value_not_numeric_error(location, "buckets", seq_node.value)
            continue

        buckets.append(boundary)

    return buckets


def _parse_metrics_export(
    ctxt: errors.ParserContext, node: yaml.nodes.MappingNode
) -> dict[str, bool]:
    """Parse a metrics node 'export' mapping in the IDL file."""
    export: dict[str, bool] = dict(metrics_model.DEFAULT_EXPORT)
    if not ctxt.is_mapping_node(node, "export"):
        return export

    field_name_set: set[str] = set()

    for [first_node, second_node] in node.value:
        first_name = first_node.value

        if first_name in field_name_set:
            ctxt.add_duplicate_error(first_node, first_name)
            continue

        if first_name == "otel" and second_node.tag.endswith("map"):
            # Configuring metrics to export as otel attributes per-metric is not supported yet.
            metrics_errors.unsupported(
                ctxt,
                second_node,
                "Configuring the 'otel' export as a mapping is not supported yet "
                "(model is family-only)",
            )
        elif first_name in export:
            if ctxt.is_scalar_bool_node(second_node, first_name):
                export[first_name] = ctxt.get_bool(second_node)
        else:
            ctxt.add_unknown_node_error(first_node, "export")

        field_name_set.add(first_name)

    return export


def _parse_metrics_fields(
    ctxt: errors.ParserContext,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> list[metrics_model.MetricsNode]:
    """Parse a metrics 'fields' section in the IDL file."""
    metrics_fields: list[metrics_model.MetricsNode] = []
    field_name_set: set[str] = set()

    for [first_node, second_node] in node.value:
        first_name = first_node.value

        if first_name in field_name_set:
            ctxt.add_duplicate_error(first_node, first_name)
            continue
        field_name_set.add(first_name)

        metrics_field = metrics_model.MetricsNode(
            ctxt.file_name, second_node.start_mark.line, second_node.start_mark.column
        )
        metrics_field.name = first_name

        if ctxt.is_mapping_node(second_node, first_name):
            if _check_metrics_options(ctxt, second_node):
                _report_unknown_keys(
                    ctxt, second_node, first_name, allowed_keys=frozenset(_METRICS_NODE_RULES)
                )
            else:
                parse_common.generic_parser(
                    ctxt, second_node, first_name, metrics_field, _METRICS_NODE_RULES
                )

        metrics_fields.append(metrics_field)

    return metrics_fields


_METRICS_NODE_RULES = {
    "description": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
    "kind": parse_common.RuleDesc("scalar"),
    "cpp_type": parse_common.RuleDesc("scalar"),
    "cpp_name": parse_common.RuleDesc("scalar"),
    "unit": parse_common.RuleDesc("scalar"),
    "version": parse_common.RuleDesc("scalar"),
    "struct_type": parse_common.RuleDesc("scalar"),
    "cpp_accessor": parse_common.RuleDesc("scalar"),
    "optional": parse_common.RuleDesc("bool_scalar"),
    "cache_exclusive": parse_common.RuleDesc("bool_scalar"),
    "buckets": parse_common.RuleDesc("sequence", sequence_parser_func=_parse_metrics_buckets),
    "export": parse_common.RuleDesc("mapping", mapping_parser_func=_parse_metrics_export),
    "fields": parse_common.RuleDesc("mapping", mapping_parser_func=_parse_metrics_fields),
}


def _report_unknown_keys(
    ctxt: errors.ParserContext,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
    name: str,
    allowed_keys: frozenset[str],
) -> None:
    """Report a mapping's keys outside `allowed_keys` and the deferred options.

    Used where generic_parser is skipped: over a field mapping (whose keys follow the node
    rules) and over a fragment root (whose legal keys are only 'description' and 'fields').
    """
    for [first_node, _second_node] in node.value:
        if first_node.value in allowed_keys or first_node.value in _METRICS_DEFERRED_OPTIONS:
            continue
        ctxt.add_unknown_node_error(first_node, name)


def _mapping_contains_scalar_key(
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode, key: str
) -> bool:
    """Return whether a YAML mapping node holds `key` with a non-null string scalar value.

    Only called with key="struct_type", whose string scalar form is a mount target.
    """
    for [first_node, second_node] in node.value:
        if first_node.value != key:
            continue
        if second_node.tag.endswith("map") or second_node.tag.endswith("seq"):
            # A mapping or sequence value is not considered a scalar.
            continue
        if second_node.tag.endswith("null") or second_node.value is None:
            # A null `struct_type` is not a mount either: the node falls through to the
            # fields branch.
            continue
        if not second_node.tag.endswith("str"):
            # A bool or number is not a struct name; the fields branch reports the real error.
            continue
        if second_node.value == "":
            continue
        return True
    return False


def _mapping_value(
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode, key: str
) -> Any:
    """Return the value node for a mapping key, or None if the key is absent."""
    for [first_node, second_node] in node.value:
        if first_node.value == key:
            return second_node
    return None


def _is_deferred_metrics_file_block(name: str) -> bool:
    """Return whether a top-level block name is a metrics block that is not supported yet."""
    return name in _METRICS_DEFERRED_FILE_BLOCKS


def _report_deferred_metrics_file_block(
    ctxt: errors.ParserContext, name: str, node: yaml.nodes.Node
) -> None:
    """Report a top-level metrics block that is not supported by the framework yet."""
    metrics_errors.unsupported(
        ctxt, node, f"The '{name}' block is not supported by the metrics framework yet"
    )


def _parse_metrics_section(
    ctxt: errors.ParserContext,
    spec: idl_syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a metrics_section block in the IDL file."""
    _check_metrics_file_name(ctxt, spec, node)

    if not ctxt.is_mapping_node(node, "metrics_section"):
        return

    if os.path.basename(ctxt.file_name) != _METRICS_FRAMEWORK_FILE_NAME:
        metrics_errors.bad_section_file(
            ctxt, node, os.path.basename(ctxt.file_name), _METRICS_FRAMEWORK_FILE_NAME
        )
        return

    metrics_section = metrics_model.MetricsSection(
        ctxt.file_name, node.start_mark.line, node.start_mark.column
    )
    metrics_section.name = name

    parse_common.generic_parser(
        ctxt,
        node,
        "metrics_section",
        metrics_section,
        {
            "description": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
            "include_by_default": parse_common.RuleDesc(
                "required_bool_scalar", parse_common.RuleDesc.REQUIRED
            ),
        },
    )

    _add_metrics_section(metrics_model.entries(spec), ctxt, metrics_section)


def _parse_metrics_struct(
    ctxt: errors.ParserContext,
    spec: idl_syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a metrics_structs block in the IDL file."""
    _check_metrics_file_name(ctxt, spec, node)

    if not ctxt.is_mapping_node(node, "metrics_structs"):
        return

    metrics_struct = metrics_model.MetricsStruct(
        ctxt.file_name, node.start_mark.line, node.start_mark.column
    )
    metrics_struct.name = name

    if _check_metrics_options(ctxt, node):
        # generic_parser is skipped, so report the keys it would have rejected.
        _report_unknown_keys(ctxt, node, name, allowed_keys=frozenset({"description", "fields"}))
    else:
        parse_common.generic_parser(
            ctxt,
            node,
            "metrics_structs",
            metrics_struct,
            {
                "description": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
                "fields": parse_common.RuleDesc(
                    "mapping",
                    parse_common.RuleDesc.REQUIRED,
                    mapping_parser_func=_parse_metrics_fields,
                ),
            },
        )

    _add_metrics_struct(metrics_model.entries(spec), ctxt, metrics_struct)


def _parse_metrics(
    ctxt: errors.ParserContext,
    spec: idl_syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a metrics fragment in the IDL file. The mapping key is the section root."""
    _check_metrics_file_name(ctxt, spec, node)

    if not ctxt.is_mapping_node(node, "metrics"):
        return

    metrics_fragment = metrics_model.MetricsFragment(
        ctxt.file_name, node.start_mark.line, node.start_mark.column
    )
    metrics_fragment.section_root = name

    if _mapping_contains_scalar_key(node, "struct_type"):
        root_node = metrics_model.MetricsNode(
            ctxt.file_name, node.start_mark.line, node.start_mark.column
        )
        root_node.name = name
        if _check_metrics_options(ctxt, node):
            # generic_parser is skipped, so report the keys it would have rejected.
            _report_unknown_keys(ctxt, node, name, allowed_keys=frozenset(_METRICS_NODE_RULES))
        else:
            parse_common.generic_parser(ctxt, node, name, root_node, _METRICS_NODE_RULES)
        metrics_fragment.nodes = [root_node]
    else:
        # This branch handles mappings with no scalar `struct_type` mount.
        # It is read manually rather than through generic_parser, so we perform a duplicate
        # check for the field names here.
        field_name_set: set[str] = set()
        for [first_node, _second_node] in node.value:
            first_name = first_node.value
            if first_name in field_name_set:
                ctxt.add_duplicate_error(first_node, first_name)
                continue
            field_name_set.add(first_name)

        # Report deferred options before the missing-fields check: the deferral is the
        # more actionable message when both apply.
        if _check_metrics_options(ctxt, node):
            _report_unknown_keys(
                ctxt, node, name, allowed_keys=frozenset({"description", "fields"})
            )
            return

        fields_node = _mapping_value(node, "fields")
        if fields_node is None:
            metrics_errors.section_root_missing_fields(ctxt, node, name)
            return

        _report_unknown_keys(ctxt, node, name, allowed_keys=frozenset({"description", "fields"}))

        description_node = _mapping_value(node, "description")
        if description_node is None:
            ctxt.add_missing_required_field_error(node, name, "description")
        elif ctxt.is_scalar_node(description_node, "description"):
            metrics_fragment.description = description_node.value

        if not ctxt.is_mapping_node(fields_node, "fields"):
            return
        metrics_fragment.nodes = _parse_metrics_fields(ctxt, fields_node)

    metrics_model.entries(spec).fragments.append(metrics_fragment)


# ============================================================================
# Symbol management
# ============================================================================


def _add_metrics_section(
    metrics_entries: metrics_model.MetricsEntries,
    ctxt: errors.ParserContext,
    metrics_section: metrics_model.MetricsSection,
) -> None:
    """Add a metrics section to the entries and check for duplicates."""
    if _is_metrics_symbol_unique(ctxt, metrics_entries.sections, metrics_section, "section"):
        metrics_entries.sections.append(metrics_section)


def _add_metrics_struct(
    metrics_entries: metrics_model.MetricsEntries,
    ctxt: errors.ParserContext,
    metrics_struct: metrics_model.MetricsStruct,
) -> None:
    """Add a metrics struct to the entries and check for duplicates."""
    if _is_metrics_symbol_unique(ctxt, metrics_entries.structs, metrics_struct, "struct"):
        metrics_entries.structs.append(metrics_struct)


def _add_imported_metrics_structs(
    root_spec: idl_syntax.IDLSpec, imported_spec: idl_syntax.IDLSpec
) -> None:
    """Route the metrics structs of an imported spec into the importing spec as imported symbols.

    Duplicates against already-merged names are caught by validation at bind time.
    """
    imported_namespace = imported_spec.globals.cpp_namespace if imported_spec.globals else None
    for metrics_struct in metrics_model.entries(imported_spec).structs:
        declared_in_imported_file = not metrics_struct.imported
        metrics_struct.imported = True
        if declared_in_imported_file:
            metrics_struct.cpp_namespace = imported_namespace
        metrics_model.entries(root_spec).structs.append(metrics_struct)


def _is_metrics_symbol_unique(
    ctxt: errors.ParserContext, existing_symbols: list[Any], symbol: Any, symbol_kind: str
) -> bool:
    """Return whether a metrics symbol's name is unique among existing_symbols."""
    for existing_symbol in existing_symbols:
        if existing_symbol.name == symbol.name:
            metrics_errors.duplicate_symbol(ctxt, symbol, symbol_kind, symbol.name)
            return False
    return True


# ============================================================================
# Globals
# ============================================================================


def _propagate_globals(spec: idl_syntax.IDLSpec) -> None:
    """Propagate the cpp_namespace from the globals section onto each metrics section and struct."""
    cpp_namespace = spec.globals.cpp_namespace if spec.globals else None
    metrics_entries = metrics_model.entries(spec)

    for metrics_section in metrics_entries.sections:
        metrics_section.cpp_namespace = cpp_namespace

    for metrics_struct in metrics_entries.structs:
        # Skip imported structs: they keep the cpp_namespace of the file that declares them.
        if metrics_struct.imported:
            continue
        metrics_struct.cpp_namespace = cpp_namespace


# ============================================================================
# Binder
# ============================================================================


def _reject_wrapper_keys(
    ctxt: errors.ParserContext,
    node: metrics_model.MetricsNode,
    ast_node: BoundMetricsNode,
    form: str,
) -> None:
    """Report 'optional', 'cache_exclusive', and 'unit', which only a leaf may carry."""
    for key, present in (
        ("optional", node.optional is not None),
        ("cache_exclusive", node.cache_exclusive is not None),
        ("unit", node.unit is not None),
    ):
        if present:
            metrics_errors.bad_form(
                ctxt, ast_node, node.name, f"'{key}' is not allowed on a {form} node"
            )


def _bind_mount(
    ctxt: errors.ParserContext,
    node: metrics_model.MetricsNode,
    ast_node: BoundMetricsNode,
    metrics_structs: dict[str, BoundMetricsStruct],
    allow_mount: bool,
) -> None:
    """Resolve a mount's `struct_type` to its target metrics struct."""
    if not allow_mount:
        # TODO(SERVER-138534): support nested mounts.
        metrics_errors.unsupported_ast(
            ctxt,
            ast_node,
            "Mounts inside metrics structs are not supported by the metrics framework yet; "
            "a mount is only allowed at the top level of a metrics fragment",
        )
    elif node.kind is not None or node.cpp_type is not None or node.fields is not None:
        metrics_errors.bad_form(
            ctxt,
            ast_node,
            node.name,
            "a mount ('struct_type') forbids 'kind', 'cpp_type', and 'fields'",
        )
    else:
        struct_type_name = node.struct_type
        assert struct_type_name is not None  # Implied by the mount form.
        target = metrics_structs.get(struct_type_name)
        if target is None:
            metrics_errors.unknown_struct(ctxt, ast_node, node.name, struct_type_name)
        else:
            ast_node.struct_type = target
    _reject_wrapper_keys(ctxt, node, ast_node, "mount")


def _bind_leaf(
    ctxt: errors.ParserContext,
    node: metrics_model.MetricsNode,
    ast_node: BoundMetricsNode,
) -> None:
    """Check a leaf's form: 'kind' + 'cpp_type' are required, 'fields' is forbidden."""
    if node.fields is not None:
        metrics_errors.bad_form(
            ctxt, ast_node, node.name, "a leaf ('kind' + 'cpp_type') forbids 'fields'"
        )
    if node.kind is None or node.cpp_type is None:
        metrics_errors.bad_form(
            ctxt, ast_node, node.name, "a leaf requires both 'kind' and 'cpp_type'"
        )


def _bind_group(
    ctxt: errors.ParserContext,
    node: metrics_model.MetricsNode,
    ast_node: BoundMetricsNode,
    metrics_structs: dict[str, BoundMetricsStruct],
    enclosing_type_names: list[str],
) -> None:
    """Bind a group's children, which may not themselves be mounts."""
    fields = node.fields
    assert fields is not None  # Implied by the group form.
    ast_node.fields = _bind_metrics_fields(
        ctxt,
        fields,
        metrics_structs,
        False,
        enclosing_type_names + [metrics_model.upper_camel_case(node.name)],
    )
    _reject_wrapper_keys(ctxt, node, ast_node, "group")


def _bind_metrics_node(
    ctxt: errors.ParserContext,
    node: metrics_model.MetricsNode,
    metrics_structs: dict[str, BoundMetricsStruct],
    allow_mount: bool,
    # Holds the type names of the enclosing structs and groups to prevent name collisions for
    # nested groups.
    enclosing_type_names: list[str],
) -> BoundMetricsNode:
    """Bind a metrics node from the parsed tree and resolve its form."""
    ast_node = BoundMetricsNode(node.file_name, node.line, node.column)
    ast_node.name = node.name
    ast_node.description = node.description
    ast_node.kind = node.kind
    ast_node.cpp_type = node.cpp_type
    ast_node.cpp_name = node.cpp_name
    ast_node.unit = node.unit
    ast_node.optional = bool(node.optional)
    ast_node.cache_exclusive = bool(node.cache_exclusive)
    ast_node.buckets = node.buckets
    ast_node.export = node.export
    ast_node.version = node.version
    ast_node.cpp_accessor = node.cpp_accessor

    if node.cpp_accessor is not None:
        # TODO(SERVER-138333): support `cpp_accessor`.
        metrics_errors.unsupported_ast(
            ctxt,
            ast_node,
            "State binding override ('cpp_accessor') is not supported by the metrics framework yet",
        )

    # A node is one of three forms: a mount ('struct_type'), a leaf ('kind' + 'cpp_type'), or a
    # group ('fields').
    if node.struct_type is not None:
        _bind_mount(ctxt, node, ast_node, metrics_structs, allow_mount)
    elif node.kind is not None or node.cpp_type is not None:
        _bind_leaf(ctxt, node, ast_node)
    elif node.fields is not None:
        _bind_group(ctxt, node, ast_node, metrics_structs, enclosing_type_names)
    else:
        metrics_errors.bad_form(
            ctxt,
            ast_node,
            node.name,
            "a node must be a leaf ('kind' + 'cpp_type'), a mount ('struct_type'), or a "
            "group ('fields')",
        )

    return ast_node


def _bind_metrics_fields(
    ctxt: errors.ParserContext,
    nodes: list[metrics_model.MetricsNode],
    metrics_structs: dict[str, BoundMetricsStruct],
    allow_mount: bool,
    enclosing_type_names: list[str],
) -> list[BoundMetricsNode]:
    """Bind a list of sibling metrics nodes. Mounts are only legal when `allow_mount` is set."""
    return [
        _bind_metrics_node(ctxt, node, metrics_structs, allow_mount, enclosing_type_names)
        for node in nodes
    ]


def _bind_metrics(
    ctxt: errors.ParserContext, parsed_spec: idl_syntax.IDLSpec, bound_spec: idl_ast.IDLAST
) -> None:
    """Bind metrics structs, fragments, and sections from the parsed tree."""
    metrics_structs: dict[str, BoundMetricsStruct] = {}
    struct_shells: list[tuple[metrics_model.MetricsStruct, BoundMetricsStruct]] = []
    for syntax_struct in metrics_model.entries(parsed_spec).structs:
        # Create a shell of the metrics struct to allow for forward references and imports.
        ast_struct = BoundMetricsStruct(
            syntax_struct.file_name, syntax_struct.line, syntax_struct.column
        )
        ast_struct.name = syntax_struct.name
        ast_struct.description = syntax_struct.description
        ast_struct.cpp_namespace = syntax_struct.cpp_namespace
        ast_struct.imported = syntax_struct.imported
        struct_shells.append((syntax_struct, ast_struct))
        metrics_structs[syntax_struct.name] = ast_struct

    # Bind the fields of each non-imported metrics struct.
    for syntax_struct, ast_struct in struct_shells:
        if syntax_struct.imported:
            continue
        ast_struct.fields = _bind_metrics_fields(
            ctxt, syntax_struct.fields or [], metrics_structs, False, [ast_struct.name]
        )

    # Append all non-imported metrics structs to the bound spec's entries.
    for syntax_struct, ast_struct in struct_shells:
        if not syntax_struct.imported:
            _bound_entries(bound_spec).structs.append(ast_struct)

    # Bind the metrics fragments to the bound spec's entries.
    for syntax_fragment in metrics_model.entries(parsed_spec).fragments:
        ast_fragment = BoundMetricsFragment(
            syntax_fragment.file_name, syntax_fragment.line, syntax_fragment.column
        )
        ast_fragment.section_root = syntax_fragment.section_root
        ast_fragment.description = syntax_fragment.description
        ast_fragment.nodes = _bind_metrics_fields(
            ctxt,
            syntax_fragment.nodes or [],
            metrics_structs,
            True,
            [metrics_model.fragment_struct_name(syntax_fragment.section_root)],
        )
        _bound_entries(bound_spec).fragments.append(ast_fragment)

    # Bind the metrics sections to the bound spec's entries.
    for syntax_section in metrics_model.entries(parsed_spec).sections:
        ast_section = BoundMetricsSection(
            syntax_section.file_name, syntax_section.line, syntax_section.column
        )
        ast_section.name = syntax_section.name
        ast_section.description = syntax_section.description
        ast_section.include_by_default = syntax_section.include_by_default
        _bound_entries(bound_spec).sections.append(ast_section)


# ============================================================================
# Plugin
# ============================================================================


class MetricsPlugin(IDLPlugin):
    """The metrics framework plugin: metrics sections, structs and fragments."""

    @property
    def name(self) -> str:
        return "metrics"

    @property
    def blocks(self) -> tuple[BlockDesc, ...]:
        return (
            BlockDesc("metrics_section", _parse_metrics_section),
            BlockDesc("metrics_structs", _parse_metrics_struct),
            BlockDesc("metrics", _parse_metrics),
        )

    def dispatch_fallback(self, ctxt: errors.ParserContext, name: str, node: Any) -> bool:
        """Handle a top-level metrics block the framework does not support yet."""
        if not _is_deferred_metrics_file_block(name):
            return False

        _report_deferred_metrics_file_block(ctxt, name, node)
        return True

    def merge_imported_entries(
        self, root_spec: idl_syntax.IDLSpec, imported_spec: idl_syntax.IDLSpec
    ) -> None:
        """Route an imported file's metrics structs into the importing file's entries."""
        _add_imported_metrics_structs(root_spec, imported_spec)

    def bind_entries(
        self,
        ctxt: errors.ParserContext,
        parsed_spec: idl_syntax.IDLSpec,
        bound_spec: idl_ast.IDLAST,
    ) -> None:
        """Propagate globals into the parsed entries, then validate and bind them.

        Binding lowers the parsed entries into the bound spec, resolving node forms and mounts.
        """
        _propagate_globals(parsed_spec)
        metrics_validation.validate_spec(ctxt, parsed_spec)
        _bind_metrics(ctxt, parsed_spec, bound_spec)
