# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0

"""Server parameters IDL plugin.

Parses the top-level `server_parameters` block, binds it, and generates every server parameter,
including those contributed by other plugins.

This plugin owns the bound `BoundServerParameter` type because a server parameter is what it
generates. Another plugin whose entries also lower to one imports it from here and appends to
`contributions()`; the feature flags plugin does. The type carries no grammar-specific state, so a
plugin that needs the generated C++ to differ says so through `cpp_storage_class` and
`extra_header_includes` rather than a field naming that plugin.
"""

import hashlib
import math
from typing import Any

import yaml

from ... import ast as idl_ast
from ... import bind_common, common, errors, generator_common, parse_common
from ... import syntax as idl_syntax
from ..plugin import BlockDesc, IDLPlugin
from . import model as sp_model

# ============================================================================
# Bound entries
# ============================================================================


_CONTRIBUTIONS_KEY = "__bound_parameters__"


class BoundServerParameterClass:
    """ServerParameter as C++ class specialization."""

    def __init__(self) -> None:
        """Construct a BoundServerParameterClass."""
        self.name: str
        self.data: str | None = None
        self.override_ctor: bool = False
        self.override_set: bool = False
        self.override_validate: bool = False
        self.override_warn_if_deprecated: bool = False


class BoundServerParameter:
    """IDL ServerParameter setting."""

    def __init__(self) -> None:
        """Construct a BoundServerParameter."""
        self.name: str
        self.set_at: str | None = None
        self.description: str | None = None
        self.cpp_class: BoundServerParameterClass | None = None
        self.cpp_vartype: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.condition: idl_ast.Condition | None = None
        self.redact: bool = False
        self.omit_in_ftdc: bool = False
        self.test_only: bool = False
        self.deprecated_name: list[str] = []
        self.default: idl_ast.Expression | None = None
        # The ServerParameter subclass that wraps this parameter's storage, constructed as
        # `cpp_storage_class(name, &cpp_varname)`. None uses IDLServerParameterWithStorage.
        self.cpp_storage_class: str | None = None

        # Header includes the generated code for this parameter needs, beyond the ones every
        # server parameter needs.
        self.extra_header_includes: list[str] = []

        # Only valid if cpp_varname is specified.
        self.validator: idl_ast.Validator | None = None
        self.on_update: str | None = None

        self.is_deprecated: bool = False

        self.annotations: dict[str, Any] | None = None


def contributions(spec: idl_ast.IDLAST) -> list[BoundServerParameter]:
    """
    Return the bound parameters every plugin contributed to the shared code generation.

    The list is filled during binding, in bind order, so reading it needs no plugin registry.
    """
    return spec.plugins.setdefault(_CONTRIBUTIONS_KEY, [])


def _bound_params(spec: idl_ast.IDLAST) -> list[BoundServerParameter]:
    """Return the spec's bound server parameters, creating the list on first use."""
    return spec.plugins.setdefault(sp_model.PLUGIN_NAME, [])


# ============================================================================
# Parser
# ============================================================================


def _parse_server_parameter_class(
    ctxt: errors.ParserContext, node: yaml.nodes.ScalarNode | yaml.nodes.MappingNode
) -> sp_model.ServerParameterClass:
    """Parse a server_parameter.cpp_class as either a scalar or a mapping."""
    spc = sp_model.ServerParameterClass(
        ctxt.file_name, node.start_mark.line, node.start_mark.column
    )

    if node.id == "scalar":
        spc.name = node.value
        return spc

    parse_common.generic_parser(
        ctxt,
        node,
        "cpp_class",
        spc,
        {
            "name": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
            "data": parse_common.RuleDesc("scalar"),
            "override_ctor": parse_common.RuleDesc("bool_scalar"),
            "override_set": parse_common.RuleDesc("bool_scalar"),
            "override_validate": parse_common.RuleDesc("bool_scalar"),
            "override_warn_if_deprecated": parse_common.RuleDesc("bool_scalar"),
        },
    )

    return spc


