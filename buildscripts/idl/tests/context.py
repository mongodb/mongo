# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""A support module to load idl modules for testing."""

import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))

import idl.ast  # noqa: F401
import idl.binder  # noqa: F401
import idl.common  # noqa: F401
import idl.compiler  # noqa: F401
import idl.errors  # noqa: F401
import idl.generator  # noqa: F401
import idl.parser  # noqa: F401
import idl.plugins  # noqa: F401
import idl.plugins.configs.model  # noqa: F401
import idl.plugins.configs.stages  # noqa: F401
import idl.plugins.feature_flags.model  # noqa: F401
import idl.plugins.feature_flags.stages  # noqa: F401
import idl.plugins.metrics.model  # noqa: F401
import idl.plugins.metrics.stages  # noqa: F401
import idl.plugins.server_parameters.model  # noqa: F401
import idl.plugins.server_parameters.stages  # noqa: F401
import idl.syntax  # noqa: F401
import idl.writer  # noqa: F401
