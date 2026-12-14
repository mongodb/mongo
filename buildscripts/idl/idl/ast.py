# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL AST classes.

Represents the derived IDL specification after type resolution in the binding pass has occurred.

This is a lossy translation from the IDL Syntax tree as the IDL AST only contains information about
the enums and structs that need code generated for them, and just enough information to do that.
"""

import enum
from typing import Any

from . import common, errors


class IDLBoundSpec(object):
    """A bound IDL document or a set of errors if parsing failed."""

    def __init__(self, spec: "IDLAST", error_collection: errors.ParserErrorCollection) -> None:
        """Must specify either an IDL document or errors, not both."""
        assert (spec is None and error_collection is not None) or (
            spec is not None and error_collection is None
        )
        self.spec = spec
        self.errors = error_collection


class IDLAST(object):
    """The in-memory representation of an IDL file."""

    def __init__(self) -> None:
        """Construct an IDLAST."""
        self.globals: Global = None

        self.commands: list[Command] = []
        self.enums: list[Enum] = []
        self.structs: list[Struct] = []
        self.server_parameters: list[ServerParameter] = []
        self.configs: list[ConfigOption] = []


class Global(common.SourceLocation):
    """
    IDL global object container.

    cpp_namespace and cpp_includes are only populated if the IDL document contains these YAML nodes.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Global."""
        self.cpp_namespace: str = None
        self.cpp_includes: list[str] = []
        self.mod_visibility: str = None
        self.configs: ConfigGlobal = None

        super(Global, self).__init__(file_name, line, column)


class Type(common.SourceLocation):
    """
    IDL type information.

    The type of a struct field or command field, for the sake of C++ code generation.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Type."""
        self.name: str = None
        self.cpp_type: str = None
        self.bson_serialization_type: list[str] = None
        self.bindata_subtype: str = None
        self.serializer: str = None
        self.deserializer: str = None
        self.is_enum: bool = False
        self.is_array: bool = False
        self.is_variant: bool = False
        self.is_struct: bool = False
        self.variant_types: list[Type] = []
        self.variant_struct_types: list[Type] = None
        self.first_element_field_name: str = None
        self.deserialize_with_tenant: bool = False
        self.internal_only: bool = False
        # Marks whether this type is a query shape component.
        # Can only be true if is_struct is true.
        self.is_query_shape_component: bool = False
        super(Type, self).__init__(file_name, line, column)


class Struct(common.SourceLocation):
    """
    IDL struct information.

    All fields are either required or have a non-None default.

    NOTE: We use this class to generate a struct's C++ class and method definitions. When a field
    has a struct type (or a field is an array of structs or a variant that can be a struct), we
    represent that struct type using ast.Type with is_struct=True.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a struct."""
        self.name: str = None
        self.cpp_name: str = None
        self.qualified_cpp_name: str = None
        self.mod_visibility: str = None
        self.description: str = None
        self.strict: bool = True
        self.immutable: bool = False
        self.inline_chained_structs: bool = False
        self.generate_comparison_operators: bool = False
        self.fields: list[Field] = []
        self.allow_global_collection_name: bool = False
        self.non_const_getter: bool = False
        self.cpp_validator_func: str = None
        self.is_command_reply: bool = False
        self.is_catalog_ctxt: bool = False
        self.generic_list_type: GenericListType | None = None
        # Determines whether or not this IDL struct can be a component of a query shape. See WRITING-13831.
        self.query_shape_component: bool = False
        self.unsafe_dangerous_disable_extra_field_duplicate_checks: bool = None

        # Indicates if the struct is a view type or not. If a struct is a view type, then the
        # struct may not own all of it's members. If a struct is not a view type, then the struct
        # owns all of it's members.
        self.is_view: bool | None = True

        super(Struct, self).__init__(file_name, line, column)


class GenericListType(enum.Enum):
    ARG = 1
    REPLY = 2


class GenericFieldInfo(common.SourceLocation):
    """Options for a field in a field list."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a FieldListEntry."""
        self.name: str = None
        self.forward_to_shards: bool = False
        self.forward_from_shards: bool = False
        self.arg: bool = True
        super(GenericFieldInfo, self).__init__(file_name, line, column)

    def get_should_forward(self):
        """Get the shard-forwarding rule for a generic argument or reply field."""
        if self.arg:
            return self.forward_to_shards
        return self.forward_from_shards


