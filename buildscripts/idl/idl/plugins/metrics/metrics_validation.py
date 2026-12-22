# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Metrics IDL plugin's validation pass.

One validation pass over a file's fully parsed metrics tree, run from the plugin's bind stage.
"""

import re

from ... import errors
from ... import syntax as idl_syntax
from . import errors as metrics_errors
from . import model as metrics_model

# Metrics framework binding rules.
_METRICS_KINDS = {
    "counter",
    "updowncounter",
    "gauge",
    "high_water_mark",
    "atomic_histogram",
    "histogram",
    "value",
}
_METRICS_HISTOGRAM_KINDS = {"atomic_histogram", "histogram"}
_METRICS_UNIT_VALUES = {
    "count",
    "bytes",
    "operations",
    "connections",
    "events",
    "microseconds",
    "milliseconds",
    "seconds",
    "ratio",
    "boolean",
}
_NUMERIC_CPP_TYPES = {"int32_t", "int64_t", "double"}
_METRICS_CPP_TYPES_BY_KIND = {
    "counter": _NUMERIC_CPP_TYPES,
    "updowncounter": _NUMERIC_CPP_TYPES,
    "gauge": _NUMERIC_CPP_TYPES | {"bool"},
    "high_water_mark": _NUMERIC_CPP_TYPES,
    "atomic_histogram": _NUMERIC_CPP_TYPES,
    "histogram": _NUMERIC_CPP_TYPES,
    "value": {"std::string", "BSONObj"},
}
_METRICS_CPP_TYPES = frozenset(
    cpp_type for cpp_types in _METRICS_CPP_TYPES_BY_KIND.values() for cpp_type in cpp_types
)
_METRICS_CPP_NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")

# The legacy serverStatus histogram render reports integral lower bounds as signed 64-bit values.
_INT64_MIN = -(2**63)
_INT64_UPPER = 2**63

# A float literal of this magnitude or more cannot hold every integer exactly (2^53 itself is
# rejected conservatively), so an integral boundary that size is only accepted as an
# integer literal.
_EXACT_FLOAT_UPPER = 2**53

# Reserved names the generated metrics code already declares.
_RESERVED_METRICS_NAMES = {
    "appendTo",
}


def _validate_key(ctxt: errors.ParserContext, node: metrics_model.MetricsNode) -> None:
    """
    The IDL key is both the BSON key and the default C++ member name, so it must be a valid
    identifier.
    """
    assert node.name is not None  # Set by the parser.
    if not _METRICS_CPP_NAME_RE.fullmatch(node.name):
        metrics_errors.bad_key(
            ctxt,
            node,
            node.name,
            "it is not a valid identifier (the IDL key is the BSON key)",
        )

    if node.cpp_name is not None and not _METRICS_CPP_NAME_RE.fullmatch(node.cpp_name):
        metrics_errors.bad_cpp_name(
            ctxt, node, node.name, f"'{node.cpp_name}' is not a valid C++ identifier"
        )


def _is_well_formed_leaf(node: metrics_model.MetricsNode) -> bool:
    """
    A well-formed leaf declares both 'kind' and 'cpp_type'; leaf validation skips partial forms.
    TODO(SERVER-138594): the binder enforces that a node carries exactly one form's keys.
    """
    return node.kind is not None and node.cpp_type is not None


def _validate_leaf_type(ctxt: errors.ParserContext, node: metrics_model.MetricsNode) -> None:
    """Validate that a metrics leaf's kind and cpp_type are known and compatible."""
    kind = node.kind
    cpp_type = node.cpp_type
    if kind is None or cpp_type is None:
        return

    if kind not in _METRICS_KINDS:
        metrics_errors.unknown_kind(ctxt, node, node.name, kind)
        return

    if cpp_type not in _METRICS_CPP_TYPES:
        metrics_errors.unknown_cpp_type(ctxt, node, node.name, cpp_type)
        return

    if cpp_type not in _METRICS_CPP_TYPES_BY_KIND[kind]:
        metrics_errors.kind_cpp_type_mismatch(ctxt, node, node.name, kind, cpp_type)


def _validate_unit(ctxt: errors.ParserContext, node: metrics_model.MetricsNode) -> None:
    """Validate that a metrics leaf's unit, when declared, is a known unit."""
    if not _is_well_formed_leaf(node):
        return

    if node.unit is not None and node.unit not in _METRICS_UNIT_VALUES:
        metrics_errors.bad_unit(ctxt, node, node.name, node.unit)


