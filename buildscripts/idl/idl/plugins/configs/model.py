# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Configs IDL plugin model: the parsed entries, which outside code imports.

The bound entries (what the binder produces) live in `stages.py`, since only the plugin's own
binder and generator use them.
"""

from ... import common
from ... import syntax as idl_syntax

# ============================================================================
# Parsed entries
# ============================================================================

PLUGIN_NAME = "configs"

# The key this plugin owns under the core `global` block. The parsed `ConfigGlobal` lands on the
# `Global` object under this name, so it must not collide with a core key or another plugin's.
GLOBAL_KEY = "configs"


class ConfigsEntries:
    """A file's parsed `configs` entries."""

    def __init__(self) -> None:
        """Construct ConfigsEntries."""
        self.options: list[ConfigOption] = []


def entries(spec: idl_syntax.IDLSpec) -> ConfigsEntries:
    """Return the spec's parsed config options, creating them on first use."""
    return spec.plugins.setdefault(PLUGIN_NAME, ConfigsEntries())


class GlobalInitializer(common.SourceLocation):
    """Initializer functions for the generated option registration and storage."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a GlobalInitializer."""
        super().__init__(file_name, line, column)

        self.name: str | None = None
        self.register: str | None = None
        self.store: str | None = None


class ConfigGlobal(common.SourceLocation):
    """Global values to apply to all ConfigOptions."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ConfigGlobal."""
        super().__init__(file_name, line, column)

        self.section: str | None = None
        self.source: list[str] = []
        self.initializer: GlobalInitializer | None = None


def config_global(globals_spec: idl_syntax.Global | None) -> ConfigGlobal | None:
    """Return the parsed `global.configs` block, or None if the file declared none."""
    if globals_spec is None:
        return None
    return getattr(globals_spec, GLOBAL_KEY, None)


class ConfigOption(common.SourceLocation):
    """Runtime configuration setting definition."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ConfigOption."""
        super().__init__(file_name, line, column)

        self.name: str
        self.deprecated_name: list[str] = []
        self.short_name: str | None = None
        self.single_name: str | None = None
        self.deprecated_short_name: list[str] = []

        self.description: idl_syntax.Expression | None = None
        self.section: str | None = None
        self.arg_vartype: str | None = None
        self.cpp_vartype: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.condition: idl_syntax.Condition | None = None

        self.conflicts: list[str] = []
        self.requires: list[str] = []
        self.hidden: bool = False
        self.redact: bool = False
        self.default: idl_syntax.Expression | None = None
        self.implicit: idl_syntax.Expression | None = None
        self.source: list[str] = []
        self.canonicalize: str | None = None

        self.duplicate_behavior: str | None = None
        self.positional: str | None = None
        self.validator: idl_syntax.Validator | None = None
