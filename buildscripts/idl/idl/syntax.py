# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL Parser Syntax classes.

These class represent the structure of the raw IDL document.
It maps 1-1 to the YAML file, and has not been checked if
it follows the rules of the IDL, etc.
"""

import itertools
from collections.abc import Iterator
from typing import Any, cast

from . import common, errors


class IDLSpec:
    """
    The in-memory representation of an IDL file.

    - Includes all imported files.
    """

    def __init__(self) -> None:
        """Construct an IDL spec."""
        self.symbols: SymbolTable = SymbolTable()
        self.globals: Global | None = None
        self.imports: Import | None = None
        self.server_parameters: list[ServerParameter] = []
        self.configs: list[ConfigOption] = []
        self.feature_flags: list[FeatureFlag] = []


class IDLParsedSpec:
    """A parsed IDL document or a set of errors if parsing failed."""

    def __init__(
        self, spec: IDLSpec | None, error_collection: errors.ParserErrorCollection | None
    ) -> None:
        """Must specify either an IDL document or errors, not both."""
        assert (spec is None and error_collection is not None) or (
            spec is not None and error_collection is None
        )
        self.spec = spec
        self.errors = error_collection

    def get_spec(self) -> IDLSpec:
        """Return the spec, which is only set when there are no errors."""
        assert self.spec is not None
        return self.spec


def parse_array_variant_types(name: str) -> list[str] | None:
    """Parse a type name of the form 'array<variant<type1, type2, ...>>' and extract types."""
    if not name.startswith("array<variant<") and not name.endswith(">>"):
        return None

    name = name[len("array<variant<") :]
    name = name[:-2]

    variant_types = []
    for variant_type in name.split(","):
        variant_type = variant_type.strip()
        # Ban array<variant<..., array<...>, ...>> types.
        if variant_type.startswith("array<") and variant_type.endswith(">"):
            return None
        variant_types.append(variant_type)

    return variant_types


def parse_array_type(name: str) -> str | None:
    """Parse a type name of the form 'array<type>' and extract type."""
    if not name.startswith("array<") and not name.endswith(">"):
        return None

    name = name[len("array<") :]
    name = name[:-1]

    # V1 restriction, ban nested array types to reduce scope.
    if name.startswith("array<") and name.endswith(">"):
        return None

    return name


def _zip_scalar(items: list[Any], obj: Any) -> Iterator[tuple[Any, Any]]:
    """Return an Iterator of (obj, list item) tuples."""
    return ((item, obj) for item in items)


def _item_and_type(dic: dict[Any, list[Any]]) -> Iterator[tuple[Any, Any]]:
    """Return an Iterator of (key, value) pairs from a dictionary."""
    return itertools.chain.from_iterable((_zip_scalar(value, key) for (key, value) in dic.items()))


class SymbolTable:
    """
    IDL Symbol Table.

    - Contains all information to resolve commands, enums, structs, types, and server parameters.
    - Checks for duplicate names across the union of (commands, enums, types, structs)
    """

    def __init__(self) -> None:
        """Construct an empty symbol table."""
        self.commands: list[Command] = []
        self.enums: list[Enum] = []
        self.structs: list[Struct] = []
        self.types: list[Type] = []
        self.generic_argument_lists: list[Struct] = []
        self.generic_reply_field_lists: list[Struct] = []

    def add_enum(self, ctxt: errors.ParserContext, idl_enum: "Enum") -> None:
        """Add an IDL enum to the symbol table and check for duplicates."""
        self.enums.append(idl_enum)

    def add_struct(self, ctxt: errors.ParserContext, struct: "Struct") -> None:
        """Add an IDL struct to the symbol table and check for duplicates."""
        self.structs.append(struct)

    def add_type(self, ctxt: errors.ParserContext, idltype: "Type") -> None:
        """Add an IDL type to the symbol table and check for duplicates."""
        self.types.append(idltype)

    def add_command(self, ctxt, command):
        """Add an IDL command to the symbol table and check for duplicates."""
        self.commands.append(command)

    def add_generic_argument_list(self, field_list: "Struct") -> None:
        """Add an IDL generic argument list to the symbol table."""
        self.generic_argument_lists.append(field_list)

    def add_generic_reply_field_list(self, field_list: "Struct") -> None:
        """Add an IDL generic reply field list to the symbol table."""
        self.generic_reply_field_lists.append(field_list)

    def add_imported_symbol_table(
        self, ctxt: errors.ParserContext, imported_symbols: "SymbolTable"
    ) -> None:
        """
        Merge all the symbols in the imported_symbols symbol table into the symbol table.

        Marks imported structs as imported, and errors on duplicate symbols.
        """
        for command in imported_symbols.commands:
            command.imported = True
            self.commands.append(command)

        for struct in imported_symbols.structs:
            struct.imported = True
            self.structs.append(struct)

            if struct.is_generic_cmd_list == "arg":
                self.add_generic_argument_list(struct)
            elif struct.is_generic_cmd_list == "reply":
                self.add_generic_reply_field_list(struct)

        for idl_enum in imported_symbols.enums:
            idl_enum.imported = True
            self.enums.append(idl_enum)

        for idltype in imported_symbols.types:
            self.add_type(ctxt, idltype)

    def get_struct(self, name: str) -> "Struct | None":
        """Get the struct from the SymbolTable's struct list based on the struct name."""
        for struct in self.structs:
            if struct.name == name:
                return struct
        return None

    def get_generic_argument_list(self, name: str) -> "Struct | None":
        """Get a generic argument list from the SymbolTable based on the list name."""
        for gen_arg_list in self.generic_argument_lists:
            if gen_arg_list.name == name:
                return gen_arg_list
        return None

    def get_generic_reply_field_list(self, name: str) -> "Struct | None":
        """Get a generic reply field list from the SymbolTable based on the list name."""
        for gen_reply_field_list in self.generic_reply_field_lists:
            if gen_reply_field_list.name == name:
                return gen_reply_field_list
        return None

    def resolve_type_from_name(
        self,
        ctxt: errors.ParserContext,
        location: common.SourceLocation,
        field_name: str,
        field_type_name: str,
    ) -> "Enum | Struct | Type | None":
        """Find the type or struct a field refers to or log an error."""
        field_type = FieldTypeSingle(location.file_name, location.line, location.column)
        field_type.type_name = field_type_name
        return self.resolve_field_type(ctxt, location, field_name, field_type)

    def resolve_field_type(
        self,
        ctxt: errors.ParserContext,
        location: common.SourceLocation,
        field_name: str,
        field_type: "FieldType",
    ) -> "Enum | Struct | Type | None":
        """Find the type or struct a field refers to or log an error."""

        if isinstance(field_type, FieldTypeVariant):
            variant = VariantType(field_type.file_name, field_type.line, field_type.column)
            variant.bson_serialization_type = []
            for alternative in field_type.variant:
                alternative_type = self.resolve_field_type(ctxt, location, field_name, alternative)
                if not alternative_type:
                    # There was an error.
                    return None

                if isinstance(alternative_type, Enum):
                    ctxt.add_variant_enum_error(location, field_name, alternative_type.name)
                    return None

                if isinstance(alternative_type, Struct):
                    if len(variant.variant_struct_types) > 0:
                        # Check if we are adding a duplicate first field name since that would
                        # cause parsing ambiguity.
                        # Structs in a variant have at least one field.
                        assert alternative_type.fields
                        first_element = alternative_type.fields[0].name
                        if first_element in [
                            elem.fields[0].name
                            for elem in variant.variant_struct_types
                            if elem.fields
                        ]:
                            ctxt.add_variant_structs_error(location, field_name)
                            continue
                    variant.variant_struct_types.append(alternative_type)
                    bson_serialization_type = ["object"]
                else:
                    variant.variant_types.append(alternative_type)
                    if isinstance(alternative_type, ArrayType):
                        base_type = cast(Type, alternative_type.element_type)
                    else:
                        base_type = cast(Type, alternative_type)

                    bson_serialization_type = []
                    # If alternative_type is an array, element type could be Struct or Type.
                    if isinstance(base_type, Type):
                        # The parser requires bson_serialization_type on every type.
                        assert base_type.bson_serialization_type is not None
                        bson_serialization_type = base_type.bson_serialization_type

                variant.bson_serialization_type.extend(bson_serialization_type)

            return variant

        if isinstance(field_type, FieldTypeArray):
            element_type = self.resolve_field_type(
                ctxt, location, field_name, field_type.element_type
            )
            if not element_type:
                ctxt.add_unknown_type_error(
                    location, field_name, field_type.element_type.debug_string()
                )
                return None

            if isinstance(element_type, Enum):
                ctxt.add_array_enum_error(location, field_name)
                return None

            return ArrayType(element_type)

        assert isinstance(field_type, FieldTypeSingle)
        type_name = field_type.type_name
        assert type_name is not None  # Always set by the parser for a type being resolved.
        if type_name.startswith("array<"):
            # The caller should've already stripped "array<...>" from type_name, this may be an
            # illegal nested array like "array<array<...>>".
            ctxt.add_bad_array_type_name_error(location, field_name, type_name)
            return None

        for command in self.commands:
            if command.name == type_name:
                return command

        for idl_enum in self.enums:
            if idl_enum.name == type_name:
                return idl_enum

        for struct in self.structs:
            if struct.name == type_name:
                return struct

        for idltype in self.types:
            if idltype.name == type_name:
                return idltype

        ctxt.add_unknown_type_error(location, field_name, type_name)

        return None


