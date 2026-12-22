# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Metrics IDL plugin.

Parses the `metrics_section`, `metrics_structs`, and `metrics` blocks and validates the parsed
metrics tree at bind time. The plugin generates no code of its own yet.

The package exports only the plugin class. The registry creates the instance and hands it out by
name (`registry.get_plugin("metrics")`).
"""

from .stages import MetricsPlugin

__all__ = ["MetricsPlugin"]
