#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Render IDL documents for the plugin tests from a base entry plus keyword overrides.

A test file states one base entry for its plugin, once, and each case lists only what differs from
it. Passing `None` for a field removes it from the document. Fields keep their order: the base
entry's, then any new ones in the order they were given.

Values render as follows:
    bool, int, float   as the YAML scalar (`8.3` renders unquoted, so YAML reads a float)
    str                double quoted; a str with a newline is a folded `>` block, one line per line
    dict               a nested mapping
    list               a flow sequence of quoted scalars
    Raw                verbatim, for the YAML forms that need to be exact (`null`, a bare date)
"""

import json
from collections.abc import Callable
from typing import Any


class Raw(str):
    """A YAML scalar or flow collection to render exactly as written."""


def _scalar(value: Any) -> str:
    if isinstance(value, Raw):
        return str(value)
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, float)):
        return repr(value)
    if isinstance(value, list):
        return "[" + ", ".join(_scalar(item) for item in value) + "]"
    return json.dumps(value)


def _field(key: str, value: Any, indent: int) -> list[str]:
    pad = " " * indent
    if isinstance(value, dict):
        lines = [f"{pad}{key}:"]
        for sub_key, sub_value in value.items():
            lines += _field(sub_key, sub_value, indent + 4)
        return lines
    if isinstance(value, str) and not isinstance(value, Raw) and "\n" in value:
        return [f"{pad}{key}: >"] + [f"{pad}  {line}" for line in value.split("\n")]
    return [f"{pad}{key}: {_scalar(value)}"]


def render_entry(block: str, name: str, fields: dict[str, Any]) -> str:
    """Render a document holding one entry of a plugin block."""
    lines = [f"{block}:", f"    {json.dumps(name)}:"]
    for key, value in fields.items():
        if value is not None:
            lines += _field(key, value, 8)
    return "\n".join(lines) + "\n"


def entry_builder(block: str, name: str, **base: Any) -> Callable[..., str]:
    """Return `build(entry_name=name, **overrides)`, rendering the base entry with overrides."""

    def build(entry_name: str = name, **overrides: Any) -> str:
        return render_entry(block, entry_name, {**base, **overrides})

    return build
