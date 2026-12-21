# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Server parameters IDL plugin model: the parsed entries, which outside code imports.

The bound entries (what the binder produces) live in `stages.py`, since only the plugin's own
binder and generator use them.
"""

from typing import Any

from ... import common
from ... import syntax as idl_syntax

# ============================================================================
# Parsed entries
# ============================================================================

PLUGIN_NAME = "server_parameters"


class ServerParametersEntries:
    """A file's parsed server_parameters entries."""

    def __init__(self) -> None:
        """Construct ServerParametersEntries."""
        self.params: list[ServerParameter] = []


def entries(spec: idl_syntax.IDLSpec) -> ServerParametersEntries:
    """Return the spec's parsed server parameter entries, creating them on first use."""
    return spec.plugins.setdefault(PLUGIN_NAME, ServerParametersEntries())


class ServerParameterClass(common.SourceLocation):
    """ServerParameter as C++ class specialization."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ServerParameterClass."""
        super().__init__(file_name, line, column)

        self.name: str | None = None
        self.data: str | None = None
        self.override_ctor: bool = False
        self.override_set: bool = False
        self.override_validate: bool = False
        self.override_warn_if_deprecated: bool = False


class ServerParameter(common.SourceLocation):
    """IDL ServerParameter information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ServerParameter."""
        super().__init__(file_name, line, column)

        self.name: str
        self.set_at: list[str] | None = None
        self.description: str | None = None
        self.cpp_vartype: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.cpp_class: ServerParameterClass | None = None
        self.condition: idl_syntax.Condition | None = None
        self.deprecated_name: list[str] = []
        self.redact: bool | None = None
        self.omit_in_ftdc: bool | None = None
        self.test_only: bool = False
        self.default: idl_syntax.Expression | None = None

        # Only valid if cpp_varname is specified.
        self.validator: idl_syntax.Validator | None = None
        self.on_update: str | None = None

        self.is_deprecated: bool = False

        self.annotations: dict[str, Any] | None = None