class Global(common.SourceLocation):
    """
    IDL global object container.

    Not all fields may be populated. If they do not exist in the source document, they are not
    populated.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Global."""
        self.cpp_namespace: str | None = None
        self.cpp_includes: list[str] = []
        self.mod_visibility: str | None = None
        self.configs: ConfigGlobal | None = None

        super().__init__(file_name, line, column)


class Import(common.SourceLocation):
    """IDL imports object."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Imports section."""
        self.imports: list[str] = []

        # These are not part of the IDL syntax but are produced by the parser.
        # List of imports with structs.
        self.resolved_imports: list[str] = []
        # All imports directly or indirectly included
        self.dependencies: list[str] = []

        super().__init__(file_name, line, column)


class Type(common.SourceLocation):
    """
    Stores all type information about an IDL type.

    The fields name, description, cpp_type, and bson_serialization_type are required.
    Other fields may be populated. If they do not exist in the source document, they are not
    populated.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Type."""
        self.name: str
        self.cpp_type: str | None = None
        self.bson_serialization_type: list[str] | None = None
        # A view type means the type could act as a view upon unowned data. The member is used to
        # determine whether BSONObj anchors are needed for memory safety.
        # TODO(SERVER-133051): Make is_view required.
        self.is_view: bool = True
        self.bindata_subtype: str | None = None
        self.serializer: str | None = None
        self.deserializer: str | None = None
        self.description: str | None = None
        self.deserialize_with_tenant: bool = False
        self.default: str | None = None
        self.internal_only: bool = False

        super().__init__(file_name, line, column)


