# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Metrics IDL plugin's error reporters.
"""

import yaml

from ... import common, errors

_METRICS_ERROR_ID = errors.ERROR_ID_INVALID_DOCUMENT


def _add(ctxt: errors.ParserContext, location: common.SourceLocation, msg: str) -> None:
    """Record a located error on the parser context's error collection."""
    ctxt.errors.add(location, _METRICS_ERROR_ID, msg)


def _add_node(ctxt: errors.ParserContext, node: yaml.nodes.Node, msg: str) -> None:
    """Record an error located at a YAML node on the parser context's error collection."""
    ctxt.errors.add(
        common.SourceLocation(ctxt.file_name, node.start_mark.line, node.start_mark.column),
        _METRICS_ERROR_ID,
        msg,
    )


def unsupported(ctxt: errors.ParserContext, node: yaml.nodes.Node, msg: str) -> None:
    """Add an error about a metrics framework construct that is not supported yet."""
    _add_node(ctxt, node, msg)


def unsupported_ast(ctxt: errors.ParserContext, location: common.SourceLocation, msg: str) -> None:
    """Add an error about an unsupported metrics construct, from an idl.ast node location."""
    _add(ctxt, location, msg)


def bad_form(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, msg: str
) -> None:
    """Add an error about a metrics node that does not match a valid node form."""
    _add(ctxt, location, f"Metrics node '{node_name}' does not match a valid node form: {msg}")


def unknown_struct(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, struct_name: str
) -> None:
    """Add an error about a metrics mount referring to an unknown metrics struct."""
    _add(
        ctxt, location, f"Metrics node '{node_name}' mounts unknown metrics struct '{struct_name}'"
    )


def bad_file_name(ctxt: errors.ParserContext, node: yaml.nodes.Node, file_name: str) -> None:
    """Add an error about metrics definitions declared in a mis-named file."""
    _add_node(
        ctxt,
        node,
        f"metrics definitions must be declared in a file named *_metrics.idl, "
        f"but '{file_name}' declares a metrics block",
    )


def bad_file_stem(
    ctxt: errors.ParserContext, node: yaml.nodes.Node, file_name: str, stem: str
) -> None:
    """Add an error about a `*_metrics.idl` file whose stem cannot name a C++ namespace."""
    _add_node(
        ctxt,
        node,
        f"metrics file '{file_name}' must be named <lowercase_identifier>_metrics.idl; '{stem}' "
        f"cannot name the namespace of the generated types",
    )


def bad_section_file(
    ctxt: errors.ParserContext, node: yaml.nodes.Node, file_name: str, registry_file_name: str
) -> None:
    """Add an error about a metrics_section block declared outside the framework registry."""
    _add_node(
        ctxt,
        node,
        f"metrics_section blocks may only be declared in {registry_file_name}, but '{file_name}' "
        f"declares one",
    )


def section_root_missing_fields(
    ctxt: errors.ParserContext, node: yaml.nodes.Node, section_root: str
) -> None:
    """Add an error about a section root without a fields mapping for its subtrees."""
    _add_node(
        ctxt, node, f"Section root '{section_root}' must carry a 'fields' mapping for its subtrees"
    )


def unknown_kind(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, kind: str
) -> None:
    """Add an error about a metrics node with an unknown kind."""
    _add(ctxt, location, f"Metrics node '{node_name}' has unknown kind '{kind}'")


def unknown_cpp_type(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, cpp_type: str
) -> None:
    """Add an error about a metrics node with an unknown cpp_type."""
    _add(ctxt, location, f"Metrics node '{node_name}' has unknown cpp_type '{cpp_type}'")


def kind_cpp_type_mismatch(
    ctxt: errors.ParserContext,
    location: common.SourceLocation,
    node_name: str,
    kind: str,
    cpp_type: str,
) -> None:
    """Add an error about a cpp_type that is not valid for a metrics node's kind."""
    _add(
        ctxt,
        location,
        f"Metrics node '{node_name}' with kind '{kind}' does not support cpp_type '{cpp_type}'",
    )


def buckets_required(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, kind: str
) -> None:
    """Add an error about a histogram metrics node missing its buckets."""
    _add(
        ctxt,
        location,
        f"Metrics node '{node_name}' with kind '{kind}' requires 'buckets' "
        f"(an empty list is allowed)",
    )


def buckets_forbidden(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str
) -> None:
    """Add an error about a non-histogram metrics node declaring buckets."""
    _add(
        ctxt,
        location,
        f"Metrics node '{node_name}' declares 'buckets', which is only allowed on "
        f"'atomic_histogram' and 'histogram' leaves",
    )


def bad_unit(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, unit: str
) -> None:
    """Add an error about a metrics node with an unknown unit."""
    _add(ctxt, location, f"Metrics node '{node_name}' has unknown unit '{unit}'")


def bad_cpp_name(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, msg: str
) -> None:
    """Add an error about an invalid metrics node cpp_name."""
    _add(ctxt, location, f"Metrics node '{node_name}' has an invalid 'cpp_name': {msg}")


def bad_key(
    ctxt: errors.ParserContext, location: common.SourceLocation, node_name: str, msg: str
) -> None:
    """Add an error about a metrics node key that cannot name the generated C++ member."""
    _add(ctxt, location, f"Metrics node key '{node_name}' is not a valid C++ member name: {msg}")


def bad_name(ctxt: errors.ParserContext, location: common.SourceLocation, msg: str) -> None:
    """Add an error about a metrics name that cannot name the generated C++ symbol."""
    _add(ctxt, location, msg)


def bad_bucket(
    ctxt: errors.ParserContext,
    location: common.SourceLocation,
    node_name: str,
    boundary: int | float,
) -> None:
    """Add an error about a histogram bucket boundary that integral bounds cannot express."""
    _add(
        ctxt,
        location,
        f"Metrics node '{node_name}' has bucket boundary '{boundary}', which cannot render "
        f"losslessly as a signed 64-bit integer bound",
    )


def bad_bucket_unsorted(
    ctxt: errors.ParserContext,
    location: common.SourceLocation,
    node_name: str,
    boundary: int | float,
    previous: int | float,
) -> None:
    """Add an error about histogram bucket boundaries that are not sorted ascending."""
    _add(
        ctxt,
        location,
        f"Metrics node '{node_name}' has bucket boundary '{boundary}' after '{previous}'; "
        f"boundaries must be sorted strictly ascending",
    )


def duplicate_symbol(
    ctxt: errors.ParserContext, location: common.SourceLocation, symbol_kind: str, name: str
) -> None:
    """Add an error about a duplicate metrics symbol name."""
    _add(ctxt, location, f"Duplicate metrics {symbol_kind} found for '{name}'")
