#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Test the feature_flags plugin: its parser, binder and generator."""

from collections.abc import Sequence
from textwrap import dedent
from typing import Any

from .. import testcase
from ..context import idl
from .idl_documents import entry_builder

# Cases below only list what differs from this entry. Pass `None` to drop one of its fields.
flag = entry_builder(
    "feature_flags",
    "featureFlagToaster",
    description="Make toast",
    cpp_varname="gToaster",
    default=False,
    fcv_gated=False,
)

# A description with the safety explanation `enable_on_transitional_fcv_UNSAFE` requires.
TRANSITIONAL_DESCRIPTION = "Make toast\n(Enable on transitional FCV): Lorem ipsum dolor sit amet"


INCREMENTAL_ROLLOUT_HEADER = "mongo/db/incremental_feature_rollout.h"


class TestFeatureFlagsParser(testcase.IDLTestcase):
    """Test the parser for the feature_flags plugin."""

    def test_feature_flag(self) -> None:
        """Test feature flag."""

        # Missing fcv_gated
        self.assert_parse_fail(flag(fcv_gated=None), idl.errors.ERROR_ID_MISSING_REQUIRED_FIELD)


class TestFeatureFlagsBinder(testcase.IDLTestcase):
    """Test the binder for the feature_flags plugin."""

    def test_feature_flag(self) -> None:
        """Test feature flag checks around version."""
        cases: list[tuple[str, dict[str, Any], str | None]] = [
            # feature flag can default to false without a version (fcv_gated can be true or false)
            ("default false, not fcv_gated", {}, None),
            ("default false, fcv_gated", dict(fcv_gated=True), None),
            # if fcv_gated: true, feature flag can default to true with a version
            (
                "fcv_gated default true with a version",
                dict(default=True, version=123, fcv_gated=True),
                None,
            ),
            # if fcv_gated: false, we do not need a version
            ("not fcv_gated default true needs no version", dict(default=True), None),
            # IFR flag does not need a default or version
            (
                "IFR flag needs no default",
                dict(incremental_rollout_phase="release", default=None),
                None,
            ),
            # IFR flag can specify a compatible version
            (
                "IFR release flag may default to true",
                dict(incremental_rollout_phase="release", default=True),
                None,
            ),
            # explicitly mark non-IFR flag
            (
                "explicit non-IFR flag",
                dict(
                    incremental_rollout_phase="not_for_incremental_rollout",
                    default=True,
                    version=123,
                    fcv_gated=True,
                ),
                None,
            ),
            # if fcv_gated: true and default: true, a version is required
            (
                "fcv_gated default true needs a version",
                dict(default=True, fcv_gated=True),
                idl.errors.ERROR_ID_FEATURE_FLAG_DEFAULT_TRUE_MISSING_VERSION,
            ),
            # false is not allowed with a version and fcv_gated: true
            (
                "default false with a version, fcv_gated",
                dict(version=123, fcv_gated=True),
                idl.errors.ERROR_ID_FEATURE_FLAG_DEFAULT_FALSE_HAS_VERSION,
            ),
            # false is not allowed with a version and fcv_gated: false
            (
                "default false with a version, not fcv_gated",
                dict(version=123),
                idl.errors.ERROR_ID_FEATURE_FLAG_DEFAULT_FALSE_HAS_VERSION,
            ),
            # if fcv_gated is false, a version is not allowed
            (
                "version on a not fcv_gated flag",
                dict(default=True, version=123),
                idl.errors.ERROR_ID_FEATURE_FLAG_SHOULD_BE_FCV_GATED_FALSE_HAS_UNSUPPORTED_OPTION,
            ),
            # if fcv_gated is false, enable_on_transitional_fcv_UNSAFE is not allowed
            (
                "enable_on_transitional_fcv_UNSAFE on a not fcv_gated flag",
                dict(
                    default=True,
                    description=TRANSITIONAL_DESCRIPTION,
                    enable_on_transitional_fcv_UNSAFE=True,
                ),
                idl.errors.ERROR_ID_FEATURE_FLAG_SHOULD_BE_FCV_GATED_FALSE_HAS_UNSUPPORTED_OPTION,
            ),
            # if fcv_gated: true, enable_on_transitional_fcv_UNSAFE is allowed
            (
                "enable_on_transitional_fcv_UNSAFE on an fcv_gated flag",
                dict(
                    default=True,
                    version=123,
                    fcv_gated=True,
                    description=TRANSITIONAL_DESCRIPTION,
                    enable_on_transitional_fcv_UNSAFE=True,
                ),
                None,
            ),
            # if enable_on_transitional_fcv_UNSAFE: true, the description must contain a
            # "(Enable on transitional FCV): ..." text explaining why the usage is safe
            (
                "enable_on_transitional_fcv_UNSAFE without a safety explanation",
                dict(
                    default=True,
                    version=123,
                    fcv_gated=True,
                    enable_on_transitional_fcv_UNSAFE=True,
                ),
                idl.errors.ERROR_ID_FEATURE_FLAG_ENABLED_ON_TRANSITIONAL_FCV_MISSING_SAFETY_EXPLANATION,
            ),
            # if fcv_gated is false, check_against_fcv is not allowed
            (
                "check_against_fcv on a not fcv_gated flag",
                dict(default=True, check_against_fcv="operation_fcv_only"),
                idl.errors.ERROR_ID_FEATURE_FLAG_SHOULD_BE_FCV_GATED_FALSE_HAS_UNSUPPORTED_OPTION,
            ),
            # if fcv_gated: true, check_against_fcv is allowed
            (
                "check_against_fcv on an fcv_gated flag",
                dict(fcv_gated=True, check_against_fcv="operation_fcv_only"),
                None,
            ),
            # incremental_rollout_phase must have a valid value
            (
                "invalid incremental_rollout_phase",
                dict(incremental_rollout_phase="waning_gibbous", default=None),
                idl.errors.ERROR_ID_INCREMENTAL_ROLLOUT_PHASE_INVALID_VALUE,
            ),
            # IFR flag with serialize_on_outgoing_requests + version
            (
                "IFR flag with serialize_on_outgoing_requests and a version",
                dict(
                    incremental_rollout_phase="in_development",
                    default=None,
                    serialize_on_outgoing_requests=True,
                    version=8.3,
                ),
                None,
            ),
            # serialize_on_outgoing_requests: true without version
            (
                "serialize_on_outgoing_requests without a version",
                dict(
                    incremental_rollout_phase="in_development",
                    default=None,
                    serialize_on_outgoing_requests=True,
                ),
                idl.errors.ERROR_ID_SERIALIZE_ON_OUTGOING_REQUESTS_MISSING_VERSION,
            ),
            # serialize_on_outgoing_requests not allowed on non-IFR flags
            (
                "serialize_on_outgoing_requests on a non-IFR flag",
                dict(default=True, serialize_on_outgoing_requests=True),
                idl.errors.ERROR_ID_SERIALIZE_ON_OUTGOING_REQUESTS_ON_NON_IFR_FLAG,
            ),
            # if set for incremental feature rollout (IFR), version not allowed
            (
                "fcv_gated IFR flag",
                dict(incremental_rollout_phase="release", default=True, fcv_gated=True),
                idl.errors.ERROR_ID_ILLEGALLY_FCV_GATED_FEATURE_FLAG,
            ),
            # incremental_rollout_phase must not specify incompatible default
            (
                "in_development IFR flag defaulting to true",
                dict(incremental_rollout_phase="in_development", default=True),
                idl.errors.ERROR_ID_INCREMENTAL_FEATURE_FLAG_DEFAULT_VALUE,
            ),
            # A 'rollout' flag is disabled by default, so it must not specify 'default: true'
            (
                "rollout IFR flag defaulting to true",
                dict(incremental_rollout_phase="rollout", default=True),
                idl.errors.ERROR_ID_INCREMENTAL_FEATURE_FLAG_DEFAULT_VALUE,
            ),
            # default required for non-IFR feature flag
            (
                "non-IFR flag without a default",
                dict(default=None, fcv_gated=True),
                idl.errors.ERROR_ID_FEATURE_FLAG_WITHOUT_DEFAULT_VALUE,
            ),
        ]
        for why, overrides, error_id in cases:
            with self.subTest(why):
                if error_id is None:
                    self.assert_bind(flag(**overrides))
                else:
                    self.assert_bind_fail(flag(**overrides), error_id)

    def test_import_drops_flags(self) -> None:
        """Imported files' feature flags are not merged into the root spec."""
        parsed_doc = self._parse(
            dedent("""
            imports:
                - "flags.idl"

            global:
                cpp_namespace: 'mongo'
            """),
            testcase.DictionaryImportResolver({"flags.idl": flag(entry_name="importedFlag")}),
        )

        self._assert_parse(doc_str="", parsed_doc=parsed_doc)
        assert parsed_doc.spec is not None  # Checked by _assert_parse.
        self.assertEqual(idl.plugins.feature_flags.model.entries(parsed_doc.spec).flags, [])

    def test_ifr_phase_helpers(self) -> None:
        """Test the phase predicates used by resmoke to classify IFR feature flags."""
        expected = {
            # phase: (enabled by default, unreleased, rollout phase, IFR)
            "in_development": (False, True, False, True),
            "rollout": (False, True, True, True),
            "release": (True, False, False, True),
        }
        for phase, (enabled, unreleased, rollout, ifr) in expected.items():
            with self.subTest(phase=phase):
                flag = idl.plugins.feature_flags.model.FeatureFlag("test.idl", 1, 1)
                flag.incremental_rollout_phase = phase
                self.assertEqual(
                    flag.is_enabled_by_default(),
                    enabled,
                )
                self.assertEqual(
                    flag.is_unreleased_incremental_rollout(),
                    unreleased,
                )
                self.assertEqual(
                    flag.is_rollout_phase_incremental_rollout(),
                    rollout,
                )
                self.assertEqual(
                    flag.is_incremental_rollout(),
                    ifr,
                )

        # A flag with no phase is not an IFR flag. assertIs pins that each predicate answers
        # with False rather than the falsy phase value itself.
        flag = idl.plugins.feature_flags.model.FeatureFlag("test.idl", 1, 1)
        self.assertIs(
            flag.is_rollout_phase_incremental_rollout(),
            False,
        )
        self.assertIs(
            flag.is_unreleased_incremental_rollout(),
            False,
        )
        self.assertIs(flag.is_incremental_rollout(), False)