class ArrayType(Type):
    """Stores all type information about an IDL array type."""

    def __init__(self, element_type: "Struct | Type") -> None:
        """Construct an ArrayType."""
        super().__init__(element_type.file_name, element_type.line, element_type.column)
        self.name = f"array<{element_type.name}>"
        self.element_type = element_type
        if isinstance(element_type, Type):
            if element_type.cpp_type:
                self.cpp_type = f"std::vector<{element_type.cpp_type}>"
            else:
                assert isinstance(element_type, VariantType)
                # cpp_type can't be set here for array of variants as element_type.cpp_type is not set yet.


class VariantType(Type):
    """Stores all type information about an IDL variant type."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a VariantType."""
        super().__init__(file_name, line, column)
        self.name = "variant"
        self.variant_types: list[Type] = []
        self.variant_struct_types: list[Struct] = []


class Validator(common.SourceLocation):
    """
    An instance of a validator for a field.

    The validator must include at least one of the defined validation predicates.
    If more than one is included, they must ALL evaluate to true.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Validator."""
        # Don't lint gt/lt as bad attribute names.
        self.gt: Expression | None = None
        self.lt: Expression | None = None
        self.gte: Expression | None = None
        self.lte: Expression | None = None
        self.callback: str | None = None

        super().__init__(file_name, line, column)

    def __eq__(self, other):
        return (
            isinstance(other, Validator)
            and self.gt == other.gt
            and self.lt == other.lt
            and self.gte == other.gte
            and self.lte == other.lte
            and self.callback == other.callback
        )

    def __ne__(self, other):
        return not self == other

    def __hash__(self):
        return hash((self.gt, self.lt, self.gte, self.lte, self.callback))


