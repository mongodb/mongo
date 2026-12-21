# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0

"""Feature flags IDL plugin.

Parses the top-level `feature_flags` block and binds each flag to a server parameter.
"""

import yaml

from ... import ast as idl_ast
from ... import bind_common, errors, parse_common
from ... import syntax as idl_syntax
from ..plugin import BlockDesc, IDLPlugin
from ..server_parameters import stages as sp_stages
from . import model as ff_model

# ============================================================================
# Parser
# ============================================================================


def _parse_feature_flag(
    ctxt: errors.ParserContext,
    spec: idl_syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a feature_flags section in the IDL file."""
    if not ctxt.is_mapping_node(node, "feature_flags"):
        return

    param = ff_model.FeatureFlag(ctxt.file_name, node.start_mark.line, node.start_mark.column)
    param.name = name

    parse_common.generic_parser(
        ctxt,
        node,
        "feature_flags",
        param,
        {
            "description": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
            "cpp_varname": parse_common.RuleDesc("scalar"),
            "mod_visibility": parse_common.RuleDesc("scalar"),
            "default": parse_common.RuleDesc(
                "scalar_or_mapping", mapping_parser_func=parse_common.parse_expression
            ),
            "version": parse_common.RuleDesc("scalar"),
            "fcv_gated": parse_common.RuleDesc(
                "scalar_or_mapping",
                parse_common.RuleDesc.REQUIRED,
                mapping_parser_func=parse_common.parse_expression,
            ),
            "enable_on_transitional_fcv_UNSAFE": parse_common.RuleDesc("bool_scalar"),
            "incremental_rollout_phase": parse_common.RuleDesc("scalar"),
            "serialize_on_outgoing_requests": parse_common.RuleDesc("bool_scalar"),
            "check_against_fcv": parse_common.RuleDesc("scalar"),
        },
    )

    parse_common.validate_mod_visibility(ctxt, param.mod_visibility, node)

    ff_model.entries(spec).flags.append(param)


# ============================================================================
# Binder
# ============================================================================


def _bind_feature_flag_phase(
    ctxt: errors.ParserContext, param: ff_model.FeatureFlag
) -> ff_model.FeatureFlagRolloutPhase | None:
    if param.incremental_rollout_phase is None:
        return ff_model.FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT

    feature_flag_phase = ff_model.FeatureFlagRolloutPhase.bind(param.incremental_rollout_phase)
    if feature_flag_phase is None:
        ctxt.add_invalid_incremental_rollout_phase_value(param, param.incremental_rollout_phase)
        return None

    return feature_flag_phase


def _bind_ifr_feature_flag_default(
    ctxt: errors.ParserContext,
    param: ff_model.FeatureFlag,
    feature_flag_phase: ff_model.FeatureFlagRolloutPhase,
) -> idl_ast.Expression | None:
    # The 'default' value for an IFR flag is determined by its IFR phase. The flag can optionally
    # specify a default value, but it must match the phase's default value.
    default_value = "true" if feature_flag_phase.is_enabled_by_default() else "false"
    if param.default and param.default.literal != default_value:
        ctxt.add_invalid_feature_flag_default_value(
            param.default, str(feature_flag_phase), default_value
        )
        return None

    serialize_version_arg = (
        f', std::string_view{{"{param.version}"}}' if param.serialize_on_outgoing_requests else ""
    )
    expr_for_default = idl_syntax.Expression(param.file_name, param.line, param.column)
    expr_for_default.expr = (
        f'"{param.name}", RolloutPhase::'
        f"{feature_flag_phase.to_camel_case_string()}, {default_value}{serialize_version_arg}"
    )

    bound_expr = bind_common.bind_expression(expr_for_default)
    assert bound_expr is not None  # An expression without a literal always binds.
    bound_expr.export = False
    return bound_expr


def _bind_non_ifr_feature_flag_default(
    ctxt: errors.ParserContext, param: ff_model.FeatureFlag
) -> idl_ast.Expression:
    assert param.default is not None  # Checked by the caller.
    assert param.fcv_gated is not None  # Required by the parser.
    expr_for_default = idl_syntax.Expression(
        param.default.file_name, param.default.line, param.default.column
    )
    if param.fcv_gated.literal == "true":
        expr_for_default.expr = (
            f'{param.default.literal}, std::string_view{{"{param.version or ""}"}}'
        )
        if param.enable_on_transitional_fcv_UNSAFE:
            expr_for_default.expr += ", true"
    else:
        expr_for_default.expr = param.default.literal

    bound_expr = bind_common.bind_expression(expr_for_default)
    assert bound_expr is not None  # An expression without a literal always binds.
    bound_expr.export = False
    return bound_expr


def _bind_feature_flag_cpp_vartype(
    ctxt: errors.ParserContext,
    param: ff_model.FeatureFlag,
    feature_flag_phase: ff_model.FeatureFlagRolloutPhase,
) -> str | None:
    assert param.fcv_gated is not None  # Required by the parser.
    if param.fcv_gated.literal == "true":
        # FCV flags must not also be IFR flags.
        if feature_flag_phase != ff_model.FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT:
            ctxt.add_illegally_fcv_gated_feature_flag(param)
            return None

        if param.check_against_fcv == "legacy_fcv_snapshot_only":
            return "::mongo::LegacyFCVSnapshotOnlyFCVGatedFeatureFlag"
        elif param.check_against_fcv == "operation_fcv_only":
            return "::mongo::OperationFCVOnlyFCVGatedFeatureFlag"
        assert param.check_against_fcv in (
            "operation_fcv_or_fcv_snapshot",
            None,
        ), f"Invalid check_against_fcv value for {param.name}"
        return "::mongo::FCVGatedFeatureFlag"
    elif feature_flag_phase == ff_model.FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT:
        # Non-FCV gated, non IFR flag.
        return "::mongo::BinaryCompatibleFeatureFlag"
    else:
        # IFR flag.
        return "::mongo::IncrementalRolloutFeatureFlag"


def _bind_feature_flag(
    ctxt: errors.ParserContext, param: ff_model.FeatureFlag
) -> sp_stages.BoundServerParameter | None:
    """Bind a FeatureFlag as a serverParameter setting."""
    ast_param = sp_stages.BoundServerParameter()
    ast_param.name = param.name
    ast_param.description = param.description
    ast_param.mod_visibility = param.mod_visibility

    # Choose the feature flag phase.
    feature_flag_phase = _bind_feature_flag_phase(ctxt, param)
    if feature_flag_phase is None:
        return None

    # A feature flag registers through its own ServerParameter subclass, and the generated code
    # needs that subclass's headers.
    ast_param.cpp_storage_class = "FeatureFlagServerParameter"
    ast_param.extra_header_includes = [
        "mongo/db/feature_flag.h",
        "mongo/db/feature_flag_server_parameter.h",
    ]
    if feature_flag_phase != ff_model.FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT:
        ast_param.extra_header_includes.append("mongo/db/incremental_feature_rollout.h")

    # Choose when the feature flag can be set. All features flags can be configured at startup. Only
    # Incremental Feature Rollout (IFR) flags can be toggled at runtime.
    ast_param.set_at = (
        "ServerParameterType::kStartupOnly"
        if feature_flag_phase == ff_model.FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT
        else "ServerParameterType::kStartupAndRuntime"
    )

    # Choose the default value for the flag, and also validate the 'version' field.
    if feature_flag_phase != ff_model.FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT:
        ast_param.default = _bind_ifr_feature_flag_default(ctxt, param, feature_flag_phase)
        if ast_param.default is None:
            return None

        # serialize_on_outgoing_requests requires a version.
        if param.serialize_on_outgoing_requests and not param.version:
            ctxt.add_serialize_on_outgoing_requests_missing_version(param)
            return None
    elif param.default:
        ast_param.default = _bind_non_ifr_feature_flag_default(ctxt, param)

        if param.default.literal == "false" and param.version:
            # Feature flags that default to false must not have a version.
            ctxt.add_feature_flag_default_false_has_version(param)
            return None

        assert param.fcv_gated is not None  # Required by the parser.
        if param.fcv_gated.literal == "true":
            # Feature flags that default to true and should be FCV gated are required to have a
            # version.
            if param.default.literal == "true" and not param.version:
                ctxt.add_feature_flag_default_true_missing_version(param)
                return None

            assert param.description is not None  # Required by the parser.
            if (
                param.enable_on_transitional_fcv_UNSAFE
                and "(Enable on transitional FCV):" not in param.description
            ):
                ctxt.add_feature_flag_enabled_on_transitional_fcv_missing_safety_explanation(param)
                return None

            # serialize_on_outgoing_requests is only allowed on IFR flags.
            if param.serialize_on_outgoing_requests:
                ctxt.add_serialize_on_outgoing_requests_on_non_ifr_flag(param)
                return None
        else:
            # Feature flags that should not be FCV gated must not have unsupported options.
            for option_name in (
                "version",
                "enable_on_transitional_fcv_UNSAFE",
                "check_against_fcv",
            ):
                if getattr(param, option_name):
                    ctxt.add_feature_flag_fcv_gated_false_has_unsupported_option(param, option_name)
                    return None

            # serialize_on_outgoing_requests is only allowed on IFR flags.
            if param.serialize_on_outgoing_requests:
                ctxt.add_serialize_on_outgoing_requests_on_non_ifr_flag(param)
                return None
    else:
        # Non-IFR flags must specify a 'default' value.
        ctxt.add_feature_flag_without_default_value(param)
        return None

    # Choose the cpp_vartype.
    ast_param.cpp_vartype = _bind_feature_flag_cpp_vartype(ctxt, param, feature_flag_phase)
    if ast_param.cpp_vartype is None:
        return None

    ast_param.cpp_varname = param.cpp_varname

    return ast_param


# ============================================================================
# Plugin
# ============================================================================


class FeatureFlagsPlugin(IDLPlugin):
    """The `feature_flags` block."""

    @property
    def name(self) -> str:
        return "feature_flags"

    @property
    def blocks(self) -> tuple[BlockDesc, ...]:
        return (BlockDesc("feature_flags", _parse_feature_flag, forward_compatible_only=True),)

    def bind_entries(
        self,
        ctxt: errors.ParserContext,
        parsed_spec: idl_syntax.IDLSpec,
        bound_spec: idl_ast.IDLAST,
    ) -> None:
        """Lower parsed feature flags, and contribute them to the shared code generation."""
        for feature_flag in ff_model.entries(parsed_spec).flags:
            bound = _bind_feature_flag(ctxt, feature_flag)
            if bound is None:
                continue
            self._bound_params(bound_spec).append(bound)
            sp_stages.contributions(bound_spec).append(bound)

    def has_mod_visibility(self, spec: idl_ast.IDLAST) -> bool:
        return any(param.mod_visibility for param in self._bound_params(spec))

    @staticmethod
    def _bound_params(spec: idl_ast.IDLAST) -> list[sp_stages.BoundServerParameter]:
        """Return the spec's bound feature flags, creating the list on first use."""
        return spec.plugins.setdefault(ff_model.PLUGIN_NAME, [])