class TestFeatureFlagsGenerator(testcase.IDLTestcase):
    """Test the generator for the feature_flags plugin."""

    def assert_flag_generates(
        self, header: Sequence[str], source: Sequence[str], **overrides: object
    ) -> None:
        """Generate `flag(**overrides)` and check the header and source contain what is given.

        Every flag also registers its server parameter, and only an IFR flag (one with an
        `incremental_rollout_phase`) pulls in the incremental rollout header.
        """
        name = str(overrides.get("entry_name", "featureFlagToaster"))
        cpp_varname = str(overrides.get("cpp_varname", "gToaster"))
        generated_header, generated_source = self.assert_generate_with_basic_types(
            flag(**overrides)
        )

        self.assertStringsInFile(generated_header, header)
        if "incremental_rollout_phase" in overrides:
            self.assertStringsInFile(generated_header, [INCREMENTAL_ROLLOUT_HEADER])
        else:
            self.assertStringNotInFile(generated_header, INCREMENTAL_ROLLOUT_HEADER)
        self.assertStringsInFile(generated_source, source)
        self.assertStringsInFile(
            generated_source,
            [f'<FeatureFlagServerParameter>("{name}", &{cpp_varname});'],
        )

    def test_binary_compatible_feature_flag_disabled_by_default(self) -> None:
        """Test generation of a disabled by default binary-compatible feature flag"""
        self.assert_flag_generates(
            header=["mongo::BinaryCompatibleFeatureFlag gToaster;"],
            source=["mongo::BinaryCompatibleFeatureFlag gToaster{false};"],
        )

    def test_binary_compatible_feature_flag_enabled_by_default(self) -> None:
        """Test generation of an enabled by default binary-compatible feature flag"""
        self.assert_flag_generates(
            default=True,
            header=["mongo::BinaryCompatibleFeatureFlag gToaster;"],
            source=["mongo::BinaryCompatibleFeatureFlag gToaster{true};"],
        )

    def test_fcv_gated_feature_flag_disabled_on_all_versions_by_default(self) -> None:
        """Test generation of an FCV-gated feature flag disabled by default for all versions"""
        self.assert_flag_generates(
            fcv_gated=True,
            header=["mongo::FCVGatedFeatureFlag gToaster;"],
            source=['mongo::FCVGatedFeatureFlag gToaster{false, std::string_view{""}};'],
        )

    def test_fcv_gated_feature_flag_enabled_since_version(self) -> None:
        """Test generation of an FCV-gated feature flag enabled since a specified version"""
        self.assert_flag_generates(
            description=TRANSITIONAL_DESCRIPTION,
            default=True,
            version=123,
            fcv_gated=True,
            header=["mongo::FCVGatedFeatureFlag gToaster;"],
            source=['mongo::FCVGatedFeatureFlag gToaster{true, std::string_view{"123"}};'],
        )

    def test_fcv_gated_feature_flag_disabled_on_all_versions_by_default_with_enable_on_transitional_fcv(
        self,
    ) -> None:
        """Test generation of an FCV-gated feature flag that specifies to transition on kUpgrading"""
        self.assert_flag_generates(
            description=TRANSITIONAL_DESCRIPTION,
            default=True,
            version=123,
            fcv_gated=True,
            enable_on_transitional_fcv_UNSAFE=True,
            header=["mongo::FCVGatedFeatureFlag gToaster;"],
            source=['mongo::FCVGatedFeatureFlag gToaster{true, std::string_view{"123"}, true};'],
        )

    def test_fcv_gated_feature_flag_disabled_on_all_versions_by_default_with_enable_on_transitional_fcv_false(
        self,
    ) -> None:
        """Test that the generation of an FCV-gated feature flag that specifies enable_on_transitional_fcv_UNSAFE: false is equivalent to the default"""
        self.assert_flag_generates(
            default=True,
            version=123,
            fcv_gated=True,
            enable_on_transitional_fcv_UNSAFE=False,
            header=["mongo::FCVGatedFeatureFlag gToaster;"],
            source=['mongo::FCVGatedFeatureFlag gToaster{true, std::string_view{"123"}};'],
        )

    def test_operation_fcv_only_fcv_gated_feature_flag(self) -> None:
        """Test generation of an FCV-gated feature flag that can only be checked against an Operation FCV"""
        self.assert_flag_generates(
            entry_name="featureFlagOnlyOFCV",
            cpp_varname="gOnlyOFCV",
            default=True,
            version=123,
            fcv_gated=True,
            check_against_fcv="operation_fcv_only",
            header=["mongo::OperationFCVOnlyFCVGatedFeatureFlag gOnlyOFCV;"],
            source=[
                'mongo::OperationFCVOnlyFCVGatedFeatureFlag gOnlyOFCV{true, std::string_view{"123"}};'
            ],
        )

    def test_legacy_fcv_snapshot_only_fcv_gated_feature_flag(self) -> None:
        """Test generation of an FCV-gated feature flag that uses the legacy feature flag API"""
        self.assert_flag_generates(
            entry_name="featureFlagLegacyAPIToaster",
            cpp_varname="gLegacyAPIToaster",
            default=True,
            version=123,
            fcv_gated=True,
            check_against_fcv="legacy_fcv_snapshot_only",
            header=["mongo::LegacyFCVSnapshotOnlyFCVGatedFeatureFlag gLegacyAPIToaster;"],
            source=[
                'mongo::LegacyFCVSnapshotOnlyFCVGatedFeatureFlag gLegacyAPIToaster{true, std::string_view{"123"}};'
            ],
        )

    def test_in_development_incremental_feature_rollout_flag(self) -> None:
        """Test generation of an Incremental Feature Rollout (IFR) feature flag"""
        self.assert_flag_generates(
            incremental_rollout_phase="in_development",
            default=None,
            header=["mongo::IncrementalRolloutFeatureFlag gToaster;"],
            source=[
                'mongo::IncrementalRolloutFeatureFlag gToaster{"featureFlagToaster", RolloutPhase::inDevelopment, false};'
            ],
        )

    def test_rollout_incremental_feature_rollout_flag(self) -> None:
        """Test generation of an Incremental Feature Rollout (IFR) feature flag"""
        self.assert_flag_generates(
            incremental_rollout_phase="rollout",
            default=None,
            header=["mongo::IncrementalRolloutFeatureFlag gToaster;"],
            source=[
                'mongo::IncrementalRolloutFeatureFlag gToaster{"featureFlagToaster", RolloutPhase::rollout, false};'
            ],
        )

    def test_release_incremental_feature_rollout_flag(self) -> None:
        """Test generation of an Incremental Feature Rollout (IFR) feature flag"""
        self.assert_flag_generates(
            incremental_rollout_phase="release",
            default=None,
            header=["mongo::IncrementalRolloutFeatureFlag gToaster;"],
            source=[
                'mongo::IncrementalRolloutFeatureFlag gToaster{"featureFlagToaster", RolloutPhase::release, true};'
            ],
        )

    def test_ifr_flag_with_serialize_on_outgoing_requests(self) -> None:
        """Test generation of an IFR flag with serialize_on_outgoing_requests + version"""
        self.assert_flag_generates(
            incremental_rollout_phase="in_development",
            default=None,
            serialize_on_outgoing_requests=True,
            version=8.3,
            header=["mongo::IncrementalRolloutFeatureFlag gToaster;"],
            source=[
                'mongo::IncrementalRolloutFeatureFlag gToaster{"featureFlagToaster", RolloutPhase::inDevelopment, false, std::string_view{"8.3"}};'
            ],
        )
