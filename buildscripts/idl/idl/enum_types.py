# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
IDL Enum type information.

Support the code generation for enums
"""

import json
from abc import ABCMeta, abstractmethod
from typing import cast

import bson

from . import ast, common, syntax, writer

_SERIALIZER_ADL_HOOK = "idlSerialize"
_DESERIALIZER_ADL_HOOK = "idlDeserialize"
_DEFAULT_PARSER_ADL_HOOK = "idlGetDefaultParserFieldName"


class EnumTypeInfoBase(object, metaclass=ABCMeta):
    """Base type for enumeration type information."""

    def __init__(self, idl_enum: syntax.Enum | ast.Enum) -> None:
        """Construct a EnumTypeInfoBase."""
        # An enum that reaches code generation was validated to have a type and values.
        assert idl_enum.type is not None
        assert idl_enum.values is not None
        self._enum = idl_enum
        self._type: str = idl_enum.type
        self._values: list[syntax.EnumValue] | list[ast.EnumValue] = idl_enum.values

    def get_qualified_cpp_type_name(self) -> str:
        """Get the fully qualified C++ type name for an enum."""
        return common.qualify_cpp_name(self._enum.cpp_namespace, self.get_cpp_type_name())

    @abstractmethod
    def get_cpp_type_name(self) -> str:
        """Get the C++ type name for an enum."""
        pass

    @abstractmethod
    def get_bson_types(self) -> list[str]:
        """Get the BSON type names for an enum."""
        pass

    def get_enum_deserializer_name(self) -> str:
        """Return the C++ name of the public deserializer function."""
        return f"::mongo::idl::deserialize<::{self.get_qualified_cpp_type_name()}>"

    def get_enum_serializer_name(self) -> str:
        """Return the C++ name of the public serializer function."""
        return f"::mongo::idl::serialize<::{self.get_qualified_cpp_type_name()}>"

    def _get_enum_extra_data_name(self) -> str:
        """Return the name of the get_extra_data function without prefix."""
        return f"{common.title_case(self._enum.name)}_get_extra_data"

    @abstractmethod
    def get_cpp_value_assignment(self, enum_value: ast.EnumValue) -> str:
        """Get the textual representation of the enum value, includes equal sign."""
        pass

    @abstractmethod
    def get_deserializer_adl_hook_declaration(self, mod_tag: str) -> str:
        """Get the deserializer ADL hook function declaration minus trailing semicolon."""
        pass

    @abstractmethod
    def gen_deserializer_adl_hook_definition(
        self, indented_writer: writer.IndentedTextWriter
    ) -> None:
        """Generate the deserializer ADL hook function definition."""
        pass

    @abstractmethod
    def get_serializer_adl_hook_declaration(self, mod_tag: str) -> str:
        """Get the serializer ADL hook function declaration minus trailing semicolon."""
        pass

    @abstractmethod
    def gen_serializer_adl_hook_definition(
        self, indented_writer: writer.IndentedTextWriter
    ) -> None:
        """Generate the serializer ADL hook function definition."""
        pass

    def get_default_parser_field_name_adl_hook(self, mod_tag):
        """Return a constexpr function returning the default fieldName for IDLParserContext.
        The generated function is found via ADL."""
        cpp_type = self.get_cpp_type_name()
        return f'{mod_tag}constexpr std::string_view {_DEFAULT_PARSER_ADL_HOOK}({cpp_type}) {{ return "{cpp_type}"; }}'

    def gen_values_declaration(
        self, indented_writer: writer.IndentedTextWriter, mod_tag: str
    ) -> None:
        """Generate a constexpr array of all enum values in declaration order."""
        cpp_type = self.get_cpp_type_name()
        with writer.IndentedScopedBlock(
            indented_writer, f"{mod_tag}inline constexpr std::array {cpp_type}_values{{", "};"
        ):
            for e in self._values:
                indented_writer.write_line(f"{cpp_type}::{e.name},")

    def _get_value_strings(self) -> list[str]:
        """Return the value of each enum value, in declaration order."""
        value_strings: list[str] = []
        for e in self._values:
            assert e.value is not None
            value_strings.append(e.value)
        return value_strings

    def _get_populated_extra_values(self) -> list[syntax.EnumValue | ast.EnumValue]:
        """Filter the enum values to just those containing extra_data."""
        return [val for val in self._values if val.extra_data is not None]

    def get_extra_data_declaration(self, mod_tag: str) -> str | None:
        """Get the get_extra_data function declaration minus trailing semicolon."""
        if len(self._get_populated_extra_values()) == 0:
            return None

        return (
            f"{mod_tag}BSONObj {self._get_enum_extra_data_name()}({self.get_cpp_type_name()} value)"
        )

    def gen_extra_data_definition(self, indented_writer: writer.IndentedTextWriter) -> None:
        """Generate the get_extra_data function definition."""

        extra_values = self._get_populated_extra_values()
        if len(extra_values) == 0:
            # No extra data present on this enum.
            return

        # Generate an anonymous namespace full of BSON constants.
        #
        with writer.NamespaceScopeBlock(indented_writer, [""]):
            for enum_value in extra_values:
                assert enum_value.extra_data is not None  # Filtered by _get_populated_extra_values.
                indented_writer.write_line("// %s" % json.dumps(enum_value.extra_data))

                bson_value = "".join(
                    [("\\x%02x" % (b)) for b in bson.BSON.encode(enum_value.extra_data)]
                )
                data_name = _get_constant_enum_extra_data_name(self._enum, enum_value)
                indented_writer.write_line(f'const BSONObj {data_name}("{bson_value}");')

        indented_writer.write_empty_line()

        # Generate implementation of get_extra_data function.
        #
        enum_name = self.get_cpp_type_name()
        # Empty mod_tag in the definition is fine, we declare modularity in the header.
        function_name = self.get_extra_data_declaration("")

        with writer.IndentedScopedBlock(indented_writer, f"{function_name} {{", "}"):
            with writer.IndentedScopedBlock(indented_writer, "switch (value) {", "}"):
                for enum_value in extra_values:
                    data_name = _get_constant_enum_extra_data_name(self._enum, enum_value)
                    indented_writer.write_line(
                        f"case {enum_name}::{enum_value.name}: return {data_name};"
                    )
                if len(extra_values) != len(self._values):
                    # One or more enums does not have associated extra data.
                    indented_writer.write_line("default: return BSONObj();")

            if len(extra_values) == len(self._values):
                # All enum cases handled, the compiler should know this.
                indented_writer.write_line("MONGO_UNREACHABLE;")


class _EnumTypeInt(EnumTypeInfoBase, metaclass=ABCMeta):
    """Type information for integer enumerations."""

    def get_cpp_type_name(self) -> str:
        return common.title_case(self._enum.name)

    def get_bson_types(self) -> list[str]:
        return [self._type]

    def get_cpp_value_assignment(self, enum_value: ast.EnumValue) -> str:
        return " = %s" % (enum_value.value)

    def get_deserializer_adl_hook_declaration(self, mod_tag: str) -> str:
        cpp_type = self.get_cpp_type_name()
        return f"{mod_tag}void {_DESERIALIZER_ADL_HOOK}({cpp_type}& en, std::int32_t value, const IDLParserContext& ctxt)"

    def gen_deserializer_adl_hook_definition(
        self, indented_writer: writer.IndentedTextWriter
    ) -> None:
        enum_values = sorted(cast(ast.Enum, self._enum).values, key=lambda ev: int(ev.value))

        enum_name = self.get_cpp_type_name()
        min_value = enum_values[0].name
        max_value = enum_values[-1].name

        cpp_type = self.get_cpp_type_name()
        indented_writer._stream.write(f"""
