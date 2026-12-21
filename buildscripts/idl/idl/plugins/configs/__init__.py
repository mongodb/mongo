# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Configs IDL plugin.

Parses the top-level `configs` block and the `configs` key under `global`, binds both, and
generates the option registration and storage functions for them.

The package exports only the plugin class. The registry creates the instance and hands it out by
name (`registry.get_plugin("configs")`).
"""

from .stages import ConfigsPlugin

__all__ = ["ConfigsPlugin"]