class Field(common.SourceLocation):
    """
    An instance of a field in a struct.

    The fields name, and type are required.
    Other fields may be populated. If they do not exist in the source document, they are not
    populated.
    """

    def __init__(self, file_name: str, line: int, column: int, name: str) -> None:
        """Construct a Field."""
        self.name = name
        self.cpp_name: str | None = None
        self.description: str | None = None
        self.type: FieldType | None = None
        self.ignore: bool = False
        self.optional: bool = False
        self.default: str | None = None
        self.supports_doc_sequence: bool = False
        self.comparison_order: int = -1
        self.validator: Validator | None = None
        self.non_const_getter: bool = False
        self.unstable: bool | None = None
        self.stability: str | None = None
        self.always_serialize: bool = False
        self.forward_to_shards: bool | None = None
        self.forward_from_shards: bool | None = None
        self.preparse: bool = False

        # Internal fields - not generated by parser
        self.serialize_op_msg_request_only: bool = False
        self.constructed: bool = False

        self.query_shape: str | None = None

        self.hidden: bool = False

        super().__init__(file_name, line, column)


class ChainedStruct(common.SourceLocation):
    """
    Stores all type information about an IDL chained struct.

    The fields name, and cpp_name are required.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Type."""
        self.name: str
        self.cpp_name: str | None = None

        super().__init__(file_name, line, column)


class Struct(common.SourceLocation):
    """
    IDL struct information.

    All fields are either required or have a non-None default.
    """

    def __init__(self, file_name: str, line: int, column: int, name: str) -> None:
        """Construct a Struct."""
        self.name = name
        self.description: str | None = None
        self.strict: bool = True
        self.immutable: bool = False
        self.inline_chained_structs: bool = True
        self.generate_comparison_operators: bool = False
        self.chained_structs: list[ChainedStruct] | None = None
        self.fields: list[Field] | None = None
        self.allow_global_collection_name: bool = False
        self.non_const_getter: bool = False
        self.cpp_validator_func: str | None = None
        self.is_command_reply: bool = False
        self.is_catalog_ctxt: bool = False
        self.is_generic_cmd_list: str | None = None
        self.unsafe_dangerous_disable_extra_field_duplicate_checks: bool | None = None

        # Command only property
        self.cpp_name: str | None = None
        self.mod_visibility: str | None = None

        # Internal property that is not represented as syntax. An imported struct is read from an
        # imported file, and no code is generated for it.
        self.imported: bool = False

        # Internal property: cpp_namespace from globals section
        self.cpp_namespace: str | None = None

        self.query_shape_component: bool = False

        super().__init__(file_name, line, column)


class Privilege(common.SourceLocation):
    """IDL privilege information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Privilege."""

        self.resource_pattern: str | None = None
        self.action_type: list[str] | None = None
        # This is a parser only field so users can add new agg stages.
        self.agg_stage: str | None = None

        super().__init__(file_name, line, column)

    def __str__(self) -> str:
        """
        Return formatted privilege information.

        Example privilege message:
        location: test.idl: (17, 4), resource_pattern: exact_namespace, action_type: ['find', 'insert', 'update', 'remove'], agg_stage: None
        """
        location = super().__str__()
        msg = "location: %s, resource_pattern: %s, action_type: %s, agg_stage: %s" % (
            location,
            self.resource_pattern,
            self.action_type,
            self.agg_stage,
        )
        return msg  # type: ignore