class Expression(common.SourceLocation):
    """Literal of C++ expression representation."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Expression."""
        self.expr: str = None
        self.validate_constexpr: bool = True
        self.export: bool = False

        super(Expression, self).__init__(file_name, line, column)


class Validator(common.SourceLocation):
    """
    An instance of a validator for a field.

    The validator must include at least one of the defined validation predicates.
    If more than one is included, they must ALL evaluate to true.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Validator."""
        # Don't lint gt/lt as bad attribute names.
        self.gt: Expression = None
        self.lt: Expression = None
        self.gte: Expression = None
        self.lte: Expression = None
        self.callback: str | None = None

        super(Validator, self).__init__(file_name, line, column)


@enum.unique
class QueryShapeFieldType(enum.Enum):
    # Abstract literal from shape.
    LITERAL = enum.auto()
    # Leave value as-is in shape.
    PARAMETER = enum.auto()
    # Anonymize string value.
    ANONYMIZE = enum.auto()
    # IDL type uses custom serializer -- defer to that serializer.
    CUSTOM = enum.auto()

    @classmethod
    def bind(cls, string_value: str | None) -> "QueryShapeFieldType | None":
        if string_value is None:
            return None
        bindings = {
            "literal": cls.LITERAL,
            "parameter": cls.PARAMETER,
            "anonymize": cls.ANONYMIZE,
            "custom": cls.CUSTOM,
        }
        return bindings.get(string_value, None)


class Field(common.SourceLocation):
    """
    An instance of a field in a struct.

    Name is always populated.
    Not all fields are set, it depends on the input document.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Field."""
        self.name: str = None
        self.description: str = None
        self.cpp_name: str = None
        self.optional: bool = False
        self.ignore: bool = False
        # True if this field is a chained struct.
        self.chained: bool = False
        self.comparison_order: int = -1
        self.non_const_getter: bool = False
        self.stability: str | None = None
        self.default: str = None
        self.type: Type = None
        self.always_serialize: bool = False

        # Properties specific to fields which are arrays.
        self.supports_doc_sequence: bool = False

        # Properties specific to fields inlined from chained_structs
        self.chained_struct_field: Field = None

        # If this field is a nested chained struct, add the parent field which this field is chained from.
        self.nested_chained_parent: Field = None

        # Internal fields - not generated by parser
        self.serialize_op_msg_request_only: bool = False
        self.constructed: bool = False

        # Validation rules.
        self.validator: Validator | None = None

        # Extra info for generic fields.
        self.generic_field_info: GenericFieldInfo | None = None

        # Determines whether or not this field represents a literal value that should be abstracted when serializing a query shape.
        # See WRITING-13831 for details on query shape.
        self.query_shape: QueryShapeFieldType | None = None

        super(Field, self).__init__(file_name, line, column)

    @property
    def should_serialize_with_options(self) -> bool:
        """Returns true if the IDL compiler should add a call to serialization options for this field."""
        return self.query_shape is not None and self.query_shape in [
            QueryShapeFieldType.LITERAL,
            QueryShapeFieldType.ANONYMIZE,
        ]

    @property
    def should_shapify(self):
        return self.query_shape is not None and self.query_shape != QueryShapeFieldType.PARAMETER


class Privilege(common.SourceLocation):
    """IDL privilege information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Privilege."""

        self.resource_pattern: str = None
        self.action_type: list[str] = None

        super(Privilege, self).__init__(file_name, line, column)


class AccessCheck(common.SourceLocation):
    """IDL commmand access check information."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an AccessCheck."""

        self.check: str = None
        self.privilege: Privilege = None

        super(AccessCheck, self).__init__(file_name, line, column)


class Command(Struct):
    """
    IDL commmand information.

    All fields are either required or have a non-None default.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a command."""
        self.namespace: str = None
        self.command_name: str = None
        self.command_alias: str = None
        self.command_field: Field = None
        self.reply_type: Field = None
        self.api_version: str = ""
        self.is_deprecated: bool = False
        self.access_checks: list[AccessCheck] = None
        super(Command, self).__init__(file_name, line, column)


class EnumValue(common.SourceLocation):
    """
    IDL Enum Value information.

    All fields are either required or have a non-None default.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Enum."""
        self.name: str = None
        self.description: str = None
        self.value: str = None
        self.extra_data: dict[str, Any] = None

        super(EnumValue, self).__init__(file_name, line, column)


