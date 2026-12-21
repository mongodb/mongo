# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Parsing helpers shared by the IDL parser and IDL plugins.

Lives apart from parser.py so that plugins, which the parser imports, can use these helpers
without importing the parser.
"""

import re
from collections.abc import Callable
from typing import Any

import yaml

from . import errors, syntax


class RuleDesc:
    """
    Describe a simple parser rule for the generic YAML node parser.

    node_type is either (scalar, bool_scalar, int_scalar, scalar_or_sequence, sequence, or mapping)
    - bool_scalar - means a scalar node which is a valid bool, populates a bool
    - int_scalar - means a scalar node which is a valid non-negative int, populates a int
    - scalar_or_sequence - means a scalar or sequence node, populates a list
    - sequence - a sequence node, populates a list
    - mapping - a mapping node, calls another parser
    - scalar_or_mapping - means a scalar of mapping node, populates a struct
    mapping_parser_func is only called when parsing a mapping or scalar_or_mapping yaml node.
    Similar for sequence_parser_func.
    """

    REQUIRED = 1
    OPTIONAL = 2

    def __init__(
        self,
        node_type: str,
        required: int = OPTIONAL,
        mapping_parser_func: Callable[[errors.ParserContext, yaml.nodes.MappingNode], Any]
        | None = None,
        sequence_parser_func: Callable[[errors.ParserContext, yaml.nodes.SequenceNode], Any]
        | None = None,
    ) -> None:
        """Construct a parser rule description."""
        assert required in (RuleDesc.REQUIRED, RuleDesc.OPTIONAL)

        self.node_type = node_type
        self.required = required
        self.mapping_parser_func = mapping_parser_func

        def default_seq_parser(ctxt: errors.ParserContext, node: yaml.nodes.SequenceNode) -> Any:
            return ctxt.get_list(node)

        self.sequence_parser_func = sequence_parser_func or default_seq_parser


def generic_parser(
    ctxt: errors.ParserContext,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
    syntax_node_name: str,
    syntax_node: Any,
    mapping_rules: dict[str, RuleDesc],
) -> None:
    field_name_set: set[str] = set()

    for [first_node, second_node] in node.value:
        first_name = first_node.value

        if first_name in field_name_set:
            ctxt.add_duplicate_error(first_node, first_name)
            continue

        if first_name in mapping_rules:
            rule_desc = mapping_rules[first_name]

            if rule_desc.node_type == "scalar":
                if ctxt.is_scalar_node(second_node, first_name):
                    syntax_node.__dict__[first_name] = second_node.value
            elif rule_desc.node_type == "bool_scalar":
                if ctxt.is_scalar_bool_node(second_node, first_name):
                    syntax_node.__dict__[first_name] = ctxt.get_bool(second_node)
            elif rule_desc.node_type == "int_scalar":
                if ctxt.is_scalar_non_negative_int_node(second_node, first_name):
                    syntax_node.__dict__[first_name] = ctxt.get_non_negative_int(second_node)
            elif rule_desc.node_type == "scalar_or_sequence":
                if ctxt.is_scalar_sequence_or_scalar_node(second_node, first_name):
                    syntax_node.__dict__[first_name] = rule_desc.sequence_parser_func(
                        ctxt, second_node
                    )
            elif rule_desc.node_type == "sequence":
                if ctxt.is_scalar_sequence(second_node, first_name):
                    syntax_node.__dict__[first_name] = rule_desc.sequence_parser_func(
                        ctxt, second_node
                    )
            elif rule_desc.node_type == "sequence_mapping":
                if ctxt.is_sequence_mapping(second_node, first_name):
                    syntax_node.__dict__[first_name] = rule_desc.sequence_parser_func(
                        ctxt, second_node
                    )
            elif rule_desc.node_type == "scalar_or_mapping":
                assert rule_desc.mapping_parser_func is not None  # Required for mapping rules.
                if ctxt.is_scalar_or_mapping_node(second_node, first_name):
                    syntax_node.__dict__[first_name] = rule_desc.mapping_parser_func(
                        ctxt, second_node
                    )
            elif rule_desc.node_type == "mapping":
                assert rule_desc.mapping_parser_func is not None  # Required for mapping rules.
                if ctxt.is_mapping_node(second_node, first_name):
                    syntax_node.__dict__[first_name] = rule_desc.mapping_parser_func(
                        ctxt, second_node
                    )
            elif rule_desc.node_type == "required_bool_scalar":
                syntax_node.__dict__[first_name] = ctxt.get_required_bool(second_node)
            else:
                raise errors.IDLError(
                    "Unknown node_type '%s' for parser rule" % (rule_desc.node_type)
                )
        else:
            ctxt.add_unknown_node_error(first_node, syntax_node_name)

        field_name_set.add(first_name)

    # Check for any missing required fields
    for name, rule_desc in list(mapping_rules.items()):
        if not rule_desc.required == RuleDesc.REQUIRED:
            continue

        # A bool is never "None" like other types, it simply defaults to "false".
        # It means "if bool is None" will always return false and there is no support for required
        # 'bool' at this time. Use the node type 'required_bool_scalar' if this behavior is not desired.
        if not rule_desc.node_type == "bool_scalar":
            if syntax_node.__dict__[name] is None:
                ctxt.add_missing_required_field_error(node, syntax_node_name, name)
        else:
            raise errors.IDLError(
                "Unknown node_type '%s' for parser required rule" % (rule_desc.node_type)
            )


def parse_mapping(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
    syntax_node_name: str,
    func: Callable[
        [
            errors.ParserContext,
            syntax.IDLSpec,
            str,
            yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
        ],
        None,
    ],
) -> None:
    """Parse a top-level mapping section in the IDL file."""
    if not ctxt.is_mapping_node(node, syntax_node_name):
        return

    for [first_node, second_node] in node.value:
        first_name = first_node.value

        func(ctxt, spec, first_name, second_node)


_mod_visibility_pattern = re.compile(
    r"(pub|public|public_for_technical_reasons|private|file_private|needs_replacement|unfortunately_open|use_replacement\(.+\))"
)


def validate_mod_visibility(
    ctxt: errors.ParserContext, mod_visibility: str | None, node: yaml.nodes.Node
) -> None:
    """Report an error if a module visibility tag is not one of the accepted forms."""
    if mod_visibility is not None and not _mod_visibility_pattern.fullmatch(mod_visibility):
        ctxt.add_bad_visibility(node, mod_visibility)


def parse_expression(
    ctxt: errors.ParserContext, node: yaml.nodes.ScalarNode | yaml.nodes.MappingNode
) -> syntax.Expression:
    """Parse an expression as either a scalar or a mapping."""
    expr = syntax.Expression(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    if node.id == "scalar":
        expr.literal = node.value
        return expr

    generic_parser(
        ctxt,
        node,
        "expr",
        expr,
        {
            "expr": RuleDesc("scalar", RuleDesc.REQUIRED),
            "is_constexpr": RuleDesc("bool_scalar"),
        },
    )

    return expr


def parse_validator(ctxt: errors.ParserContext, node: yaml.nodes.MappingNode) -> syntax.Validator:
    """Parse a validator for a field."""
    validator = syntax.Validator(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    generic_parser(
        ctxt,
        node,
        "validator",
        validator,
        {
            "gt": RuleDesc("scalar_or_mapping", mapping_parser_func=parse_expression),
            "lt": RuleDesc("scalar_or_mapping", mapping_parser_func=parse_expression),
            "gte": RuleDesc("scalar_or_mapping", mapping_parser_func=parse_expression),
            "lte": RuleDesc("scalar_or_mapping", mapping_parser_func=parse_expression),
            "callback": RuleDesc("scalar"),
        },
    )

    return validator


def parse_condition(ctxt: errors.ParserContext, node: yaml.nodes.MappingNode) -> syntax.Condition:
    """Parse a condition."""
    condition = syntax.Condition(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    generic_parser(
        ctxt,
        node,
        "condition",
        condition,
        {
            "preprocessor": RuleDesc("scalar"),
            "constexpr": RuleDesc("scalar"),
            "expr": RuleDesc("scalar"),
            "feature_flag": RuleDesc("scalar"),
            "min_fcv": RuleDesc("scalar"),
        },
    )

    return condition
