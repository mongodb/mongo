# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Code generation helpers shared by the IDL generator and IDL plugins.

Lives apart from generator.py so that plugins, which the generator imports, can emit C++ without
importing the generator. `FileWriter` is the writer surface a plugin's generator methods may use; the
generator's writer classes satisfy it structurally, so neither module imports the other.
"""

from typing import Protocol, runtime_checkable

from . import ast, writer


def encaps(val: str | None) -> str:
    """Return a C++ string literal for a Python string."""
    if val is None:
        return '""'

    for srch, repl in {"\\": "\\\\", '"': '\\"', "'": "\\'", "\n": "\\n"}.items():
        if srch in val:
            val = val.replace(srch, repl)

    return '"' + val + '"'


def encaps_list(vals: list[str] | None) -> str:
    """Return a C++ initializer list for a list of Python strings."""
    if vals is None:
        return "{}"

    return "{" + ", ".join([encaps(v) for v in vals]) + "}"


def get_expression(expr: ast.Expression) -> str:
    """Translate an ast.Expression into C++ code."""
    assert expr.expr is not None  # Bound expressions always have text.
    if not expr.validate_constexpr:
        return expr.expr

    # Wrap in a lambda to let the compiler enforce constexprness for us.
    # The optimization pass should end up inlining it.
    return "([]{ constexpr auto value = %s; return value; })()" % expr.expr


@runtime_checkable
class FileWriter(Protocol):
    """
    The writer surface a plugin's generator methods may use.

    Emission methods receive one of the generator's file writers as this type. Only the members
    declared here are part of the contract; a plugin must not reach past them.
    """

    def write_line(self, msg: str) -> None:
        """Write an indented line."""

    def write_unindented_line(self, msg: str) -> None:
        """Write a line at column zero."""

    def write_empty_line(self) -> None:
        """Write a blank line."""

    def block(self, opening: str, closing: str) -> writer.WriterBlock:
        """Open an indented block, or no block at all if opening is empty."""
        ...

    def conditional(
        self, condition: ast.Condition | None, preprocessor_only: bool = False
    ) -> writer.WriterBlock:
        """Open the blocks that guard code on an IDL condition."""
        ...

    def get_initializer_lambda(
        self,
        decl: str,
        unused: bool = False,
        return_type: str | None = None,
        capture_ref: bool = False,
    ) -> writer.WriterBlock:
        """Open a lambda that initializes an outer scope variable."""
        ...

    def gen_description_comment(self, description: str) -> None:
        """Write a description from the IDL as a comment."""

    def gen_namespace_block(
        self, namespace: str, mod_visibility: str | None = None
    ) -> writer.WriterBlock:
        """Open a namespace block, with the module tag for mod_visibility if there is one."""
        ...


class HeaderFileWriter(FileWriter, Protocol):
    """The writer surface a plugin's header emission method may use."""

    def gen_exported_constexpr(
        self,
        name: str,
        suffix: str,
        expr: ast.Expression | None,
        condition: ast.Condition | None,
        mod_visibility: str | None,
    ) -> None:
        """Write the exported constexpr for a default initializer."""

    def gen_extern_declaration(
        self,
        vartype: str | None,
        varname: str | None,
        condition: ast.Condition | None,
        mod_visibility: str | None,
    ) -> None:
        """Write the extern declaration for a storage variable."""