class Enum(common.SourceLocation):
    """
    IDL Enum information.

    All fields are either required or have a non-None default.
    """

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct an Enum."""
        self.name: str = None
        self.description: str = None
        self.cpp_namespace: str = None
        self.mod_visibility: str = None
        self.type: str = None
        self.values: list[EnumValue] = []

        super(Enum, self).__init__(file_name, line, column)


class Condition(common.SourceLocation):
    """Condition(s) for a ServerParameter or ConfigOption."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a Condition."""
        self.expr: str = None
        self.constexpr: str = None
        self.preprocessor: str = None
        self.feature_flag: str = None
        self.min_fcv: str = None

        super(Condition, self).__init__(file_name, line, column)


class ServerParameterClass(common.SourceLocation):
    """ServerParameter as C++ class specialization."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ServerParameterClass."""

        self.name: str = None
        self.data: str = None
        self.override_ctor: bool = False
        self.override_set: bool = False
        self.override_validate: bool = False
        self.override_warn_if_deprecated: bool = False

        super(ServerParameterClass, self).__init__(file_name, line, column)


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

    def __str__(self):
        bindings = {
            FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT: "not_for_incremental_rollout",
            FeatureFlagRolloutPhase.IN_DEVELOPMENT: "in_development",
            FeatureFlagRolloutPhase.ROLLOUT: "rollout",
            FeatureFlagRolloutPhase.RELEASE: "release",
        }
        return bindings.get(self)

    def to_camel_case_string(self):
        bindings = {
            FeatureFlagRolloutPhase.NOT_FOR_INCREMENTAL_ROLLOUT: "notForIncrementalRollout",
            FeatureFlagRolloutPhase.IN_DEVELOPMENT: "inDevelopment",
            FeatureFlagRolloutPhase.ROLLOUT: "rollout",
            FeatureFlagRolloutPhase.RELEASE: "release",
        }
        return bindings.get(self)


class ServerParameter(common.SourceLocation):
    """IDL ServerParameter setting."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ServerParameter."""
        self.name: str = None
        self.set_at: str = None
        self.description: str = None
        self.cpp_class: ServerParameterClass = None
        self.cpp_vartype: str = None
        self.cpp_varname: str = None
        self.mod_visibility: str = None
        self.condition: Condition = None
        self.redact: bool = False
        self.omit_in_ftdc: bool = False
        self.test_only: bool = False
        self.deprecated_name: list[str] = []
        self.default: Expression = None
        self.feature_flag_phase: FeatureFlagRolloutPhase = None

        # Only valid if cpp_varname is specified.
        self.validator: Validator = None
        self.on_update: str = None

        self.is_deprecated: bool = False

        self.annotations: dict[str, Any] = None

        super(ServerParameter, self).__init__(file_name, line, column)


class GlobalInitializer(common.SourceLocation):
    """Initializer details for custom registration/storage."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a GlobalInitializer."""

        self.name: str = None
        self.register: str = None
        self.store: str = None

        super(GlobalInitializer, self).__init__(file_name, line, column)


class ConfigGlobal(common.SourceLocation):
    """IDL ConfigOption Globals."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ConfigGlobal."""

        # Other config globals are consumed in bind phase.
        self.initializer: GlobalInitializer = None

        super(ConfigGlobal, self).__init__(file_name, line, column)


class ConfigOption(common.SourceLocation):
    """IDL ConfigOption setting."""

    def __init__(self, file_name: str, line: int, column: int) -> None:
        """Construct a ConfigOption."""
        self.name: str = None
        self.short_name: str = None
        self.deprecated_name: list[str] = []
        self.deprecated_short_name: list[str] = []

        self.description: Expression = None
        self.section: str = None
        self.arg_vartype: str = None
        self.cpp_vartype: str = None
        self.cpp_varname: str = None
        self.mod_visibility: str = None
        self.condition: Condition = None

        self.conflicts: list[str] = []
        self.requires: list[str] = []
        self.hidden: bool = False
        self.redact: bool = False
        self.default: Expression = None
        self.implicit: Expression = None
        self.source: str = None
        self.canonicalize: str = None

        self.duplicates_append: bool = False
        self.positional_start: int = None
        self.positional_end: int = None
        self.validator: Validator = None

        super(ConfigOption, self).__init__(file_name, line, column)