class AccessCheck(common.SourceLocation):
    """IDL access check information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an AccessCheck."""

        self.check: str | None = None
        self.privilege: Privilege | None = None

        super().__init__(file_name, line, column)

    def __str__(self) -> str:
        """
        Return formatted access check information.

        Example access check message:
        location: test.idl: (17, 4), check: get_single_user, privilege: (location: test.idl: (18, 6), resource_pattern: exact_namespace, action_type: ['find', 'insert', 'update', 'remove'], agg_stage: None
        """
        location = super().__str__()
        msg = "location: %s, check: %s, privilege: %s" % (location, self.check, self.privilege)
        return msg  # type: ignore


class AccessChecks(common.SourceLocation):
    """IDL access checks information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an AccessChecks."""

        self.ignore: bool | None = None
        self.none: bool | None = None
        self.simple: AccessCheck | None = None
        self.complex: list[AccessCheck] | None = None

        super().__init__(file_name, line, column)

    def get_access_check_type(self) -> str:
        """Get type of AccessChecks."""
        if self.ignore:
            return "ignore"
        if self.none:
            return "none"
        if self.simple:
            return "simple"
        if self.complex:
            return "complex"
        return "undefined"


class Command(Struct):
    """
    IDL command information, a subtype of Struct.

    Namespace is required.
    """

    def __init__(self, file_name: str, line: int, column: int, name: str) -> None:
        """Construct a Command."""
        self.namespace: str | None = None
        self.command_name: str | None = None
        self.command_alias: str | None = None
        self.type: FieldType | None = None
        self.reply_type: str | None = None
        self.api_version: str | None = None
        self.is_deprecated: bool = False
        self.access_check: AccessChecks | None = None
        super().__init__(file_name, line, column, name)


class FieldListEntry(common.SourceLocation):
    """Options for a field in a generic argument or generic reply field list."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a FieldListEntry."""
        self.name: str
        self.forward_to_shards: bool = False
        self.forward_from_shards: bool = False
        super().__init__(file_name, line, column)


class EnumValue(common.SourceLocation):
    """
    IDL Enum Value information.

    All fields are either required or have a non-None default.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Enum."""
        self.name: str
        self.description: str | None = None
        self.value: str | None = None
        self.extra_data: dict[str, Any] | None = None

        super().__init__(file_name, line, column)

    def __eq__(self, other):
        return (
            isinstance(other, EnumValue) and self.name == other.name and self.value == other.value
        )

    def __ne__(self, other):
        return not self == other

    def __hash__(self):
        return hash((self.name, self.value))


class Enum(common.SourceLocation):
    """
    IDL Enum information.

    All fields are either required or have a non-None default.
    """

    def __init__(self, file_name: str, line: int, column: int, name: str) -> None:
        """Construct an Enum."""
        self.name = name
        self.description: str | None = None
        self.type: str | None = None
        self.values: list[EnumValue] | None = None
        self.mod_visibility: str | None = None

        # Internal property that is not represented as syntax. An imported enum is read from an
        # imported file, and no code is generated for it.
        self.imported: bool = False

        # Internal property: cpp_namespace from globals section
        self.cpp_namespace: str | None = None

        super().__init__(file_name, line, column)


class Condition(common.SourceLocation):
    """Condition(s) for a ServerParameter or ConfigOption."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Condition."""
        self.expr: str | None = None
        self.constexpr: str | None = None
        self.preprocessor: str | None = None
        self.feature_flag: str | None = None
        self.min_fcv: str | None = None

        super().__init__(file_name, line, column)


class FieldType(common.SourceLocation):
    """A field's type, before it is resolved to a Type instance."""

    def debug_string(self):
        """Display this field type in error messages."""
        raise NotImplementedError


class FieldTypeSingle(FieldType):
    """A scalar field's type, before it is resolved to a Type instance."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a FieldTypeSingle."""
        self.type_name: str | None = None

        super().__init__(file_name, line, column)

    def debug_string(self):
        """Display this field type in error messages."""
        return self.type_name


class FieldTypeArray(FieldType):
    """An array field's type, before it is resolved to a Type instance."""

    def __init__(self, element_type: "FieldTypeSingle | FieldTypeVariant") -> None:
        """Construct a FieldTypeArray."""
        self.element_type: FieldTypeSingle | FieldTypeVariant = element_type

        super().__init__(element_type.file_name, element_type.line, element_type.column)

    def debug_string(self):
        """Display this field type in error messages."""
        return f"array<{self.element_type.debug_string()}>"


