# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Binding helpers shared by the IDL binder and IDL plugins.

Lives apart from binder.py so that plugins, which the binder imports, can use these helpers
without importing the binder.
"""

from . import ast, errors, syntax


def bind_expression(
    expr: syntax.Expression, allow_literal_string: bool = True
) -> ast.Expression | None:
    """Bind an expression."""
    node = ast.Expression(expr.file_name, expr.line, expr.column)

    if expr.literal is None:
        assert expr.expr is not None  # The parser requires either a literal or an expression.
        node.expr = expr.expr
        node.validate_constexpr = expr.is_constexpr
        node.export = expr.is_constexpr
        return node

    node.validate_constexpr = False
    node.export = True

    # bool
    if expr.literal in ["true", "false"]:
        node.expr = expr.literal
        return node

    # integer
    try:
        node.expr = repr(int(expr.literal))
        return node
    except ValueError:
        pass

    # float
    try:
        node.expr = repr(float(expr.literal))
        return node
    except ValueError:
        pass

    # std::string
    if allow_literal_string:
        strval = expr.literal
        for i in ["\\", '"', "'"]:
            if i in strval:
                strval = strval.replace(i, "\\" + i)
        node.expr = '"' + strval + '"'
        return node

    # Unable to bind expression.
    return None


def bind_validator(ctxt: errors.ParserContext, validator: syntax.Validator) -> ast.Validator | None:
    """Bind a validator from the idl.syntax tree."""

    ast_validator = ast.Validator(validator.file_name, validator.line, validator.column)

    # Parse syntax value as numeric if possible.
    for pred in ["gt", "lt", "gte", "lte"]:
        src = getattr(validator, pred)
        if src is None:
            continue

        dest = bind_expression(src, allow_literal_string=False)
        if dest is None:
            # This only happens if we have a non-numeric literal.
            ctxt.add_value_not_numeric_error(ast_validator, pred, src)
            return None

        setattr(ast_validator, pred, dest)

    ast_validator.callback = validator.callback
    return ast_validator


def bind_condition(condition: syntax.Condition | None, condition_for: str) -> ast.Condition | None:
    """Bind a condition from the idl.syntax tree."""

    if not condition:
        return None

    ast_condition = ast.Condition(condition.file_name, condition.line, condition.column)
    ast_condition.expr = condition.expr
    ast_condition.constexpr = condition.constexpr
    ast_condition.preprocessor = condition.preprocessor

    if condition.feature_flag:
        assert condition_for == "server_parameter"
        ast_condition.feature_flag = condition.feature_flag

    if condition.min_fcv:
        assert condition_for == "server_parameter"
        ast_condition.min_fcv = condition.min_fcv

    return ast_condition
