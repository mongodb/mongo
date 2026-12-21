# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Feature flags IDL plugin.

Parses the `feature_flags` block and binds its flags into the plugin's own bound entries. Each
bound flag is a server parameter, which the plugin contributes to `server_parameters`, whose
generator emits it.

The package exports only the plugin class. The registry creates the instance and hands it out by
name (`registry.get_plugin("feature_flags")`). The flag predicates are methods on the parsed
`FeatureFlag` in `model.py`.
"""

from .stages import FeatureFlagsPlugin

__all__ = ["FeatureFlagsPlugin"]