class FieldTypeVariant(FieldType):
    """A variant field's type, before it is resolved to a Type instance."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a FieldTypeVariant."""
        self.variant: list[FieldType] = []

        super().__init__(file_name, line, column)

    def debug_string(self):
        """Display this field type in error messages."""
        return "variant<%s>" % (", ".join(v.debug_string() for v in self.variant))


class Expression(common.SourceLocation):
    """Description of a valid C++ expression."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Expression."""

        self.literal: str | None = None
        self.expr: str | None = None
        self.is_constexpr: bool = True

        super().__init__(file_name, line, column)

    def __eq__(self, other):
        return (
            isinstance(other, Expression)
            and self.literal == other.literal
            and self.expr == other.expr
            and self.is_constexpr == other.is_constexpr
        )

    def __ne__(self, other):
        return not self == other

    def __hash__(self):
        return hash((self.literal, self.expr, self.is_constexpr))


class ServerParameterClass(common.SourceLocation):
    """ServerParameter as C++ class specialization."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ServerParameterClass."""

        self.name: str
        self.data: str | None = None
        self.override_ctor: bool = False
        self.override_set: bool = False
        self.override_validate: bool = False
        self.override_warn_if_deprecated: bool = False

        super().__init__(file_name, line, column)


class ServerParameter(common.SourceLocation):
    """IDL ServerParameter information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ServerParameter."""
        self.name: str
        self.set_at: list[str] | None = None
        self.description: str | None = None
        self.cpp_vartype: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.cpp_class: ServerParameterClass | None = None
        self.condition: Condition | None = None
        self.deprecated_name: list[str] = []
        self.redact: bool | None = None
        self.omit_in_ftdc: bool | None = None
        self.test_only: bool = False
        self.default: Expression | None = None

        # Only valid if cpp_varname is specified.
        self.validator: Validator | None = None
        self.on_update: str | None = None

        self.is_deprecated: bool = False

        self.annotations: dict[str, Any] | None = None

        super().__init__(file_name, line, column)


class FeatureFlag(common.SourceLocation):
    """IDL FeatureFlag information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a FeatureFlag."""
        self.name: str
        self.description: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.default: Expression | None = None
        self.version: str | None = None
        self.fcv_gated: Expression | None = None
        self.enable_on_transitional_fcv_UNSAFE: bool | None = None
        self.incremental_rollout_phase: str | None = None
        self.serialize_on_outgoing_requests: bool | None = None
        self.check_against_fcv: str | None = None

        super().__init__(file_name, line, column)


class GlobalInitializer(common.SourceLocation):
    """Initializer details for custom registration/storage."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a GlobalInitializer."""

        self.name: str | None = None
        self.register: str | None = None
        self.store: str | None = None

        super().__init__(file_name, line, column)


class ConfigGlobal(common.SourceLocation):
    """Global values to apply to all ConfigOptions."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ConfigGlobal."""
        self.section: str | None = None
        self.source: list[str] = []
        self.initializer: GlobalInitializer | None = None

        super().__init__(file_name, line, column)


class ConfigOption(common.SourceLocation):
    """Runtime configuration setting definition."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ConfigOption."""
        self.name: str
        self.deprecated_name: list[str] = []
        self.short_name: str | None = None
        self.single_name: str | None = None
        self.deprecated_short_name: list[str] = []

        self.description: Expression | None = None
        self.section: str | None = None
        self.arg_vartype: str | None = None
        self.cpp_vartype: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.condition: Condition | None = None

        self.conflicts: list[str] = []
        self.requires: list[str] = []
        self.hidden: bool = False
        self.redact: bool = False
        self.default: Expression | None = None
        self.implicit: Expression | None = None
        self.source: list[str] = []
        self.canonicalize: str | None = None

        self.duplicate_behavior: str | None = None
        self.positional: str | None = None
        self.validator: Validator | None = None

        super().__init__(file_name, line, column)