void {_DESERIALIZER_ADL_HOOK}({cpp_type}& en, std::int32_t value, const IDLParserContext& ctxt) {{
    if (!(value >= static_cast<std::underlying_type<{enum_name}>::type>(
        {enum_name}::{min_value}) &&
        value <= static_cast<std::underlying_type<{enum_name}>::type>(
            {enum_name}::{max_value}))) {{
        ctxt.throwBadEnumValue(value);
    }} else {{
        en = static_cast<{enum_name}>(value);
    }}
}}""")

    def get_serializer_adl_hook_declaration(self, mod_tag: str) -> str:
        """Get the serializer ADL hook function declaration minus trailing semicolon."""
        return f"{mod_tag}std::int32_t {_SERIALIZER_ADL_HOOK}({self.get_cpp_type_name()} value)"

    def gen_serializer_adl_hook_definition(
        self, indented_writer: writer.IndentedTextWriter
    ) -> None:
        """Generate the serializer ADL hook function definition."""

        indented_writer._stream.write(f"""
{self.get_serializer_adl_hook_declaration("")} {{
    return static_cast<std::int32_t>(value);
}}""")


def _get_constant_enum_extra_data_name(
    idl_enum: syntax.Enum | ast.Enum, enum_value: syntax.EnumValue | ast.EnumValue
) -> str:
    """Return the C++ name for a string constant of enum extra data value."""
    return f"k{common.title_case(idl_enum.name)}_{enum_value.name}_extra_data"


class _EnumTypeString(EnumTypeInfoBase, metaclass=ABCMeta):
    """Type information for string enumerations."""

    def get_cpp_type_name(self) -> str:
        return f"{common.title_case(self._enum.name)}Enum"

    def get_bson_types(self) -> list[str]:
        return [self._type]

    def get_cpp_value_assignment(self, enum_value: ast.EnumValue) -> str:
        return ""

    def get_deserializer_adl_hook_declaration(self, mod_tag: str) -> str:
        cpp_type = self.get_cpp_type_name()
        return f"{mod_tag}void {_DESERIALIZER_ADL_HOOK}({cpp_type}& en, std::string_view value, const IDLParserContext& ctxt)"

    def gen_deserializer_adl_hook_definition(
        self, indented_writer: writer.IndentedTextWriter
    ) -> None:
        cpp_type = self.get_cpp_type_name()
        with writer.NamespaceScopeBlock(indented_writer, [""]):
            with writer.IndentedScopedBlock(
                indented_writer, f"constexpr std::array {cpp_type}_names{{", "};"
            ):
                for e in self._values:
                    indented_writer.write_line(f'std::string_view{{"{e.value}"}},')
        indented_writer.write_empty_line()

        with writer.IndentedScopedBlock(
            indented_writer,
            f"void {_DESERIALIZER_ADL_HOOK}({cpp_type}& en, std::string_view value, const IDLParserContext& ctxt) {{",
            "}",
        ):
            indented_writer.write_line(
                f"auto onMatch = [&en](int i) {{ en = {cpp_type}_values[i]; }};"
            )
            indented_writer.write_line("auto onFail = [&] { ctxt.throwBadEnumValue(value); };")
            writer.gen_string_table_find_function_block(
                indented_writer,
                "value",
                "onMatch({})",
                "onFail()",
                self._get_value_strings(),
            )

    def get_serializer_adl_hook_declaration(self, mod_tag: str) -> str:
        """Get the serializer ADL hook function declaration minus trailing semicolon."""
        cpp_type = self.get_cpp_type_name()
        return f"{mod_tag} std::string_view {_SERIALIZER_ADL_HOOK}({cpp_type} value)"

    def gen_serializer_adl_hook_definition(
        self, indented_writer: writer.IndentedTextWriter
    ) -> None:
        """Generate the serializer ADL hook function definition."""
        cpp_type = self.get_cpp_type_name()
        indented_writer._stream.write(f"""
std::string_view {_SERIALIZER_ADL_HOOK}({cpp_type} value) {{
    auto idx = static_cast<size_t>(value);
    invariant(idx < {cpp_type}_names.size());
    return {cpp_type}_names[idx];
}}
""")


def get_type_info(idl_enum: syntax.Enum | ast.Enum) -> EnumTypeInfoBase | None:
    """Get the type information for a given enumeration type, return None if not supported."""
    if idl_enum.type == "int":
        return _EnumTypeInt(idl_enum)
    elif idl_enum.type == "string":
        return _EnumTypeString(idl_enum)

    return None