def _validate_bucket_boundaries(
    ctxt: errors.ParserContext, node: metrics_model.MetricsNode
) -> None:
    """
    Validate that a histogram node's boundaries render losslessly (serverStatus reports the lower
    bound as a signed 64-bit integer) and are sorted strictly ascending.
    """
    previous = None
    for boundary in node.buckets or []:
        # Check the range first: out-of-range values are caught before any conversion that
        # could overflow.
        if (
            not (_INT64_MIN <= boundary < _INT64_UPPER)
            or boundary != int(boundary)
            # A float literal of 2^53 or more cannot hold every integer exactly, so its
            # authored digits were rounded before this check ran. Only the integer-literal
            # form is exact; a large float that happens to be representable is also rejected.
            or (isinstance(boundary, float) and abs(boundary) >= _EXACT_FLOAT_UPPER)
        ):
            metrics_errors.bad_bucket(ctxt, node, node.name, boundary)
            break
        if previous is not None and boundary <= previous:
            metrics_errors.bad_bucket_unsorted(ctxt, node, node.name, boundary, previous)
            break
        previous = boundary


def _validate_buckets(ctxt: errors.ParserContext, node: metrics_model.MetricsNode) -> None:
    """Histogram leaves require 'buckets'; every other form forbids them."""
    if node.kind in _METRICS_HISTOGRAM_KINDS:
        if node.buckets is None:
            metrics_errors.buckets_required(ctxt, node, node.name, node.kind)
        else:
            _validate_bucket_boundaries(ctxt, node)
    elif node.buckets is not None:
        metrics_errors.buckets_forbidden(ctxt, node, node.name)


# Validators run against every parsed node.
_NODE_VALIDATORS = [
    _validate_key,
    _validate_leaf_type,
    _validate_unit,
    _validate_buckets,
]


def _validate_sibling_names(
    ctxt: errors.ParserContext, nodes: list[metrics_model.MetricsNode]
) -> None:
    """
    Reject siblings whose effective names would collide in the generated C++ scope.

    The effective names are each node's member name (cpp_name or IDL key) and, for groups, the
    generated nested type name.
    """
    seen_names: set[str] = set()
    for node in nodes:
        member_name = node.cpp_name if node.cpp_name else node.name
        # Check for reserved names and collisions with previously seen names.
        if member_name in _RESERVED_METRICS_NAMES:
            violation = f"'{member_name}' is reserved: generated metrics code declares that name"
        elif member_name in seen_names:
            violation = f"'{member_name}' collides with a sibling metrics member or generated type"
        else:
            violation = None

        if violation is not None:
            # Name the field the user actually wrote: the key, unless cpp_name overrides it.
            if node.cpp_name is None:
                metrics_errors.bad_key(ctxt, node, node.name, violation)
            else:
                metrics_errors.bad_cpp_name(ctxt, node, node.name, violation)
        seen_names.add(member_name)

        if metrics_model.metrics_node_is_group(node):
            group_type = metrics_model.upper_camel_case(node.name)
            # Validate that the derived group type name does not collide with previously seen names.
            if group_type in seen_names and not (
                group_type == member_name and node.cpp_name is None
            ):
                metrics_errors.duplicate_symbol(ctxt, node, "type name", group_type)
            seen_names.add(group_type)


def _validate_group_type(
    ctxt: errors.ParserContext,
    node: metrics_model.MetricsNode,
    group_type: str,
    enclosing_type_names: list[str],
) -> None:
    """A group's derived type name must be a valid C++ identifier unique among enclosing types."""
    if not _METRICS_CPP_NAME_RE.fullmatch(group_type):
        metrics_errors.bad_cpp_name(
            ctxt,
            node,
            node.name,
            f"group type name '{group_type}' (derived from '{node.name}') is not a valid "
            f"C++ identifier",
        )
    if group_type in enclosing_type_names:
        metrics_errors.duplicate_symbol(ctxt, node, "type name", group_type)


def _validate_struct_name(ctxt: errors.ParserContext, struct: metrics_model.MetricsStruct) -> None:
    """A metrics struct's name must be a valid, non-reserved C++ identifier."""
    if not _METRICS_CPP_NAME_RE.fullmatch(struct.name):
        metrics_errors.bad_name(
            ctxt, struct, f"Metrics struct name '{struct.name}' is not a valid C++ identifier"
        )
    elif struct.name in _RESERVED_METRICS_NAMES:
        metrics_errors.bad_name(
            ctxt,
            struct,
            f"Metrics struct name '{struct.name}' is reserved: generated metrics code "
            f"declares that name",
        )


