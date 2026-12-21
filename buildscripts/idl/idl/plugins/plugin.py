# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL compiler plugin classes.

A plugin is a self-contained grammar that plugs into the compiler's fixed
parse/bind/generate pipeline. Each plugin subclasses `IDLPlugin`, declares the top-level blocks it
owns, and overrides the methods for the stages it takes part in.
"""

from abc import ABC, abstractmethod
from collections.abc import Callable
from typing import Any

from .. import ast, errors, generator_common, syntax


class BlockDesc:
    """A top-level IDL block owned by a plugin."""

    def __init__(
        self,
        name: str,
        parse_entry: Callable[[errors.ParserContext, syntax.IDLSpec, str, Any], None],
        forward_compatible_only: bool = False,
    ) -> None:
        """Construct a BlockDesc."""
        self.name = name
        self.parse_entry = parse_entry
        self.forward_compatible_only = forward_compatible_only


class GlobalKeyDesc:
    """A key under the core `global` block owned by a plugin.

    The parsed value lands on the `Global` object under `name`, so a key must not collide with a
    core key or with another plugin's; `sorted_registry` rejects a duplicate. A plugin reads its
    own value back through an accessor of its own rather than touching `Global` directly.
    """

    def __init__(
        self,
        name: str,
        parse_value: Callable[[errors.ParserContext, Any], Any],
    ) -> None:
        """Construct a GlobalKeyDesc."""
        self.name = name
        self.parse_value = parse_value


class IDLPlugin(ABC):
    """
    Base class of an IDL compiler plugin.

    A plugin names itself, declares the top-level blocks and `global` keys it owns, and overrides
    the methods for the stages it takes part in. Every method has a default that does nothing, so
    a plugin overrides only what it needs. Plugins are singletons: `registry.py` constructs and owns
    the one instance of each, and hands it out by name through `registry.get_plugin`. A plugin
    module defines the class but creates no instance, and outside code uses the instance it gets
    from the registry only through this interface.
    """

    @property
    @abstractmethod
    def name(self) -> str:
        """The plugin's name, which the other plugins' `after` edges refer to.

        Abstract, so a plugin that forgets it fails when it is created. A subclass overrides it
        with its own `@property`.
        """

    @property
    def after(self) -> tuple[str, ...]:
        """Names plugins that must come before this one in bind order, generator order, and the
        order of contributed parameters.

        It is the explicit ordering relation among plugins, and is independent of which plugin
        imports which. `sorted_registry` derives the order from it. By default there is none.
        """
        return ()

    @property
    def blocks(self) -> tuple[BlockDesc, ...]:
        """The top-level blocks this plugin owns. By default there are none."""
        return ()

    @property
    def global_keys(self) -> tuple[GlobalKeyDesc, ...]:
        """The keys this plugin owns under the core `global` block. By default there are none."""
        return ()

    def merge_imported_entries(
        self, root_spec: syntax.IDLSpec, imported_spec: syntax.IDLSpec
    ) -> None:
        """Merge the plugin's entries parsed from an imported file into the importing file's spec.

        By default imported entries are dropped.
        """

    def dispatch_fallback(self, ctxt: errors.ParserContext, name: str, node: Any) -> bool:
        """Return True if this plugin handled a top-level block name that no plugin claimed."""
        return False

    def validate_file(self, ctxt: errors.ParserContext, file_name: str) -> None:
        """Enforce file-naming policy at the end of parsing a file."""

    def bind_entries(
        self, ctxt: errors.ParserContext, parsed_spec: syntax.IDLSpec, bound_spec: ast.IDLAST
    ) -> None:
        """Lower the plugin's parsed entries into the bound spec."""

    def has_mod_visibility(self, spec: ast.IDLAST) -> bool:
        """Return whether any of the plugin's bound entries declare a module visibility tag."""
        return False

    def header_includes(self, spec: ast.IDLAST) -> list[str]:
        """Return include paths to add to the generated header's sorted include list."""
        return []

    def source_includes(self, spec: ast.IDLAST) -> list[str]:
        """Return include paths to add to the generated source's sorted include list."""
        return []

    def emit_header(
        self, spec: ast.IDLAST, header_writer: generator_common.HeaderFileWriter
    ) -> None:
        """Emit declarations inside the header's namespace, after structs and before commands."""

    def emit_source(
        self,
        spec: ast.IDLAST,
        source_writer: generator_common.FileWriter,
        header_file_name: str,
    ) -> None:
        """Emit definitions at the same position in the generated source."""


def sorted_registry(plugins: list[IDLPlugin]) -> list[IDLPlugin]:
    """Order plugins by their `after` edges; ties break by plugin name.

    The returned order is bind order and generator emission order. It is a deterministic
    function of the plugin set and their `after` edges.
    """
    by_name: dict[str, IDLPlugin] = {}
    for plugin in plugins:
        if plugin.name in by_name:
            raise errors.IDLError("Plugin '%s' is registered twice" % (plugin.name))
        by_name[plugin.name] = plugin

    for plugin in plugins:
        for dep in plugin.after:
            if dep not in by_name:
                raise errors.IDLError(
                    "Plugin '%s' is ordered after unregistered plugin '%s'" % (plugin.name, dep)
                )

    claimed: dict[str, str] = {}
    for plugin in plugins:
        for key in plugin.global_keys:
            if key.name in claimed:
                raise errors.IDLError(
                    "Plugins '%s' and '%s' both claim global key '%s'"
                    % (claimed[key.name], plugin.name, key.name)
                )
            claimed[key.name] = plugin.name

    ordered: list[IDLPlugin] = []
    done: set[str] = set()

    while len(ordered) < len(plugins):
        ready = [
            name
            for name, plugin in by_name.items()
            if name not in done and all(dep in done for dep in plugin.after)
        ]
        if not ready:
            raise errors.IDLError(
                "Plugin `after` edges form a cycle among: %s"
                % (", ".join(sorted(set(by_name) - done)))
            )

        # Take the alphabetically smallest ready plugin each step.
        name = min(ready)
        done.add(name)
        ordered.append(by_name[name])

    return ordered
