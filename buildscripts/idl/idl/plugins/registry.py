# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
The registry of IDL plugins, and the dispatch the compiler's stages run through it.

`REGISTRY` is the one ordered list every stage walks. The parser asks it who owns a top-level
block, the binder binds each plugin in order, and the generator walks each plugin's generator methods in order.

The registry also owns the plugin instances: no plugin module creates one. Code outside the plugins
obtains a plugin only by name, through `get_plugin`, and uses it through the `IDLPlugin` interface;
it never imports a plugin module's functions.
"""

from typing import Any

from .. import ast, errors, generator_common, parse_common, syntax
from .configs import ConfigsPlugin
from .feature_flags import FeatureFlagsPlugin
from .plugin import BlockDesc, IDLPlugin, sorted_registry
from .server_parameters import ServerParametersPlugin

# Bind order and generator emission order, derived from the plugins' `after` edges.
REGISTRY: list[IDLPlugin] = sorted_registry(
    [
        ConfigsPlugin(),
        FeatureFlagsPlugin(),
        ServerParametersPlugin(),
    ]
)

_PLUGINS_BY_NAME: dict[str, IDLPlugin] = {plugin.name: plugin for plugin in REGISTRY}

# Top-level block name -> (owning plugin, block description).
BLOCK_HANDLERS: dict[str, tuple[IDLPlugin, BlockDesc]] = {
    block.name: (plugin, block) for plugin in REGISTRY for block in plugin.blocks
}


def get_plugin(name: str) -> IDLPlugin:
    """Return the registered plugin with the given name.

    This is the only way for code outside the plugins to obtain a plugin, and what comes back is
    an `IDLPlugin`: callers use only the stage interface. Raises KeyError for a name no plugin is
    registered under.
    """
    try:
        return _PLUGINS_BY_NAME[name]
    except KeyError:
        raise KeyError(
            "No plugin named '%s' is registered; registered plugins: %s"
            % (name, ", ".join(sorted(_PLUGINS_BY_NAME)))
        ) from None


def global_key_rules() -> dict[str, Any]:
    """Return the `global` block rules for every plugin-owned key, for the core parser."""
    return {
        key.name: parse_common.RuleDesc("mapping", mapping_parser_func=key.parse_value)
        for plugin in REGISTRY
        for key in plugin.global_keys
    }


def parse_top_level_block(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    first_name: str,
    first_node: Any,
    second_node: Any,
    parse_non_forward_compatible_section: bool,
) -> None:
    """Parse a top-level block owned by a plugin, or report an unknown root node."""
    handler = BLOCK_HANDLERS.get(first_name)

    if handler is None:
        for plugin in REGISTRY:
            if plugin.dispatch_fallback(ctxt, first_name, first_node):
                return
        ctxt.add_unknown_root_node_error(first_node)
        return

    plugin, block = handler
    if block.forward_compatible_only and not parse_non_forward_compatible_section:
        return

    parse_common.parse_mapping(ctxt, spec, second_node, first_name, block.parse_entry)


def merge_imported_specs(root_spec: syntax.IDLSpec, imported_spec: syntax.IDLSpec) -> None:
    """For each plugin, merge an imported file's parsed entries into the importing file's spec."""
    for plugin in REGISTRY:
        plugin.merge_imported_entries(root_spec, imported_spec)


def validate_file(ctxt: errors.ParserContext, file_name: str) -> None:
    """Run each plugin's end-of-file validation, for file-naming policy."""
    for plugin in REGISTRY:
        plugin.validate_file(ctxt, file_name)


def has_mod_visibility(spec: ast.IDLAST) -> bool:
    """Whether any plugin's bound entries declare a module visibility tag."""
    return any(plugin.has_mod_visibility(spec) for plugin in REGISTRY)


def header_includes(spec: ast.IDLAST) -> list[str]:
    """Return the include paths every plugin adds to the generated header, in registry order."""
    return [include for plugin in REGISTRY for include in plugin.header_includes(spec)]


def source_includes(spec: ast.IDLAST) -> list[str]:
    """Return the include paths every plugin adds to the generated source, in registry order."""
    return [include for plugin in REGISTRY for include in plugin.source_includes(spec)]


def emit_header(spec: ast.IDLAST, header_writer: generator_common.HeaderFileWriter) -> None:
    """Let each plugin emit into the generated header, in registry order."""
    for plugin in REGISTRY:
        plugin.emit_header(spec, header_writer)


def emit_source(
    spec: ast.IDLAST, source_writer: generator_common.FileWriter, header_file_name: str
) -> None:
    """Let each plugin emit into the generated source, in registry order."""
    for plugin in REGISTRY:
        plugin.emit_source(spec, source_writer, header_file_name)


def bind_all(
    ctxt: errors.ParserContext, parsed_spec: syntax.IDLSpec, bound_spec: ast.IDLAST
) -> None:
    """Bind each plugin's entries, in registry order.

    A plugin that contributes to another's code generation appends to that plugin's shared list
    as it binds, so the contributions come out in registry order too.
    """
    for plugin in REGISTRY:
        plugin.bind_entries(ctxt, parsed_spec, bound_spec)
