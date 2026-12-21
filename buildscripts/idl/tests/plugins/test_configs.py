#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Test the configs plugin: its binder."""

from typing import Any

from .. import testcase
from ..context import idl
from .idl_documents import entry_builder

# Cases below only list what differs from this entry. Pass `None` to drop one of its fields.
config_option = entry_builder(
    "configs",
    "foo",
    description="comment",
    arg_vartype="String",
    source="cli",
)


class TestConfigsBinder(testcase.IDLTestcase):
    """Test the binder for the configs plugin."""

    def test_config_option_positive(self) -> None:
        """Positive config option test cases."""
        cases: list[tuple[str, dict[str, Any]]] = [
            (
                "every field",
                dict(
                    short_name="bar",
                    deprecated_name="baz",
                    deprecated_short_name="qux",
                    section="here",
                    cpp_varname="gStringVal",
                    conflicts="bling",
                    requires="blong",
                    hidden=False,
                    default="one",
                    implicit="two",
                    duplicate_behavior="append",
                    source="yaml",
                    positional="1-2",
                    validator=dict(gt=0, lt=100, gte=1, lte=99, callback="doSomething"),
                ),
            ),
            (
                "required fields only",
                dict(arg_vartype="Switch", source="yaml"),
            ),
            (
                "list and enum variants",
                dict(
                    deprecated_name=["baz", "baz"],
                    deprecated_short_name=["bling", "blong"],
                    arg_vartype="StringVector",
                    source=["cli", "ini", "yaml"],
                    conflicts=["a", "b", "c"],
                    requires=["d", "e", "f"],
                    hidden=True,
                    duplicate_behavior="overwrite",
                ),
            ),
            (
                "expressions in default, implicit, and validators",
                dict(
                    description="bar",
                    default=dict(expr="kDefault", is_constexpr=True),
                    implicit=dict(expr="kImplicit", is_constexpr=False),
                    validator=dict(gte=dict(expr="kMinimum"), lte=dict(expr="kMaximum")),
                ),
            ),
        ]
        # Positional variants, with and without an explicit short name.
        for positional in ["1", "1-", "-2", "1-2"]:
            positionally = dict(arg_vartype="Bool", positional=positional)
            cases.append((f"positional {positional}", dict(short_name="foo", **positionally)))
            cases.append((f"positional {positional} with implicit short name", positionally))

        for why, overrides in cases:
            with self.subTest(why):
                self.assert_bind(config_option(**overrides))

    def test_config_option_negative(self) -> None:
        """Negative config option test cases."""
        cases: list[tuple[str, dict[str, Any], str]] = [
            (
                "invalid source",
                dict(arg_vartype="Long", source="json"),
                idl.errors.ERROR_ID_BAD_SOURCE_SPECIFIER,
            ),
            (
                "invalid duplicate_behavior",
                dict(arg_vartype="StringMap", source=["cli", "yaml"], duplicate_behavior="guess"),
                idl.errors.ERROR_ID_BAD_DUPLICATE_BEHAVIOR_SPECIFIER,
            ),
            (
                "short_name with a dot",
                dict(short_name="bar.baz", arg_vartype="Bool"),
                idl.errors.ERROR_ID_INVALID_SHORT_NAME,
            ),
            (
                "deprecated_short_name with a dot",
                dict(short_name="bar", deprecated_short_name="baz.qux", arg_vartype="Long"),
                idl.errors.ERROR_ID_INVALID_SHORT_NAME,
            ),
            # dottedName is not valid as a shortName.
            (
                "positional on a dotted name",
                dict(entry_name="foo.bar", positional="1"),
                idl.errors.ERROR_ID_MISSING_SHORTNAME_FOR_POSITIONAL,
            ),
            # Invalid shortname using boost::po format directly.
            (
                "short_name in boost::po format",
                dict(short_name="foo,f", arg_vartype="Switch"),
                idl.errors.ERROR_ID_INVALID_SHORT_NAME,
            ),
            # Single names require a valid short name.
            (
                "single_name without a short name",
                dict(entry_name="foo.bar", single_name="f", arg_vartype="Switch"),
                idl.errors.ERROR_ID_MISSING_SHORT_NAME_WITH_SINGLE_NAME,
            ),
        ]
        for positional in ["x", "1-2-3", "-2-", "1--3"]:
            cases.append(
                (
                    f"invalid positional {positional}",
                    dict(positional=positional),
                    idl.errors.ERROR_ID_BAD_NUMERIC_RANGE,
                )
            )
        # Invalid single names, must be single alpha char.
        for single_name in ["foo", "1", ".", ""]:
            cases.append(
                (
                    f"invalid single_name {single_name!r}",
                    dict(single_name=single_name, arg_vartype="Switch"),
                    idl.errors.ERROR_ID_INVALID_SINGLE_NAME,
                )
            )

        for why, overrides, error_id in cases:
            with self.subTest(why):
                self.assert_bind_fail(config_option(**overrides), error_id)
