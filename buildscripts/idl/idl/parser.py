# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL Parser.

Converts a YAML document to an idl.syntax tree.
Only validates the document is syntatically correct, not semantically.
"""

from abc import ABCMeta, abstractmethod
from typing import Any

import yaml

from . import common, cpp_types, errors, parse_common, plugins, syntax
from .parse_common import RuleDesc, generic_parser


def _parse_global(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a global section in the IDL file."""
    if not ctxt.is_mapping_node(node, "global"):
        return

    idlglobal = syntax.Global(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    generic_parser(
        ctxt,
        node,
        "global",
        idlglobal,
        {
            "cpp_namespace": RuleDesc("scalar", RuleDesc.REQUIRED),
            "cpp_includes": RuleDesc("scalar_or_sequence"),
            "mod_visibility": RuleDesc("scalar"),
            **plugins.global_key_rules(),
        },
    )

    parse_common.validate_mod_visibility(ctxt, idlglobal.mod_visibility, node)

    spec.globals = idlglobal


def _parse_imports(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse an imports section in the IDL file."""
    if not ctxt.is_scalar_sequence(node, "imports"):
        imports = syntax.Import(ctxt.file_name, 0, 0)
        imports.imports = []
        spec.imports = imports
    else:
        imports = syntax.Import(ctxt.file_name, node.start_mark.line, node.start_mark.column)
        imports.imports = ctxt.get_list(node)
        spec.imports = imports


def _parse_type(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a type section in the IDL file."""
    if not ctxt.is_mapping_node(node, "type"):
        return

    idltype = syntax.Type(ctxt.file_name, node.start_mark.line, node.start_mark.column)
    idltype.name = name

    generic_parser(
        ctxt,
        node,
        "type",
        idltype,
        {
            "description": RuleDesc("scalar", RuleDesc.REQUIRED),
            "cpp_type": RuleDesc("scalar", RuleDesc.REQUIRED),
            "bson_serialization_type": RuleDesc("scalar_or_sequence", RuleDesc.REQUIRED),
            # TODO(SERVER-133051): Make is_view required.
            "is_view": RuleDesc("bool_scalar"),
            "bindata_subtype": RuleDesc("scalar"),
            "serializer": RuleDesc("scalar"),
            "deserializer": RuleDesc("scalar"),
            "deserialize_with_tenant": RuleDesc("bool_scalar"),
            "internal_only": RuleDesc("bool_scalar"),
            "default": RuleDesc("scalar"),
        },
    )

    spec.symbols.add_type(ctxt, idltype)


def _parse_variant_alternatives(
    ctxt: errors.ParserContext, node: yaml.nodes.SequenceNode
) -> list[syntax.FieldType]:
    """Parse a variant field type's alternative types."""
    return [_parse_field_type(ctxt, child) for child in node.value]


def _parse_field_type(ctxt: errors.ParserContext, node: yaml.nodes.MappingNode) -> syntax.FieldType:
    """Parse a struct field's type.

    Can be a scalar like "string", or a mapping like {variant: ["string", "int"]}.
    """
    if node.id == "mapping":
        # For now, FieldTypeVariant is the only non-scalar node.
        variant = syntax.FieldTypeVariant(
            ctxt.file_name, node.start_mark.line, node.start_mark.column
        )
        generic_parser(
            ctxt,
            node,
            "type",
            variant,
            {"variant": RuleDesc("sequence", sequence_parser_func=_parse_variant_alternatives)},
        )
        return variant
    else:
        assert node.id == "scalar"
        if node.value.startswith("array<variant<"):
            variant_types = syntax.parse_array_variant_types(node.value)
            variant = syntax.FieldTypeVariant(
                ctxt.file_name, node.start_mark.line, node.start_mark.column
            )
            if variant_types is None:
                location = common.SourceLocation(
                    ctxt.file_name, node.start_mark.line, node.start_mark.column
                )
                ctxt.add_bad_array_variant_types_error(location, node.value)
            else:
                for variant_type in variant_types:
                    single = syntax.FieldTypeSingle(
                        ctxt.file_name, node.start_mark.line, node.start_mark.column
                    )
                    single.type_name = variant_type
                    variant.variant.append(single)

            return syntax.FieldTypeArray(variant)

        single = syntax.FieldTypeSingle(
            ctxt.file_name, node.start_mark.line, node.start_mark.column
        )

        if node.value.startswith("array<"):
            single.type_name = syntax.parse_array_type(node.value)
            return syntax.FieldTypeArray(single)

        single.type_name = node.value
        return single


def _parse_field(
    ctxt: errors.ParserContext,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> syntax.Field:
    """Parse a field in a struct/command in the IDL file."""
    field = syntax.Field(ctxt.file_name, node.start_mark.line, node.start_mark.column, name)

    generic_parser(
        ctxt,
        node,
        "field",
        field,
        {
            "description": RuleDesc("scalar"),
            "cpp_name": RuleDesc("scalar"),
            "type": RuleDesc(
                "scalar_or_mapping", RuleDesc.REQUIRED, mapping_parser_func=_parse_field_type
            ),
            "ignore": RuleDesc("bool_scalar"),
            "optional": RuleDesc("bool_scalar"),
            "default": RuleDesc("scalar"),
            "supports_doc_sequence": RuleDesc("bool_scalar"),
            "comparison_order": RuleDesc("int_scalar"),
            "validator": RuleDesc("mapping", mapping_parser_func=parse_common.parse_validator),
            "non_const_getter": RuleDesc("bool_scalar"),
            # Allow both 'unstable' and the new alternative 'stability' options to support IDL compatibility tests with old IDLs.
            "unstable": RuleDesc("bool_scalar"),
            "stability": RuleDesc("scalar"),
            "always_serialize": RuleDesc("bool_scalar"),
            "forward_to_shards": RuleDesc("bool_scalar"),
            "forward_from_shards": RuleDesc("bool_scalar"),
            "query_shape": RuleDesc("scalar"),
        },
    )

    return field


def _parse_fields(ctxt: errors.ParserContext, node: yaml.nodes.MappingNode) -> list[syntax.Field]:
    """Parse a fields section in a struct in the IDL file."""

    fields = []

    field_name_set: set[str] = set()

    for [first_node, second_node] in node.value:
        first_name = first_node.value

        if first_name in field_name_set:
            ctxt.add_duplicate_error(first_node, first_name)
            continue

        if second_node.id == "scalar":
            # Like "fieldName: typeName".
            field = syntax.Field(
                ctxt.file_name, node.start_mark.line, node.start_mark.column, first_name
            )
            single_type = syntax.FieldTypeSingle(
                ctxt.file_name, node.start_mark.line, node.start_mark.column
            )
            array_type_name = syntax.parse_array_type(second_node.value)
            if array_type_name:
                single_type.type_name = array_type_name
                array_type = syntax.FieldTypeArray(single_type)
                field.type = array_type
            else:
                single_type.type_name = second_node.value
                field.type = single_type

        else:
            # Like "fieldName: { ... options ... }".
            field = _parse_field(ctxt, first_name, second_node)

        fields.append(field)
        field_name_set.add(first_name)

    for field in fields:
        if field.unstable is not None and field.stability is not None:
            ctxt.add_duplicate_unstable_stability(field)

        # Convert the deprecated 'unstable' option to the new 'stability' option to keep support for the IDL compatibility tests.
        if field.unstable is not None:
            if field.unstable:
                field.stability = "unstable"
            else:
                field.stability = "stable"
            field.unstable = None

        if field.stability is not None and field.stability not in (
            "stable",
            "unstable",
            "internal",
        ):
            ctxt.add_stability_unknown_value(field)

    return fields


def _parse_chained_struct(
    ctxt: errors.ParserContext, name: str, node: yaml.nodes.MappingNode
) -> syntax.ChainedStruct:
    """Parse a chained struct in a struct in the IDL file."""
    chain = syntax.ChainedStruct(ctxt.file_name, node.start_mark.line, node.start_mark.column)
    chain.name = name

    generic_parser(
        ctxt,
        node,
        "chain",
        chain,
        {
            "cpp_name": RuleDesc("scalar", RuleDesc.REQUIRED),
        },
    )

    return chain


def _parse_chained_structs(
    ctxt: errors.ParserContext, node: yaml.nodes.MappingNode
) -> list[syntax.ChainedStruct]:
    """Parse a chained structs in a struct in the IDL file."""
    chained_items = []

    field_name_set: set[str] = set()

    for [first_node, second_node] in node.value:
        first_name = first_node.value

        if first_name in field_name_set:
            ctxt.add_duplicate_error(first_node, first_name)
            continue

        # Simple Scalar
        if second_node.id == "scalar":
            chain = syntax.ChainedStruct(
                ctxt.file_name, node.start_mark.line, node.start_mark.column
            )
            chain.name = first_name
            chain.cpp_name = second_node.value
            chained_items.append(chain)
        else:
            chain = _parse_chained_struct(ctxt, first_name, second_node)
            chained_items.append(chain)

        field_name_set.add(first_name)

    return chained_items


def _parse_struct(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a struct section in the IDL file."""
    if not ctxt.is_mapping_node(node, "struct"):
        return

    struct = syntax.Struct(ctxt.file_name, node.start_mark.line, node.start_mark.column, name)

    generic_parser(
        ctxt,
        node,
        "struct",
        struct,
        {
            "description": RuleDesc("scalar", RuleDesc.REQUIRED),
            "fields": RuleDesc("mapping", mapping_parser_func=_parse_fields),
            "chained_structs": RuleDesc("mapping", mapping_parser_func=_parse_chained_structs),
            "mod_visibility": RuleDesc("scalar"),
            "strict": RuleDesc("bool_scalar"),
            "inline_chained_structs": RuleDesc("bool_scalar"),
            "immutable": RuleDesc("bool_scalar"),
            "generate_comparison_operators": RuleDesc("bool_scalar"),
            "non_const_getter": RuleDesc("bool_scalar"),
            "cpp_validator_func": RuleDesc("scalar"),
            "is_command_reply": RuleDesc("bool_scalar"),
            "is_catalog_ctxt": RuleDesc("bool_scalar"),
            "is_generic_cmd_list": RuleDesc("scalar"),
            "query_shape_component": RuleDesc("bool_scalar"),
            "unsafe_dangerous_disable_extra_field_duplicate_checks": RuleDesc("bool_scalar"),
        },
    )

    if (
        struct.generate_comparison_operators
        and struct.fields
        and any(isinstance(f.type, syntax.FieldTypeVariant) for f in struct.fields)
    ):
        ctxt.add_variant_comparison_error(struct)
        return

    parse_common.validate_mod_visibility(ctxt, struct.mod_visibility, node)

    spec.symbols.add_struct(ctxt, struct)
    if struct.is_generic_cmd_list:
        if struct.is_generic_cmd_list == "arg":
            spec.symbols.add_generic_argument_list(struct)
        elif struct.is_generic_cmd_list == "reply":
            spec.symbols.add_generic_reply_field_list(struct)


def _parse_arbitrary_value(
    ctxt: errors.ParserContext,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> Any:
    """Parse a generic YAML type to a Python type."""

    if node.id == "mapping":
        return {k.value: _parse_arbitrary_value(ctxt, v) for (k, v) in node.value}
    elif node.id == "sequence":
        return [_parse_arbitrary_value(ctxt, node) for node in node.value]
    elif ctxt.is_scalar_node(node, "node"):
        return node.value
    else:
        # Error added to context by is_scalar_node case above
        return None


def _parse_enum_values(
    ctxt: errors.ParserContext, node: yaml.nodes.MappingNode
) -> list[syntax.EnumValue]:
    """Parse a values section in an enum in the IDL file."""

    enum_values = []

    field_name_set: set[str] = set()

    for [first_node, second_node] in node.value:
        first_name = first_node.value

        if first_name in field_name_set:
            ctxt.add_duplicate_error(first_node, first_name)
            continue

        enum_value = syntax.EnumValue(ctxt.file_name, node.start_mark.line, node.start_mark.column)
        enum_value.name = first_name

        if second_node.id == "mapping":
            generic_parser(
                ctxt,
                second_node,
                first_name,
                enum_value,
                {
                    "description": RuleDesc("scalar", RuleDesc.REQUIRED),
                    "value": RuleDesc("scalar", RuleDesc.REQUIRED),
                    "extra_data": RuleDesc("mapping", mapping_parser_func=_parse_arbitrary_value),
                },
            )
        elif ctxt.is_scalar_node(second_node, first_name):
            enum_value.value = second_node.value

        enum_values.append(enum_value)

        field_name_set.add(first_name)

    return enum_values


def _parse_enum(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse an enum section in the IDL file."""
    if not ctxt.is_mapping_node(node, "enum"):
        return

    idl_enum = syntax.Enum(ctxt.file_name, node.start_mark.line, node.start_mark.column, name)

    generic_parser(
        ctxt,
        node,
        "enum",
        idl_enum,
        {
            "description": RuleDesc("scalar", RuleDesc.REQUIRED),
            "type": RuleDesc("scalar", RuleDesc.REQUIRED),
            "mod_visibility": RuleDesc("scalar"),
            "values": RuleDesc("mapping", mapping_parser_func=_parse_enum_values),
        },
    )

    if idl_enum.values is None:
        ctxt.add_empty_enum_error(node, idl_enum.name)

    parse_common.validate_mod_visibility(ctxt, idl_enum.mod_visibility, node)

    spec.symbols.add_enum(ctxt, idl_enum)


def _parse_privilege(
    ctxt: errors.ParserContext, node: yaml.nodes.MappingNode
) -> syntax.Privilege | None:
    """Parse a access check section in a struct in the IDL file."""

    if not ctxt.is_mapping_node(node, "privilege"):
        return None

    privilege = syntax.Privilege(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    generic_parser(
        ctxt,
        node,
        "privilege",
        privilege,
        {
            "resource_pattern": RuleDesc("scalar", RuleDesc.REQUIRED),
            "action_type": RuleDesc("scalar_or_sequence", RuleDesc.REQUIRED),
            "agg_stage": RuleDesc("scalar", RuleDesc.OPTIONAL),
        },
    )

    return privilege


def _parse_privilege_or_check(
    ctxt: errors.ParserContext, node: yaml.nodes.MappingNode
) -> syntax.AccessCheck | None:
    """Parse a privilege section in an access_check in the IDL file."""

    access_check = syntax.AccessCheck(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    generic_parser(
        ctxt,
        node,
        "privilege_or_check",
        access_check,
        {
            "check": RuleDesc("scalar"),
            "privilege": RuleDesc("mapping", mapping_parser_func=_parse_privilege),
        },
    )

    if (access_check.check is None and access_check.privilege is None) or (
        access_check.check is not None and access_check.privilege is not None
    ):
        ctxt.add_either_check_or_privilege(access_check)
        return None

    return access_check


def _parse_complex_sequence(
    ctxt: errors.ParserContext, node: yaml.nodes.SequenceNode
) -> list[syntax.AccessCheck]:
    """Parse a variant field type's alternative types."""
    checks = (_parse_privilege_or_check(ctxt, child) for child in node.value)
    return [check for check in checks if check is not None]


def _parse_access_checks(
    ctxt: errors.ParserContext, node: yaml.nodes.MappingNode
) -> syntax.AccessChecks | None:
    """Parse an access check section in a struct in the IDL file."""

    access_checks = syntax.AccessChecks(
        ctxt.file_name, node.start_mark.line, node.start_mark.column
    )

    generic_parser(
        ctxt,
        node,
        "access_check",
        access_checks,
        {
            "ignore": RuleDesc("bool_scalar"),
            "none": RuleDesc("bool_scalar"),
            "simple": RuleDesc("mapping", mapping_parser_func=_parse_privilege_or_check),
            "complex": RuleDesc("sequence_mapping", sequence_parser_func=_parse_complex_sequence),
        },
    )

    if ctxt.errors.has_errors():
        return None

    if (
        bool(access_checks.ignore)
        + bool(access_checks.none)
        + bool(access_checks.simple)
        + bool(access_checks.complex)
    ) != 1:
        ctxt.add_empty_access_check(access_checks)
        return None

    return access_checks


def _parse_command(
    ctxt: errors.ParserContext,
    spec: syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a command section in the IDL file."""

    if not ctxt.is_mapping_node(node, "command"):
        return

    command = syntax.Command(ctxt.file_name, node.start_mark.line, node.start_mark.column, name)

    generic_parser(
        ctxt,
        node,
        "command",
        command,
        {
            "description": RuleDesc("scalar", RuleDesc.REQUIRED),
            "chained_structs": RuleDesc("mapping", mapping_parser_func=_parse_chained_structs),
            "fields": RuleDesc("mapping", mapping_parser_func=_parse_fields),
            "mod_visibility": RuleDesc("scalar"),
            "namespace": RuleDesc("scalar", RuleDesc.REQUIRED),
            "cpp_name": RuleDesc("scalar"),
            "type": RuleDesc("scalar_or_mapping", mapping_parser_func=_parse_field_type),
            "command_name": RuleDesc("scalar"),
            "command_alias": RuleDesc("scalar"),
            "reply_type": RuleDesc("scalar"),
            "api_version": RuleDesc("scalar"),
            "is_deprecated": RuleDesc("bool_scalar"),
            "strict": RuleDesc("bool_scalar"),
            "inline_chained_structs": RuleDesc("bool_scalar"),
            "immutable": RuleDesc("bool_scalar"),
            "generate_comparison_operators": RuleDesc("bool_scalar"),
            "allow_global_collection_name": RuleDesc("bool_scalar"),
            "non_const_getter": RuleDesc("bool_scalar"),
            "access_check": RuleDesc("mapping", mapping_parser_func=_parse_access_checks),
        },
    )

    valid_commands = [
        common.COMMAND_NAMESPACE_CONCATENATE_WITH_DB,
        common.COMMAND_NAMESPACE_IGNORED,
        common.COMMAND_NAMESPACE_TYPE,
        common.COMMAND_NAMESPACE_CONCATENATE_WITH_DB_OR_UUID,
    ]

    if not command.command_name:
        ctxt.add_missing_required_field_error(node, "command", "command_name")

    if command.api_version is None:
        ctxt.add_missing_required_field_error(node, "command", "api_version")

    if command.command_alias and command.command_alias == command.command_name:
        ctxt.add_duplicate_command_name_and_alias(node)

    if command.namespace:
        if command.namespace not in valid_commands:
            ctxt.add_bad_command_namespace_error(
                command, command.name, command.namespace, valid_commands
            )

        # type property must be specified for a namespace = type
        if command.namespace == common.COMMAND_NAMESPACE_TYPE and not command.type:
            ctxt.add_missing_required_field_error(node, "command", "type")

        if command.namespace != common.COMMAND_NAMESPACE_TYPE and command.type:
            ctxt.add_extranous_command_type(command, command.name)

    if command.api_version and command.reply_type is None:
        ctxt.add_missing_reply_type(command, command.name)

    parse_common.validate_mod_visibility(ctxt, command.mod_visibility, node)

    # Commands may only have the first parameter, ensure the fields property is an empty array.
    if not command.fields:
        command.fields = []

    if not command.api_version:
        for field in command.fields:
            if field.stability is not None and field.stability != "stable":
                ctxt.add_stability_no_api_version(field, command.name)

    spec.symbols.add_command(ctxt, command)


def _prefix_with_namespace(cpp_namespace: str, cpp_name: str) -> str:
    """Preface a C++ type name with a namespace if not already qualified or a primitive type."""
    if "::" in cpp_name or cpp_types.is_primitive_scalar_type(cpp_name):
        return cpp_name

    return cpp_namespace + "::" + cpp_name


def _propagate_globals(spec: syntax.IDLSpec) -> None:
    """Propagate the globals information to each type and struct as needed."""
    if not spec.globals or not spec.globals.cpp_namespace:
        return

    cpp_namespace = spec.globals.cpp_namespace

    for struct in spec.symbols.structs:
        struct.cpp_namespace = cpp_namespace

    for command in spec.symbols.commands:
        command.cpp_namespace = cpp_namespace

    for idlenum in spec.symbols.enums:
        idlenum.cpp_namespace = cpp_namespace

    for idltype in spec.symbols.types:
        assert idltype.cpp_type is not None
        idltype.cpp_type = _prefix_with_namespace(cpp_namespace, idltype.cpp_type)


def parse_file(
    stream: Any, error_file_name: str, parse_non_forward_compatible_section: bool = True
) -> syntax.IDLParsedSpec:
    """
    Parse a YAML document into an idl.syntax tree.

    If parse_non_forward_compatible_section is False, don't attempt to parse the feature flag type.

    stream: is a io.Stream.
    error_file_name: just a file name for error messages to use.
    """

    # This will raise an exception if the YAML parse fails
    root_node = yaml.compose(stream)

    ctxt = errors.ParserContext(error_file_name, errors.ParserErrorCollection())

    spec = syntax.IDLSpec()

    # If the document is empty, we are done
    if not root_node:
        return syntax.IDLParsedSpec(spec, None)

    if not root_node.id == "mapping":
        raise errors.IDLError(
            "Expected a YAML mapping node as root node of IDL document, got '%s' instead"
            % root_node.id
        )

    field_name_set: set[str] = set()

    for [first_node, second_node] in root_node.value:
        first_name = first_node.value

        if first_name in field_name_set:
            ctxt.add_duplicate_error(first_node, first_name)
            continue

        if first_name == "global":
            _parse_global(ctxt, spec, second_node)
        elif first_name == "imports":
            _parse_imports(ctxt, spec, second_node)
        elif first_name == "enums":
            parse_common.parse_mapping(ctxt, spec, second_node, "enums", _parse_enum)
        elif first_name == "types":
            parse_common.parse_mapping(ctxt, spec, second_node, "types", _parse_type)
        elif first_name == "structs":
            parse_common.parse_mapping(ctxt, spec, second_node, "structs", _parse_struct)
        elif first_name == "commands":
            parse_common.parse_mapping(ctxt, spec, second_node, "commands", _parse_command)
        else:
            plugins.parse_top_level_block(
                ctxt,
                spec,
                first_name,
                first_node,
                second_node,
                parse_non_forward_compatible_section,
            )

        field_name_set.add(first_name)

    plugins.validate_file(ctxt, error_file_name)

    if ctxt.errors.has_errors():
        return syntax.IDLParsedSpec(None, ctxt.errors)

    _propagate_globals(spec)

    return syntax.IDLParsedSpec(spec, None)


class ImportResolverBase(object, metaclass=ABCMeta):
    """Base class for resolving imported files."""

    def __init__(self) -> None:
        """Construct a ImportResolver."""
        pass

    @abstractmethod
    def resolve(self, base_file: str, imported_file_name: str) -> str | None:
        """Return the complete path to an imported file name, or None if it cannot be found."""
        pass

    @abstractmethod
    def open(self, resolved_file_name: str) -> Any:
        """Return an io.Stream for the requested file."""
        pass


def parse(
    stream: Any,
    input_file_name: str,
    resolver: ImportResolverBase,
    parse_non_forward_compatible_section: bool = True,
) -> syntax.IDLParsedSpec:
    """
    Parse a YAML document into an idl.syntax tree.

    If parse_non_forward_compatible_section is False, don't attempt to parse the feature flag type.

    stream: is a io.Stream.
    input_file_name: a file name for error messages to use, and to help resolve imported files.
    """

    root_doc = parse_file(stream, input_file_name, parse_non_forward_compatible_section)

    if root_doc.errors:
        return root_doc

    root_spec = root_doc.get_spec()

    imports: list[tuple[common.SourceLocation | None, str, str]] = []

    if root_spec.symbols.commands:
        imports.append((None, input_file_name, common.GENERIC_ARGS_FILENAME))

    needs_include: list[str] = []
    if root_spec.imports:
        imports += [
            (root_spec.imports, input_file_name, import_file_name)
            for import_file_name in root_spec.imports.imports
        ]

    resolved_file_names: list[str] = []

    ctxt = errors.ParserContext(input_file_name, errors.ParserErrorCollection())

    # Process imports in a breadth-first search
    while imports:
        file_import_tuple = imports[0]
        imports = imports[1:]

        import_location = file_import_tuple[0]
        base_file_name = file_import_tuple[1]
        imported_file_name = file_import_tuple[2]

        # Check for already resolved file
        resolved_file_name = resolver.resolve(base_file_name, imported_file_name)
        if not resolved_file_name:
            assert import_location is not None  # The generic arguments file always resolves.
            ctxt.add_cannot_find_import(import_location, imported_file_name)
            return syntax.IDLParsedSpec(None, ctxt.errors)

        if resolved_file_name in resolved_file_names:
            continue

        resolved_file_names.append(resolved_file_name)

        # Parse imported file
        with resolver.open(resolved_file_name) as file_stream:
            parsed_doc = parse_file(
                file_stream, resolved_file_name, parse_non_forward_compatible_section
            )

        # Check for errors
        if parsed_doc.errors:
            return parsed_doc

        parsed_spec = parsed_doc.get_spec()

        # We need to generate includes for imported IDL files which have structs or enums.
        if base_file_name == input_file_name and (
            parsed_spec.symbols.structs or parsed_spec.symbols.enums
        ):
            needs_include.append(imported_file_name)

        # Add other imported files to the list of files to parse
        if parsed_spec.imports:
            imports += [
                (parsed_spec.imports, resolved_file_name, import_file_name)
                for import_file_name in parsed_spec.imports.imports
            ]

        # Merge cpp_includes as needed
        if parsed_spec.globals and parsed_spec.globals.cpp_includes:
            assert root_spec.globals is not None  # An imported globals section needs a root one.
            root_spec.globals.cpp_includes = list(
                set(root_spec.globals.cpp_includes + parsed_spec.globals.cpp_includes)
            )

        # Merge symbol tables together
        root_spec.symbols.add_imported_symbol_table(ctxt, parsed_spec.symbols)
        plugins.merge_imported_specs(root_spec, parsed_spec)
        if ctxt.errors.has_errors():
            return syntax.IDLParsedSpec(None, ctxt.errors)

    # Resolve the direct imports which contain structs for root document so they can be translated
    # into include file paths in generated code.
    for needs_include_name in needs_include:
        resolved_file_name = resolver.resolve(input_file_name, needs_include_name)
        assert root_spec.imports is not None  # Only imports are included.
        assert resolved_file_name is not None  # It resolved above when it was first imported.
        root_spec.imports.resolved_imports.append(resolved_file_name)

    if root_spec.imports:
        root_spec.imports.dependencies = resolved_file_names

    return root_doc
