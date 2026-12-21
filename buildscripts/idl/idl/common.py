# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL Common classes.

Classes which are shared among both the IDL idl.syntax and idl.AST trees.
"""

import os
import re

COMMAND_NAMESPACE_CONCATENATE_WITH_DB = "concatenate_with_db"
COMMAND_NAMESPACE_CONCATENATE_WITH_DB_OR_UUID = "concatenate_with_db_or_uuid"
COMMAND_NAMESPACE_IGNORED = "ignored"
COMMAND_NAMESPACE_TYPE = "type"

GENERIC_ARGS_FILENAME = "mongo/idl/generic_argument.idl"


def title_case(name: str) -> str:
    """Return a CapitalCased version of a string."""

    # Only capitalize the last part of a fully-qualified name
    pos = name.rfind("::")
    if pos > -1:
        return name[: pos + 2] + name[pos + 2 : pos + 3].upper() + name[pos + 3 :]

    return name[0:1].upper() + name[1:]


def camel_case(name: str) -> str:
    """Return a camelCased version of a string."""
    return name[0:1].lower() + name[1:]


def qualify_cpp_name(cpp_namespace: str | None, cpp_type_name: str) -> str:
    """Preprend a type name with a C++ namespace if cpp_namespace is not None."""
    if cpp_namespace:
        return cpp_namespace + "::" + cpp_type_name

    return cpp_type_name


class SourceLocation:
    """Source location information about an idl.syntax or idl.AST object."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a source location."""
        self.file_name = file_name
        self.line = line
        self.column = column

    def __str__(self) -> str:
        """
        Return a formatted location.

        Example location message:
        test.idl: (17, 4)
        """
        msg = "%s: (%d, %d)" % (os.path.basename(self.file_name), self.line, self.column)
        return msg  # type: ignore


def get_constant(name: str) -> str:
    """Transform an arbitrary label to a constant name."""
    return "k" + re.sub(r"([^a-zA-Z0-9_]+)", "_", title_case(name))


def make_mod_tag(vis: str | None) -> str:
    """Return the C++ module visibility attribute for a visibility tag, or "" if there is none."""
    if vis is None:
        return ""
    tag, paren, rest = vis.partition("(")
    return f"[[MONGO_MOD_{tag.upper()}{paren}{rest}]] "
