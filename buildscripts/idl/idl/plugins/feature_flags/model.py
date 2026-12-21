# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Feature flags IDL plugin model: the parsed entries, which outside code imports.

The bound entries (what the binder produces) live in `stages.py`, since only the plugin's own
binder and generator use them.
"""

import enum

from ... import common
from ... import syntax as idl_syntax

# ============================================================================
# Parsed entries
# ============================================================================

PLUGIN_NAME = "feature_flags"


class FeatureFlagsEntries:
    """A file's parsed feature_flags entries."""

    def __init__(self) -> None:
        """Construct FeatureFlagsEntries."""
        self.flags: list[FeatureFlag] = []


def entries(spec: idl_syntax.IDLSpec) -> FeatureFlagsEntries:
    """Return the spec's parsed feature flag entries, creating them on first use."""
    return spec.plugins.setdefault(PLUGIN_NAME, FeatureFlagsEntries())


class FeatureFlag(common.SourceLocation):
    """IDL FeatureFlag information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a FeatureFlag."""
        super().__init__(file_name, line, column)

        self.name: str
        self.description: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.default: idl_syntax.Expression | None = None
        self.version: str | None = None
        self.fcv_gated: idl_syntax.Expression | None = None
        self.enable_on_transitional_fcv_UNSAFE: bool | None = None
        self.incremental_rollout_phase: str | None = None
        self.serialize_on_outgoing_requests: bool | None = None
        self.check_against_fcv: str | None = None

    def is_enabled_by_default(self) -> bool:
        """Determine if the flag should be enabled by default, without validating its syntax."""
        if self.incremental_rollout_phase:
            phase = FeatureFlagRolloutPhase.bind(self.incremental_rollout_phase)
            assert phase is not None  # The phase name is valid.
            return phase.is_enabled_by_default()
        assert self.default is not None  # Non-IFR flags must specify a default.
        return self.default.literal == "true"

    def is_unreleased_incremental_rollout(self) -> bool:
        """Determine if the flag is an Incremental Feature Rollout (IFR) flag in the
        'in_development' or 'rollout' state, without validating its syntax.
        """
        if not self.incremental_rollout_phase:
            return False
        phase = FeatureFlagRolloutPhase.bind(self.incremental_rollout_phase)
        assert phase is not None  # The phase name is valid.
        return phase.is_unreleased()

    def is_rollout_phase_incremental_rollout(self) -> bool:
        """Determine if the flag is an IFR flag in the 'rollout' phase, without validating its
        syntax.
        """
        return (
            FeatureFlagRolloutPhase.bind(self.incremental_rollout_phase)
            == FeatureFlagRolloutPhase.ROLLOUT
        )

    def is_incremental_rollout(self) -> bool:
        """Determine if the flag is an IFR flag in any phase (in_development, rollout, or
        release), without validating its syntax.
        """
        if not self.incremental_rollout_phase:
            return False
        phase = FeatureFlagRolloutPhase.bind(self.incremental_rollout_phase)
        return phase is not None and phase != FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT


@enum.unique
class FeatureFlagRolloutPhase(enum.Enum):
    # Normal feature flag; only configurable at startup.
    NOT_FOR_INCREMENTAL_ROLLOUT = enum.auto()
    # Incremental rollout flag for in-development feature; defaults to disabled.
    IN_DEVELOPMENT = enum.auto()
    # Incremental rollout flag for feature that is ready to roll out; defaults to disabled.
    ROLLOUT = enum.auto()
    # Incremental rollout flag for feature that is enabled by default.
    RELEASE = enum.auto()

    @classmethod
    def bind(cls, string_value: str | None) -> "FeatureFlagRolloutPhase | None":
        if string_value is None:
            return None
        bindings = {
            "not_for_incremental_rollout": cls.NOT_FOR_INCREMENTAL_ROLLOUT,
            "in_development": cls.IN_DEVELOPMENT,
            "rollout": cls.ROLLOUT,
            "release": cls.RELEASE,
        }
        return bindings.get(string_value, None)

    def is_enabled_by_default(self) -> bool:
        return self not in (FeatureFlagRolloutPhase.IN_DEVELOPMENT, FeatureFlagRolloutPhase.ROLLOUT)

    def is_unreleased(self) -> bool:
        return self in (FeatureFlagRolloutPhase.IN_DEVELOPMENT, FeatureFlagRolloutPhase.ROLLOUT)

    def __str__(self) -> str:
        bindings = {
            FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT: "not_for_incremental_rollout",
            FeatureFlagRolloutPhase.IN_DEVELOPMENT: "in_development",
            FeatureFlagRolloutPhase.ROLLOUT: "rollout",
            FeatureFlagRolloutPhase.RELEASE: "release",
        }
        return bindings[self]

    def to_camel_case_string(self):
        bindings = {
            FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT: "notForIncrementalRollout",
            FeatureFlagRolloutPhase.IN_DEVELOPMENT: "inDevelopment",
            FeatureFlagRolloutPhase.ROLLOUT: "rollout",
            FeatureFlagRolloutPhase.RELEASE: "release",
        }
        return bindings.get(self)
