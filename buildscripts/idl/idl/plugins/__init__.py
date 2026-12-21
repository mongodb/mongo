# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL compiler plugins.

This module only re-exports. The framework types live in `plugin.py`, the registry and the
dispatch through it in `registry.py`, and each plugin in its own subdirectory.
"""

from .plugin import BlockDesc, GlobalKeyDesc, IDLPlugin, sorted_registry
from .registry import (
    BLOCK_HANDLERS,
    REGISTRY,
    bind_all,
    emit_header,
    emit_source,
    global_key_rules,
    has_mod_visibility,
    header_includes,
    merge_imported_specs,
    parse_top_level_block,
    source_includes,
    validate_file,
)

__all__ = [
    "BLOCK_HANDLERS",
    "BlockDesc",
    "GlobalKeyDesc",
    "IDLPlugin",
    "REGISTRY",
    "bind_all",
    "emit_header",
    "emit_source",
    "global_key_rules",
    "has_mod_visibility",
    "header_includes",
    "merge_imported_specs",
    "parse_top_level_block",
    "source_includes",
    "sorted_registry",
    "validate_file",
]