def _parse_annotations(ctxt: errors.ParserContext, node: yaml.nodes.MappingNode) -> dict[str, Any]:
    """Parse an annotations block as an opaque YAML mapping."""
    constructor = yaml.constructor.SafeConstructor()
    return constructor.construct_object(node, deep=True)


def _parse_server_parameter(
    ctxt: errors.ParserContext,
    spec: idl_syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a server_parameters section in the IDL file."""
    if not ctxt.is_mapping_node(node, "server_parameters"):
        return

    param = sp_model.ServerParameter(ctxt.file_name, node.start_mark.line, node.start_mark.column)
    param.name = name

    # Declare as local to avoid ugly formatting with long line.
    map_class = _parse_server_parameter_class

    parse_common.generic_parser(
        ctxt,
        node,
        "server_parameters",
        param,
        {
            "set_at": parse_common.RuleDesc("scalar_or_sequence", parse_common.RuleDesc.REQUIRED),
            "description": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
            "cpp_vartype": parse_common.RuleDesc("scalar"),
            "cpp_varname": parse_common.RuleDesc("scalar"),
            "mod_visibility": parse_common.RuleDesc("scalar"),
            "condition": parse_common.RuleDesc(
                "mapping", mapping_parser_func=parse_common.parse_condition
            ),
            "redact": parse_common.RuleDesc("required_bool_scalar", parse_common.RuleDesc.REQUIRED),
            "default": parse_common.RuleDesc(
                "scalar_or_mapping", mapping_parser_func=parse_common.parse_expression
            ),
            "test_only": parse_common.RuleDesc("bool_scalar"),
            "deprecated_name": parse_common.RuleDesc("scalar_or_sequence"),
            "validator": parse_common.RuleDesc(
                "mapping", mapping_parser_func=parse_common.parse_validator
            ),
            "on_update": parse_common.RuleDesc("scalar"),
            "omit_in_ftdc": parse_common.RuleDesc("bool_scalar"),
            "cpp_class": parse_common.RuleDesc("scalar_or_mapping", mapping_parser_func=map_class),
            "is_deprecated": parse_common.RuleDesc("bool_scalar"),
            "annotations": parse_common.RuleDesc("mapping", mapping_parser_func=_parse_annotations),
        },
    )

    parse_common.validate_mod_visibility(ctxt, param.mod_visibility, node)

    sp_model.entries(spec).params.append(param)


# ============================================================================
# Binder
# ============================================================================


def _bind_server_parameter_class(
    ctxt: errors.ParserContext,
    ast_param: BoundServerParameter,
    param: sp_model.ServerParameter,
) -> BoundServerParameter | None:
    """Bind and validate ServerParameter attributes specific to specialized ServerParameters."""

    # Fields specific to bound and unbound standard params.
    for field in ["cpp_vartype", "cpp_varname", "on_update", "validator"]:
        if getattr(param, field) is not None:
            ctxt.add_server_parameter_invalid_attr(param, field, "specialized")
            return None

    # Fields specific to specialized stroage.
    cls = param.cpp_class
    assert cls is not None  # The caller chose this binding because cpp_class is set.
    assert cls.name is not None  # Required by the parser.

    if param.default is not None:
        if not param.default.is_constexpr:
            ctxt.add_server_parameter_invalid_attr(
                param, "default.is_constexpr=false", "specialized"
            )
            return None

        ast_param.default = bind_common.bind_expression(param.default)
        if ast_param.default is None:
            return None

    ast_param.cpp_class = BoundServerParameterClass()
    ast_param.cpp_class.name = cls.name
    ast_param.cpp_class.data = cls.data
    ast_param.cpp_class.override_ctor = cls.override_ctor
    ast_param.cpp_class.override_validate = cls.override_validate
    ast_param.cpp_class.override_warn_if_deprecated = cls.override_warn_if_deprecated

    # If set_at is cluster, then set must be overridden. Otherwise, use the parsed value.
    ast_param.cpp_class.override_set = True if param.set_at == ["cluster"] else cls.override_set

    return ast_param


def _bind_server_parameter_with_storage(
    ctxt: errors.ParserContext,
    ast_param: BoundServerParameter,
    param: sp_model.ServerParameter,
) -> BoundServerParameter | None:
    """Bind and validate ServerParameter attributes specific to bound ServerParameters."""

    # Fields specific to specialized and unbound standard params.
    for field in ["cpp_class"]:
        if getattr(param, field) is not None:
            ctxt.add_server_parameter_invalid_attr(param, field, "bound")
            return None

    ast_param.cpp_vartype = param.cpp_vartype
    ast_param.cpp_varname = param.cpp_varname
    ast_param.on_update = param.on_update

    if param.default:
        ast_param.default = bind_common.bind_expression(param.default)
        if ast_param.default is None:
            return None

    if param.validator:
        ast_param.validator = bind_common.bind_validator(ctxt, param.validator)
        if ast_param.validator is None:
            return None

    return ast_param


def _bind_server_parameter_set_at(
    ctxt: errors.ParserContext, param: sp_model.ServerParameter
) -> str | None:
    """Translate set_at options to C++ enum value."""
    assert param.set_at is not None  # Required by the parser.

    if param.set_at == ["readonly"]:
        # Readonly may not be mixed with startup or runtime
        return "ServerParameterType::kReadOnly"

    if param.set_at == ["cluster"]:
        # Cluster-wide parameters may not be mixed with startup or runtime.
        # They are implicitly runtime-only.
        return "ServerParameterType::kClusterWide"

    set_at = 0
    for psa in param.set_at:
        if psa.lower() == "startup":
            set_at |= 1
        elif psa.lower() == "runtime":
            set_at |= 2
        else:
            ctxt.add_bad_setat_specifier(param, psa)
            return None

    mask_to_text = {
        1: "ServerParameterType::kStartupOnly",
        2: "ServerParameterType::kRuntimeOnly",
        3: "ServerParameterType::kStartupAndRuntime",
    }

    if set_at in mask_to_text:
        return mask_to_text[set_at]

    # Can't happen based on above logic.
    ctxt.add_bad_setat_specifier(param, ",".join(param.set_at))
    return None


def _bind_server_parameter(
    ctxt: errors.ParserContext, param: sp_model.ServerParameter
) -> BoundServerParameter | None:
    """Bind a serverParameter setting."""
    ast_param = BoundServerParameter()
    ast_param.name = param.name
    ast_param.description = param.description
    ast_param.condition = bind_common.bind_condition(
        param.condition, condition_for="server_parameter"
    )
    ast_param.redact = bool(param.redact)
    ast_param.test_only = param.test_only
    ast_param.deprecated_name = param.deprecated_name
    ast_param.mod_visibility = param.mod_visibility

    # The omit_in_ftdc flag can only be enabled for cluster parameters.
    if param.omit_in_ftdc is not None and param.set_at != ["cluster"]:
        assert param.set_at is not None  # Required by the parser.
        ctxt.add_server_parameter_invalid_attr(param, "omit_in_ftdc=True", "".join(param.set_at))
        return None

    # If omit_in_ftdc is None (it has not been set) for a cluster parameter, then emit an error.
    if param.omit_in_ftdc is None and param.set_at == ["cluster"]:
        ctxt.add_server_parameter_required_attr(param, "omit_in_ftdc", "cluster")

    ast_param.omit_in_ftdc = bool(param.omit_in_ftdc)

    ast_param.is_deprecated = param.is_deprecated
    ast_param.annotations = param.annotations

    ast_param.set_at = _bind_server_parameter_set_at(ctxt, param)
    if ast_param.set_at is None:
        return None

    if param.cpp_class:
        return _bind_server_parameter_class(ctxt, ast_param, param)
    elif param.cpp_varname:
        return _bind_server_parameter_with_storage(ctxt, ast_param, param)
    else:
        ctxt.add_server_parameter_required_attr(param, "cpp_varname", "server_parameter")
        return None


def _bind_server_parameters(
    ctxt: errors.ParserContext, parsed_spec: idl_syntax.IDLSpec, bound_spec: idl_ast.IDLAST
) -> None:
    """Bind parsed server parameters, and contribute them to the shared code generation."""
    for server_parameter in sp_model.entries(parsed_spec).params:
        bound = _bind_server_parameter(ctxt, server_parameter)
        if bound is None:
            continue
        _bound_params(bound_spec).append(bound)
        contributions(bound_spec).append(bound)


# ============================================================================
# Generator
# ============================================================================


def _server_parameter_header_includes(params: list[BoundServerParameter]) -> list[str]:
    """Return the header includes needed to declare the given server parameters."""
    if not params:
        return []

    includes: list[str] = []

    if any(param.condition and param.condition.feature_flag for param in params):
        includes.append("mongo/db/feature_flag.h")
        includes.append("mongo/db/feature_flag_server_parameter.h")

    if any(param.condition and param.condition.min_fcv for param in params):
        includes.append("mongo/db/feature_compatibility_version_parser.h")

    includes.append("mongo/db/server_parameter.h")
    includes.append("mongo/db/server_parameter_with_storage.h")

    for param in params:
        includes.extend(param.extra_header_includes)

    # A header a parameter asks for may already be in the list, or asked for by another parameter.
    return list(dict.fromkeys(includes))


def _gen_server_parameter_class(
    w: generator_common.HeaderFileWriter, scp: BoundServerParameter
) -> None:
    """Generate a C++ class definition for a ServerParameter."""
    if scp.cpp_class is None:
        return

    cls = scp.cpp_class

    with w.block(
        f"class {common.make_mod_tag(scp.mod_visibility)}{cls.name} : public ServerParameter {{",
        "};",
    ):
        w.write_unindented_line("public:")
        if scp.default is not None:
            w.write_line("static constexpr auto kDataDefault = %s;" % (scp.default.expr))

        if cls.override_ctor:
            # Explicit custom constructor.
            w.write_line(cls.name + "(std::string_view name, ServerParameterType spt);")
        else:
            # Inherit base constructor.
            w.write_line("using ServerParameter::ServerParameter;")
        w.write_empty_line()

        w.write_line("void append(OperationContext*, BSONObjBuilder*, std::string_view) final;")
        if cls.override_set:
            w.write_line("Status set(const BSONElement&) final;")
        if cls.override_warn_if_deprecated:
            w.write_line("void warnIfDeprecated(std::string_view action) final;")
        w.write_line("Status setFromString(std::string_view) final;")

        # If override_validate is set, provide an override definition. Otherwise, it will inherit
        # from the base ServerParameter implementation.
        if cls.override_validate:
            w.write_line("Status validate(const BSONElement&) const final;")

        # The reset() and getClusterParameterTime() methods must be custom implemented for
        # specialized cluster server parameters. Provide the declarations here.
        if scp.set_at == "ServerParameterType::kClusterWide":
            w.write_line("Status reset() final;")
            w.write_line("LogicalTime getClusterParameterTime() const final;")

        if cls.data is not None:
            w.write_empty_line()
            if scp.default is not None:
                w.write_line("%s _data{kDataDefault};" % (cls.data))
            else:
                w.write_line("%s _data;" % (cls.data))

    w.write_empty_line()


def _gen_server_parameter_declarations(
    w: generator_common.HeaderFileWriter, params: list[BoundServerParameter]
) -> None:
    """Generate the header declarations for each server parameter."""
    for scp in params:
        if scp.cpp_class is None:
            w.gen_exported_constexpr(
                scp.name, "Default", scp.default, scp.condition, scp.mod_visibility
            )
        w.write_line(
            f'{common.make_mod_tag(scp.mod_visibility)}constexpr inline std::string_view {common.get_constant(scp.name + "Name")} = "{scp.name}";'
        )
        w.gen_extern_declaration(
            scp.cpp_vartype, scp.cpp_varname, scp.condition, scp.mod_visibility
        )
        _gen_server_parameter_class(w, scp)


def _gen_annotations_scalar(
    w: generator_common.FileWriter, builder: str, key: str | None, value: Any
) -> None:
    """Emit an append call for a scalar value."""
    if isinstance(value, bool):
        literal = "true" if value else "false"
    elif isinstance(value, int):
        literal = str(value)
    elif isinstance(value, float):
        if not math.isfinite(value):
            raise ValueError(
                f"Unsupported annotation value {value!r} for key {key!r}: "
                f"NaN and infinity are not valid C++ literals."
            )
        literal = str(value)
    elif isinstance(value, str):
        literal = generator_common.encaps(value)
    else:
        raise ValueError(
            f"Unsupported annotation type {type(value).__name__} for {key}: "
            f"expected bool, int, float, or str."
        )

    if key:
        w.write_line("%s.append(%s, %s);" % (builder, key, literal))
    else:
        w.write_line("%s.append(%s);" % (builder, literal))


def _gen_annotations_null(w: generator_common.FileWriter, builder: str, key: str | None) -> None:
    """Emit an appendNull call."""
    if key:
        w.write_line("%s.appendNull(%s);" % (builder, key))
    else:
        w.write_line("%s.appendNull();" % builder)


def _gen_annotations_arr(
    w: generator_common.FileWriter, builder: str, key: str | None, items: list[Any], depth: int
) -> None:
    """Emit a BSONArrayBuilder sub-array for a list."""
    arr = "arr%d" % depth
    start = "%s.subarrayStart(%s)" % (builder, key) if key else "%s.subarrayStart()" % builder
    with w.block("{", "}"):
        w.write_line("BSONArrayBuilder %s(%s);" % (arr, start))
        for item in items:
            _gen_annotations_elem(w, arr, None, item, depth + 1)


def _gen_annotations_obj(
    w: generator_common.FileWriter, builder: str, key: str | None, obj: dict[str, Any], depth: int
) -> None:
    """Emit a BSONObjBuilder sub-object for a dict."""
    sub = "sub%d" % depth
    start = "%s.subobjStart(%s)" % (builder, key) if key else "%s.subobjStart()" % builder
    with w.block("{", "}"):
        w.write_line("BSONObjBuilder %s(%s);" % (sub, start))
        for k, v in obj.items():
            _gen_annotations_elem(w, sub, generator_common.encaps(k), v, depth + 1)


def _gen_annotations_elem(
    w: generator_common.FileWriter, builder: str, key: str | None, value: Any, depth: int = 0
) -> None:
    """Dispatch an annotation value to the appropriate generator."""
    if value is None:
        _gen_annotations_null(w, builder, key)
    elif isinstance(value, dict):
        _gen_annotations_obj(w, builder, key, value, depth)
    elif isinstance(value, list):
        _gen_annotations_arr(w, builder, key, value, depth)
    else:
        _gen_annotations_scalar(w, builder, key, value)


def _gen_server_parameter_annotations(
    w: generator_common.FileWriter, var_name: str, param: BoundServerParameter
) -> None:
    """Generate setAnnotations call if the parameter has annotations."""
    if param.annotations:
        with w.get_initializer_lambda("static const auto kAnnotations", return_type="BSONObj"):
            w.write_line("BSONObjBuilder builder;")
            for k, v in param.annotations.items():
                _gen_annotations_elem(w, "builder", generator_common.encaps(k), v)
            w.write_line("return builder.obj();")
        w.write_line("%s->setAnnotations(kAnnotations);" % var_name)


def _gen_server_parameter_specialized(
    w: generator_common.FileWriter, param: BoundServerParameter
) -> None:
    """Generate a specialized ServerParameter."""
    assert param.cpp_class is not None  # Only specialized parameters have a class.
    w.write_line(
        "auto sp = std::make_unique<%s>(%s, %s);"
        % (param.cpp_class.name, generator_common.encaps(param.name), param.set_at)
    )
    if param.redact:
        w.write_line("sp->setRedact();")

    if param.omit_in_ftdc:
        w.write_line("sp->setOmitInFTDC();")

    if param.is_deprecated:
        w.write_line("sp->setIsDeprecated(true);")

    _gen_server_parameter_annotations(w, "sp", param)

    w.write_line("return std::move(sp);")


def _gen_server_parameter_class_definitions(
    w: generator_common.FileWriter, param: BoundServerParameter
) -> None:
    """Generate storage for default and/or append method for a specialized ServerParameter."""
    cls = param.cpp_class
    assert cls is not None  # Only specialized parameters have a class.
    is_cluster_param = param.set_at == "ServerParameterType::kClusterWide"

    if param.default or param.redact or is_cluster_param:
        w.gen_description_comment("%s: %s" % (param.name, param.description))

    if param.default:
        w.write_line(
            "constexpr decltype(%s::kDataDefault) %s::kDataDefault;" % (cls.name, cls.name)
        )
        w.write_empty_line()

    if param.redact:
        with w.block(
            "void %s::append(OperationContext*, BSONObjBuilder* b, std::string_view name) {"
            % (cls.name),
            "}",
        ):
            w.write_line('*b << name << "###";')
        w.write_empty_line()

    # Specialized cluster parameters should also provide the implementation of setFromString().
    if is_cluster_param:
        with w.block(
            "Status %s::setFromString(std::string_view str) {" % (cls.name),
            "}",
        ):
            w.write_line(
                'return {ErrorCodes::BadValue, "setFromString should never be used with cluster server parameters"};'
            )
        w.write_empty_line()


def _gen_server_parameter_with_storage(
    w: generator_common.FileWriter, param: BoundServerParameter
) -> None:
    """Generate a single IDLServerParameterWithStorage."""
    if param.cpp_storage_class is not None:
        w.write_line(
            f"auto ret = std::make_unique<{param.cpp_storage_class}>({generator_common.encaps(param.name)}, &{param.cpp_varname});"
        )
    else:
        # Explicitly specify the storage type to keep MSVC happy.
        w.write_line(
            f"auto ret = std::make_unique<IDLServerParameterWithStorage<{param.set_at},decltype({param.cpp_varname})>>({generator_common.encaps(param.name)}, {param.cpp_varname});"
        )

    if param.on_update is not None:
        w.write_line("ret->setOnUpdate(%s);" % (param.on_update))
    if param.validator is not None:
        if param.validator.callback is not None:
            w.write_line("ret->addValidator(%s);" % (param.validator.callback))

        for pred in ["lt", "gt", "lte", "gte"]:
            bound = getattr(param.validator, pred)
            if bound is not None:
                w.write_line(
                    "ret->addBound<idl_server_parameter_bounds::%s>(%s);"
                    % (pred.upper(), generator_common.get_expression(bound))
                )

    if param.redact:
        w.write_line("ret->setRedact();")

    if param.omit_in_ftdc:
        w.write_line("ret->setOmitInFTDC();")

    if param.is_deprecated:
        w.write_line("ret->setIsDeprecated(true);")

    _gen_server_parameter_annotations(w, "ret", param)

    if param.default and not (param.cpp_vartype and param.cpp_varname):
        # Only need to call setDefault() if we haven't in-place initialized the declared var.
        w.write_line(
            "uassertStatusOK(ret->setDefault(%s));"
            % (generator_common.get_expression(param.default))
        )

    w.write_line("return std::move(ret);")


def _gen_server_parameter(w: generator_common.FileWriter, param: BoundServerParameter) -> None:
    """Generate a single IDLServerParameter(WithStorage)."""
    if param.cpp_class is not None:
        _gen_server_parameter_specialized(w, param)
    else:
        _gen_server_parameter_with_storage(w, param)


def _gen_server_parameter_deprecated_aliases(
    w: generator_common.FileWriter, param_no: int, param: BoundServerParameter
) -> None:
    """Generate IDLServerParameterDeprecatedAlias instance."""

    for alias_no, alias in enumerate(param.deprecated_name):
        varname = f"scp_{param_no}_deprecated_alias_{alias_no}"
        with w.get_initializer_lambda(
            f"auto {varname}",
            return_type="std::unique_ptr<ServerParameter>",
            capture_ref=True,
        ):
            w.write_line(f"""\
auto {varname} = std::make_unique<IDLServerParameterDeprecatedAlias>({generator_common.encaps(alias)}, scp_{param_no}.get());
{varname}->setIsDeprecated(true);
return std::move({varname});""")
        w.write_line(f"registerServerParameter(std::move({varname}));")


def _gen_server_parameters(
    w: generator_common.FileWriter,
    params: list[BoundServerParameter],
    header_file_name: str,
) -> None:
    """Generate IDLServerParameter instances."""

    for param in params:
        # Definitions for specialized server parameters.
        if param.cpp_class:
            _gen_server_parameter_class_definitions(w, param)

        # Optional storage declarations.
        elif (param.cpp_vartype is not None) and (param.cpp_varname is not None):
            with w.conditional(param.condition, preprocessor_only=True):
                init = ("{%s}" % (param.default.expr)) if param.default else ""
                w.write_line("%s %s%s;" % (param.cpp_vartype, param.cpp_varname, init))

    blockname = "idl_" + hashlib.sha1(header_file_name.encode()).hexdigest()
    with w.block("MONGO_SERVER_PARAMETER_REGISTER(%s)(InitializerContext*) {" % (blockname), "}"):
        # ServerParameter instances.
        for param_no, param in enumerate(params):
            assert param.description is not None  # Required by the parser.
            w.gen_description_comment(param.description)
            with w.conditional(param.condition):
                unused = not (param.test_only or param.deprecated_name)
                with w.get_initializer_lambda(
                    "auto scp_%d" % (param_no),
                    unused=unused,
                    return_type="std::unique_ptr<ServerParameter>",
                ):
                    _gen_server_parameter(w, param)

                if param.test_only:
                    w.write_line("scp_%d->setTestOnly();" % (param_no))

                if param.condition:
                    if param.condition.feature_flag:
                        w.write_line(
                            "scp_%d->setFeatureFlag(&%s);"
                            % (param_no, param.condition.feature_flag)
                        )
                    if param.condition.min_fcv:
                        w.write_line(
                            'scp_%d->setMinFCV(FeatureCompatibilityVersionParser::parseVersionForFeatureFlags("%s"));'
                            % (param_no, param.condition.min_fcv)
                        )

                _gen_server_parameter_deprecated_aliases(w, param_no, param)
                # coverity[resource_leak]: ownership is transferred into the global
                # ServerParameterSet registry; the parameter is intentionally not freed.
                w.write_line("// coverity[resource_leak]")
                w.write_line("registerServerParameter(std::move(scp_%d));" % (param_no))
            w.write_empty_line()


# ============================================================================
# Plugin
# ============================================================================


class ServerParametersPlugin(IDLPlugin):
    """The `server_parameters` block, and the generator for every server parameter."""

    @property
    def name(self) -> str:
        return "server_parameters"

    @property
    def blocks(self) -> tuple[BlockDesc, ...]:
        return (BlockDesc("server_parameters", _parse_server_parameter),)

    @property
    def after(self) -> tuple[str, ...]:
        return ("feature_flags",)

    def bind_entries(
        self,
        ctxt: errors.ParserContext,
        parsed_spec: idl_syntax.IDLSpec,
        bound_spec: idl_ast.IDLAST,
    ) -> None:
        _bind_server_parameters(ctxt, parsed_spec, bound_spec)

    def has_mod_visibility(self, spec: idl_ast.IDLAST) -> bool:
        return any(param.mod_visibility for param in _bound_params(spec))

    def header_includes(self, spec: idl_ast.IDLAST) -> list[str]:
        """Contribute the header includes the bound parameters need."""
        return _server_parameter_header_includes(contributions(spec))

    def source_includes(self, spec: idl_ast.IDLAST) -> list[str]:
        """Contribute the source includes the bound parameters need."""
        if not contributions(spec):
            return []

        return ["mongo/db/server_parameter.h", "mongo/db/server_parameter_with_storage.h"]

    def emit_header(
        self, spec: idl_ast.IDLAST, header_writer: generator_common.HeaderFileWriter
    ) -> None:
        """Emit the header declarations for every contributed parameter."""
        _gen_server_parameter_declarations(header_writer, contributions(spec))

    def emit_source(
        self,
        spec: idl_ast.IDLAST,
        source_writer: generator_common.FileWriter,
        header_file_name: str,
    ) -> None:
        """Emit the registration definitions for every contributed parameter."""
        params = contributions(spec)
        if params:
            _gen_server_parameters(source_writer, params, header_file_name)
