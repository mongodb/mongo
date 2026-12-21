# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Server parameters IDL plugin.

Parses the `server_parameters` block and binds its entries into the plugin's own bound entries,
and generates the C++ for them and for every parameter another plugin contributes, such as a
feature flag.

The package exports only the plugin class. The registry creates the instance and hands it out by
name (`registry.get_plugin("server_parameters")`).
"""

from .stages import ServerParametersPlugin

__all__ = ["ServerParametersPlugin"]