def _validate_fragments(
    ctxt: errors.ParserContext,
    fragments: list[metrics_model.MetricsFragment],
    generated_struct_names: set[str],
) -> None:
    """
    Disallow two fragments sharing a section root in the same file as well as a fragment-derived
    struct name conflicting with a declared metrics_struct name or a previous fragment's.

    TODO(SERVER-138594): resolve a mount's struct_type target against the declared structs and
    a fragment's section root against the declared sections, make fragment root naming
    consistent across the mount and fields forms, and check member names against their
    enclosing struct's name.
    """
    fragment_roots: set[str] = set()
    for fragment in fragments:
        fragment_struct = metrics_model.fragment_struct_name(fragment.section_root)
        if not _METRICS_CPP_NAME_RE.fullmatch(fragment.section_root):
            metrics_errors.bad_name(
                ctxt,
                fragment,
                f"Metrics fragment section root '{fragment.section_root}' is not a valid "
                f"C++ identifier",
            )
        elif not _METRICS_CPP_NAME_RE.fullmatch(fragment_struct):
            metrics_errors.bad_name(
                ctxt,
                fragment,
                f"Fragment root '{fragment.section_root}' derives struct name "
                f"'{fragment_struct}', which is not a valid C++ identifier",
            )

        duplicate_root = fragment.section_root in fragment_roots
        if duplicate_root:
            metrics_errors.duplicate_symbol(
                ctxt, fragment, "fragment section root", fragment.section_root
            )
        fragment_roots.add(fragment.section_root)

        # A mount-only fragment generates no struct, so it cannot collide.
        if not duplicate_root and not all(
            node.struct_type is not None for node in fragment.nodes or []
        ):
            if fragment_struct in generated_struct_names:
                metrics_errors.duplicate_symbol(
                    ctxt, fragment, "fragment-derived struct", fragment_struct
                )
            generated_struct_names.add(fragment_struct)


def _validate_sections(
    ctxt: errors.ParserContext, sections: list[metrics_model.MetricsSection]
) -> None:
    """A section's name must be a valid identifier and derive a unique catalog constant."""
    section_constants: set[str] = set()
    for section in sections:
        if not _METRICS_CPP_NAME_RE.fullmatch(section.name):
            metrics_errors.bad_name(
                ctxt,
                section,
                f"Metrics section name '{section.name}' is not a valid C++ identifier",
            )

        constant_name = f"k{metrics_model.upper_camel_case(section.name)}Section"
        if constant_name in section_constants:
            metrics_errors.duplicate_symbol(ctxt, section, "section constant", constant_name)
        section_constants.add(constant_name)


def _visit_siblings(
    ctxt: errors.ParserContext,
    nodes: list[metrics_model.MetricsNode],
    enclosing_type_names: list[str],
) -> None:
    """Run the validator registry against each sibling, then recurse into groups."""
    _validate_sibling_names(ctxt, nodes)
    for node in nodes:
        for validator in _NODE_VALIDATORS:
            validator(ctxt, node)

        if metrics_model.metrics_node_is_group(node):
            group_type = metrics_model.upper_camel_case(node.name)
            _validate_group_type(ctxt, node, group_type, enclosing_type_names)
            _visit_siblings(ctxt, node.fields or [], enclosing_type_names + [group_type])


def validate_spec(ctxt: errors.ParserContext, spec: idl_syntax.IDLSpec) -> None:
    """
    Run the full validation pass over the parsed metrics tree.

    Declaration names are validated first, then the walk runs the validator registry against
    every leaf.
    """
    entries = metrics_model.entries(spec)

    struct_names: set[str] = set()
    generated_struct_names: set[str] = set()
    for struct in entries.structs:
        if struct.name in struct_names:
            metrics_errors.duplicate_symbol(ctxt, struct, "struct", struct.name)
        else:
            struct_names.add(struct.name)
        _validate_struct_name(ctxt, struct)
        # Imported structs are not skipped: even though no code is generated for them in
        # this file, their names still occupy the global namespace for metrics structs.
        generated_struct_names.add(struct.name)
        _visit_siblings(ctxt, struct.fields or [], [struct.name])

    _validate_fragments(ctxt, entries.fragments, generated_struct_names)
    for fragment in entries.fragments:
        _visit_siblings(
            ctxt,
            fragment.nodes or [],
            [metrics_model.fragment_struct_name(fragment.section_root)],
        )

    _validate_sections(ctxt, entries.sections)
