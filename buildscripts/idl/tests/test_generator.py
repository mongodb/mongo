#!/usr/bin/env python3
# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""
Test cases for IDL Generator.

This file exists to verify code coverage for the generator.py file. To run code coverage, run in the
idl base directory:

$ coverage run run_tests.py && coverage html
"""

import datetime
import io
import os
import unittest
from textwrap import dedent

import yaml

# import package so that it works regardless of whether we run as a module or file
if __package__ is None:
    import sys

    sys.path.append(os.path.dirname(os.path.abspath(__file__)))
    import testcase
    from context import idl
else:
    from . import testcase
    from .context import idl


class TestGenerator(testcase.IDLTestcase):
    """Test the IDL Generator."""

    output_suffix = "_codecoverage_gen"
    idl_files_to_test = ["unittest", "unittest_import"]

    @property
    def _src_dir(self):
        """Get the directory of the src folder."""
        base_dir = os.path.dirname(
            os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
        )
        return os.path.join(
            base_dir,
            "src",
        )

    @property
    def _idl_dir(self):
        """Get the directory of the idl folder."""
        return os.path.join(self._src_dir, "mongo", "idl")

    def tearDown(self) -> None:
        """Cleanup resources created by tests."""
        for idl_file in self.idl_files_to_test:
            for ext in ["h", "cpp"]:
                file_path = os.path.join(self._idl_dir, f"{idl_file}{self.output_suffix}.{ext}")
                if os.path.exists(file_path):
                    os.remove(file_path)

    def test_compile(self):
        # type: () -> None
        """Exercise the code generator so code coverage can be measured."""
        args = idl.compiler.CompilerArgs()
        args.output_suffix = self.output_suffix
        args.import_directories = [self._src_dir]

        unittest_idl_file = os.path.join(self._idl_dir, f"{self.idl_files_to_test[0]}.idl")
        if not os.path.exists(unittest_idl_file):
            unittest.skip(
                "Skipping IDL Generator testing since %s could not be found." % (unittest_idl_file)
            )
            return

        for idl_file in self.idl_files_to_test:
            args.input_file = os.path.join(self._idl_dir, f"{idl_file}.idl")
            self.assertTrue(idl.compiler.compile_idl(args))

    def test_enum_non_const(self):
        # type: () -> None
        """Validate enums are not marked as const in getters."""
        header, _ = self.assert_generate("""
        types:
                serialization_context:
                    bson_serialization_type: any
                    description: foo
                    cpp_type: foo
                    internal_only: true
                    is_view: false

        enums:

            StringEnum:
                description: "An example string enum"
                type: string
                values:
                    s0: "zero"
                    s1: "one"
                    s2: "two"

        structs:
            one_string_enum:
                description: mock
                fields:
                    value: StringEnum
        """)

        # Look for the getter.
        # Make sure the getter is marked as const.
        # Make sure the return type is not marked as const by validating the getter marked as const
        # is the only occurrence of the word "const".
        header_lines = header.split("\n")

        found = False
        for header_line in header_lines:
            if (
                header_line.find("getValue") > 0
                and header_line.find("const {") > 0
                and header_line.find("const {") == header_line.find("const")
            ):
                found = True

        self.assertTrue(found, "Bad Header: " + header)

    def test_custom_array_type_function_serialization(self) -> None:
        """Test the function based serialization codegen for array containing custom types."""
        _, source = self.assert_generate("""
        types:
                serialization_context:
                    bson_serialization_type: any
                    description: foo
                    cpp_type: foo
                    internal_only: true
                    is_view: false

                Pokemon:
                  description: "Yet another custom type"
                  cpp_type: "stdx::variant<Pikachu, Snorlax>"
                  bson_serialization_type: any
                  serializer: ::pokemon::pokedex::record
                  deserializer: ::pokemon::pokedex::lookup
                  is_view: false

        structs:
                Pokedex:
                  description: "Struct representing the index hint spec."
                  fields:
                    knownPokemons:
                      type: array<Pokemon>
        """)
        expected = dedent("""
        void Pokedex::serialize(BSONObjBuilder* builder) const {
            handleMissingRequiredFields(_hasMembers, fieldMetadata, fieldToRequiredFieldPositions);
        
            {
                BSONArrayBuilder arrayBuilder(builder->subarrayStart(kKnownPokemonsFieldName));
                for (const auto& item : _knownPokemons) {
                    ::pokemon::pokedex::record(item, &arrayBuilder);
                }
            }
        
        }
        """)
        self.assertIn(expected, source)

    def test_custom_array_type_method_serialization(self) -> None:
        """Test the method based serialization codegen for array containing custom types."""
        _, source = self.assert_generate("""
        types:
                serialization_context:
                    bson_serialization_type: any
                    description: foo
                    cpp_type: foo
                    internal_only: true
                    is_view: false

                Pokemon:
                  description: "Yet another custom type"
                  cpp_type: "stdx::variant<Pikachu, Snorlax>"
                  bson_serialization_type: any
                  serializer: record
                  deserializer: lookup
                  is_view: false

        structs:
                Pokedex:
                  description: "Struct representing the index hint spec."
                  fields:
                    knownPokemons:
                      type: array<Pokemon>
        """)
        expected = dedent("""
        void Pokedex::serialize(BSONObjBuilder* builder) const {
            handleMissingRequiredFields(_hasMembers, fieldMetadata, fieldToRequiredFieldPositions);
        
            {
                BSONArrayBuilder arrayBuilder(builder->subarrayStart(kKnownPokemonsFieldName));
                for (const auto& item : _knownPokemons) {
                    item.record(&arrayBuilder);
                }
            }
        
        }
        """)
        self.assertIn(expected, source)

    def test_object_type_with_custom_serializer_and_query_shape_specification_custom(self) -> None:
        """Serialization with custom query_shape."""
        _, source = self.assert_generate("""
        types:
                serialization_context:
                    bson_serialization_type: any
                    description: foo
                    cpp_type: foo
                    internal_only: true
                    is_view: false

                object_type_with_custom_serializer:
                    bson_serialization_type: object
                    description: ObjWithCustomSerializer
                    cpp_type: ObjWithCustomSerializer
                    serializer: ObjWithCustomSerializer::toBSON
                    deserializer: ObjWithCustomSerializer::parse
                    is_view: false

        structs:
                QueryShapeSpec:
                    description: QueryShape
                    query_shape_component: true
                    fields:
                        internalObject:
                            type: object_type_with_custom_serializer
                            optional: false
                            description: internalObject
                            query_shape: custom
        """)

        expected = dedent("""
        void QueryShapeSpec::serialize(BSONObjBuilder* builder, const query_shape::SerializationOptions& options) const {
            handleMissingRequiredFields(_hasMembers, fieldMetadata, fieldToRequiredFieldPositions);

            {
                const BSONObj localObject = _internalObject.toBSON(options);
                builder->append(kInternalObjectFieldName, localObject);
            }

        }""")
        self.assertIn(expected, source)

    def test_array_of_object_type_with_custom_serializer_and_query_shape_specification_custom(
        self,
    ) -> None:
        """Serialization with custom query_shape used, array use case."""
        _, source = self.assert_generate("""
        types:
                serialization_context:
                    bson_serialization_type: any
                    description: foo
                    cpp_type: foo
                    internal_only: true
                    is_view: false

                object_type_with_custom_serializer:
                    bson_serialization_type: object
                    description: ObjWithCustomSerializer
                    cpp_type: ObjWithCustomSerializer
                    serializer: ObjWithCustomSerializer::toBSON
                    deserializer: ObjWithCustomSerializer::parse
                    is_view: false

        structs:
                QueryShapeSpec:
                    description: QueryShape
                    query_shape_component: true
                    fields:
                        internalObjectArray:
                            type: array<object_type_with_custom_serializer>
                            optional: false
                            description: internalObjectArray
                            query_shape: custom
        """)

        expected = dedent("""
        void QueryShapeSpec::serialize(BSONObjBuilder* builder, const query_shape::SerializationOptions& options) const {
            handleMissingRequiredFields(_hasMembers, fieldMetadata, fieldToRequiredFieldPositions);

            {
                BSONArrayBuilder arrayBuilder(builder->subarrayStart(kInternalObjectArrayFieldName));
                for (const auto& item : _internalObjectArray) {
                    const BSONObj localObject = item.toBSON(options);
                    arrayBuilder.append(localObject);
                }
            }

        }""")
        self.assertIn(expected, source)

    view_test_common_types = dedent("""
        types:
                serialization_context:
                    bson_serialization_type: any
                    description: foo
                    cpp_type: foo
                    internal_only: true
                    is_view: false

                object_is_view:
                    bson_serialization_type: object
                    description: ObjIsView
                    cpp_type: ObjIsView
                    serializer: ObjIsView::toBSON
                    deserializer: ObjIsView::parse
                    is_view: true
                
                object_is_not_view:
                    bson_serialization_type: object
                    description: ObjIsView
                    cpp_type: ObjIsView
                    serializer: ObjIsView::toBSON
                    deserializer: ObjIsView::parse
                    is_view: false
                
                random_type_not_view:
                    bson_serialization_type: any
                    description: RandomType
                    cpp_type: RandomType
                    serializer: RandomType::toBSON
                    deserializer: RandomType::parse
                    is_view: false
                
                tenant_id:
                    bson_serialization_type: any
                    description: "A struct representing a tenant id"
                    cpp_type: "TenantId"
                    deserializer: "mongo::TenantId::parseFromBSON"
                    serializer: "mongo::TenantId::serializeToBSON"
                    is_view: false

                database_name:
                    bson_serialization_type: string
                    description: "A MongoDB DatabaseName"
                    cpp_type: "mongo::DatabaseName"
                    serializer: "::mongo::DatabaseNameUtil::serialize"
                    deserializer: "::mongo::DatabaseNameUtil::deserialize"
                    deserialize_with_tenant: true
                    is_view: false
                
                bool:
                    bson_serialization_type: bool
                    description: "A BSON bool"
                    cpp_type: "bool"
                    deserializer: "mongo::BSONElement::boolean"
                    is_view: false
    """)

    def test_view_struct_generates_anchor(self) -> None:
        """Test anchor generation on view struct."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        structs:
                ViewStruct:
                    description: ViewStruct
                    fields:
                        value1: object_is_view
                        value2: random_type_not_view
                        value3: random_type_not_view
                        value4: random_type_not_view
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertIn(expected, header)

    def test_non_view_struct_does_not_generate_anchor(self) -> None:
        """Test anchor is not generated on non view struct."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        structs:
                NonViewStruct:
                    description: NonViewStruct
                    fields:
                        value1: object_is_not_view
                        value2: random_type_not_view
                        value3: random_type_not_view
                        value4: random_type_not_view
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertNotIn(expected, header)

    def test_compound_view_struct_generates_anchor(self) -> None:
        """Test anchor generation on view struct with compound type."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        structs:
                ViewStruct:
                    description: ViewStruct
                    fields:
                        value1: array<object_is_view>
                        value2: random_type_not_view
                        value3: random_type_not_view
                        value4: random_type_not_view
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertIn(expected, header)

    def test_compound_non_view_struct_does_not_generate_anchor(self) -> None:
        """Test anchor is not generated on non view struct with compound type."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        structs:
                NonViewStruct:
                    description: NonViewStruct
                    fields:
                        value1: array<object_is_not_view>
                        value2: random_type_not_view
                        value3: random_type_not_view
                        value4: random_type_not_view
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertNotIn(expected, header)

    def test_server_parameter_constant_name(self) -> None:
        """Test generation of constants of server parameter names."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        server_parameters:
                testServerParameter:
                    description: "Test server parameter"
                    set_at: ["startup", "runtime"]
                    redact: false
                    cpp_varname: testParameter
        """)
        )

        expected = dedent(
            'constexpr inline std::string_view kTestServerParameterName = "testServerParameter";'
        )
        self.assertIn(expected, header)

    def test_server_parameter_annotations_generates_set_call(self) -> None:
        """Test generation of setAnnotations call for annotated server parameter."""
        _, source = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        server_parameters:
                testAnnotatedParam:
                    description: "Test annotated parameter"
                    set_at: ["startup", "runtime"]
                    redact: false
                    cpp_varname: testParameter
                    annotations:
                        query_knob:
                            wire_name: testWire
                            applicability: queryShape
        """)
        )

        # Verify the BSON builder lambda is generated.
        self.assertIn("kAnnotations", source)
        self.assertIn("BSONObjBuilder builder", source)
        self.assertIn('"query_knob"', source)
        self.assertIn('"wire_name"', source)
        self.assertIn('"testWire"', source)
        self.assertIn('"applicability"', source)
        self.assertIn('"queryShape"', source)

        # Verify setAnnotations call.
        self.assertIn("setAnnotations(kAnnotations)", source)

    def test_server_parameter_no_annotations_no_set_call(self) -> None:
        """Test that server parameter without annotations does not generate setAnnotations."""
        _, source = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        server_parameters:
                testUnannotatedParam:
                    description: "Test unannotated parameter"
                    set_at: ["startup", "runtime"]
                    redact: false
                    cpp_varname: testParameter
        """)
        )

        self.assertNotIn("setAnnotations", source)
        self.assertNotIn("kAnnotations", source)

    def test_server_parameter_nested_annotations_bson(self) -> None:
        """Test nested annotation values produce correct nested BSON output."""
        _, source = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        server_parameters:
                testNestedParam:
                    description: "Test nested annotations"
                    set_at: ["startup", "runtime"]
                    redact: false
                    cpp_varname: testParameter
                    annotations:
                        query_knob:
                            wire_name: testNestedWire
                            applicability: queryShape
                            fcv:
                                min: "9.0"
        """)
        )

        # Verify nested BSON structure.
        self.assertIn("kAnnotations", source)
        self.assertIn("subobjStart", source)
        self.assertIn('"fcv"', source)
        self.assertIn('"min"', source)
        self.assertIn('"9.0"', source)

        # Verify setAnnotations call.
        self.assertIn("setAnnotations(kAnnotations)", source)

    def test_server_parameter_annotations_mixed_types_bson(self) -> None:
        """Test annotation values of different YAML types produce correct BSON output."""
        _, source = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        server_parameters:
                testMixedParam:
                    description: "Test mixed-type annotations"
                    set_at: ["startup", "runtime"]
                    redact: false
                    cpp_varname: testParameter
                    annotations:
                        query_knob:
                            wire_name: testMixedWire
                            pqs_settable: true
                            max_retries: 3
                            applicability:
                                - queryShape
                                - opCtx
        """)
        )

        # Verify string value.
        self.assertIn('"testMixedWire"', source)

        # Verify boolean value appended.
        self.assertIn('append("pqs_settable", true)', source)

        # Verify integer value appended.
        self.assertIn('append("max_retries", 3)', source)

        # Verify array value.
        self.assertIn("subarrayStart", source)
        self.assertIn('"queryShape"', source)
        self.assertIn('"opCtx"', source)

        # Verify setAnnotations call.
        self.assertIn("setAnnotations(kAnnotations)", source)

    def test_server_parameter_annotations_rejects_unquoted_date(self) -> None:
        """YAML auto-coerces unquoted dates to datetime.date; the generator must reject them."""
        with self.assertRaises(ValueError):
            self.assert_generate(
                self.view_test_common_types
                + dedent("""
            server_parameters:
                    testDateParam:
                        description: "Test param with unquoted date annotation"
                        set_at: ["startup", "runtime"]
                        redact: false
                        cpp_varname: testParameter
                        annotations:
                            wire_name: 2026-04-14
            """)
            )

    def test_server_parameter_annotations_accepts_quoted_date(self) -> None:
        """A quoted date stays a string and flows through as a C++ string literal."""
        _, source = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        server_parameters:
                testQuotedDateParam:
                    description: "Test param with quoted date annotation"
                    set_at: ["startup", "runtime"]
                    redact: false
                    cpp_varname: testParameter
                    annotations:
                        wire_name: "2026-04-14"
        """)
        )
        self.assertIn('"2026-04-14"', source)
        self.assertIn("setAnnotations(kAnnotations)", source)

    def test_command_view_type_generates_anchor(self) -> None:
        """Test anchor generation on command with view parameter."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        commands:
                CommandTypeArrayObjectCommand:
                    description: CommandTypeArrayObjectCommand
                    command_name: CommandTypeArrayObjectCommand
                    namespace: type
                    api_version: ""
                    type: array<object_is_view>
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertIn(expected, header)

    def test_command_non_view_type_does_not_generate_anchor(self) -> None:
        """Test anchor is not generated on command with nont view parameter."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        commands:
                CommandTypeArrayObjectCommand:
                    description: CommandTypeArrayObjectCommand
                    command_name: CommandTypeArrayObjectCommand
                    namespace: type
                    api_version: ""
                    type: array<object_is_not_view>
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertNotIn(expected, header)

    def test_chained_view_struct_generates_anchor(self) -> None:
        """Test anchor generation on struct chained with view struct."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        structs:
                ViewStruct:
                    description: ViewStruct
                    fields:
                        value1: array<object_is_view>
                        value2: random_type_not_view
                        value3: random_type_not_view
                        value4: random_type_not_view
                ViewStructChainedStruct:
                    description: ViewStructChainedStruct
                    chained_structs:
                        ViewStruct: ViewStruct
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertIn(expected, header)

    def test_chained_non_view_struct_does_not_generate_anchor(self) -> None:
        """Test anchor not generated on struct chained with non view struct."""
        header, _ = self.assert_generate(
            self.view_test_common_types
            + dedent("""
        structs:
                NonViewStruct:
                    description: NonViewStruct
                    fields:
                        value1: array<object_is_not_view>
                        value2: random_type_not_view
                        value3: random_type_not_view
                        value4: random_type_not_view
                NonViewStructChainedStruct:
                    description: NonViewStructChainedStruct
                    chained_structs:
                        NonViewStruct: NonViewStruct
        """)
        )

        expected = dedent("BSONObj _anchorObj;")
        self.assertNotIn(expected, header)

    class IDLFile:
        """Reads an IDL file into a string to test code generation. Contains a utility that
        merges the IDL definitions in the passed in string with the IDL definitions read from
        file."""

        def __init__(self, testcase, path):
            if path is None or not os.path.exists(path):
                self._test_case.fail("IDLFileString must be constructed from a valid path")
            self._test_case = testcase
            with open(path, "r") as file:
                self._idl_content = file.read()

        def merge_with_idl_string(self, new_idl_string):
            """Merge the IDL definitions read from file with the IDL definitions in the string
            argument."""
            # Dictionary of (section name, list(class nodes)), holds info for `new_idl_string`
            section_to_defs = dict()
            # Dictionary of (section name, (section key node, section value node)), holds info
            # for `new_idl_string`
            section_to_nodes = dict()
            new_idl_node = yaml.compose(new_idl_string)
            self._test_case.assertTrue(new_idl_node)
            self._test_case.assertTrue(new_idl_node.id == "mapping")

            # Copy info from IDL string into dictionaries.
            for [section_key_node, section_value_node] in new_idl_node.value:
                section_name = section_key_node.value
                section_to_defs[section_name] = section_value_node.value
                section_to_nodes[section_name] = (section_key_node, section_value_node)

            root_node = yaml.compose(self._idl_content)
            self._test_case.assertTrue(root_node)
            self._test_case.assertTrue(root_node.id == "mapping")

            # For each section, find matching section in IDL string and merge.
            for [section_key_node, section_value_node] in root_node.value:
                section_name = section_key_node.value
                if section_name in section_to_defs:
                    section_value_node.value.extend(section_to_defs[section_name])
                    # Remove section to keep track of unmerged sections.
                    section_to_defs.pop(section_name)

            # Merge remaining sections from IDL string.
            for section_name in section_to_defs.keys():
                root_node.value.append(section_to_nodes[section_name])
            self._idl_content = yaml.serialize(root_node)

        def clear_structs_and_commands(self):
            """Clear struct and command definitions."""
            root_node = yaml.compose(self._idl_content)
            self._test_case.assertTrue(root_node)
            self._test_case.assertTrue(root_node.id == "mapping")

            for i in range(0, len(root_node.value)):
                section_key_node, section_value_node = root_node.value[i]
                # Make sure we're in section with class definitions.
                if section_key_node.value == "structs" or section_key_node.value == "commands":
                    section_value_node.value.clear()
            self._idl_content = yaml.serialize(root_node)

        def stream(self):
            return io.StringIO(str(self))

        def __str__(self):
            return self._idl_content

    def assertStringInFile(self, file_string, expected_string):
        self.assertIn(expected_string, file_string)

    def assertStringNotInFile(self, file_string, expected_string):
        self.assertNotIn(expected_string, file_string)

    def assertStringsInFile(self, file_string, expected_list):
        for expected_string in expected_list:
            self.assertStringInFile(file_string, expected_string)

    def assert_generate_with_basic_types(self, idl_defs):
        """Read in types from `basic_types.idl` and merge with the definitions in `idl_defs`."""
        basic_types_path = os.path.join(self._src_dir, "mongo", "db", "basic_types.idl")
        idl_file = self.IDLFile(self, basic_types_path)
        # Remove existing class definitions in `basic_types.idl` for structs and commands because
        # we want to test our own structs and commands in `idl_defs`.
        idl_file.clear_structs_and_commands()
        idl_file.merge_with_idl_string(idl_defs)
        return self.assert_generate(idl_file.stream())

    def test_validator_bind_integer_literals(self) -> None:
        """Test validator binds integer literals from validator expressions to integers."""

        # Binding integers in validator expressions greater than or equal to 2^31-1 should still
        # generate integer expressions rather than floating point expressions.
        _, source = self.assert_generate_with_basic_types("""
        structs:
                ValidatorStruct:
                    description: ValidatorStruct
                    fields:
                        validatorField:
                            type: long
                            validator:
                                gte: 2147483647
        """)

        expected = "static const std::int64_t rhs{2147483647};"
        self.assertIn(expected, source)

    def test_bson_type_check_preserves_declaration_order(self) -> None:
        """Test multi-type checks list BSON types in IDL order, independent of PYTHONHASHSEED."""
        _, source = self.assert_generate_with_basic_types("""
        structs:
                MultiTypeStruct:
                    description: MultiTypeStruct
                    fields:
                        field1: safeInt64
        """)

        bson_types = ["numberLong", "numberInt", "numberDecimal", "numberDouble"]
        elems = ", ".join(f"::mongo::BSONType::{t}" for t in bson_types)
        expected = f"std::array<BSONType, {len(bson_types)}>{{{elems}}}"
        self.assertIn(expected, source)

    def test_generate_namespace_string_dbname_constructor(self) -> None:
        """Test command constructors that initialize both NamespaceString and dbName fields
        use class members instead of constructor arguments to perform initialization (prevent
        use after move)."""
        _, source = self.assert_generate_with_basic_types("""
        commands:
                TestNamespaceDBNameCmd:
                    description: TestNamespaceDBNameCmd
                    command_name: testCmd
                    namespace: concatenate_with_db
                    api_version: ""
        """)
        self.assertStringsInFile(source, ["_nss(std::move(nss))", "_dbName(_nss.dbName())"])

    def test_variant_nested_struct(self) -> None:
        """Test that variants with structs as a possible argument pass the correct parser context
        and cast to the right type."""
        _, source = self.assert_generate_with_basic_types(
            dedent("""
        structs:
                NestedStruct:
                    description: "A struct which will be part of the variant type"
                    fields:
                        x:
                            type: int
                        y:
                            type: int
            
                VariantStruct:
                    description: "Struct which contains variant type with NestedStruct"
                    fields:
                        variantField:
                            type:
                                variant: [bool, NestedStruct]
                            optional: true
                                       
        """)
        )

        expectedParserContext = r"IDLParserContext tempContext\(.*kVariantFieldFieldName.*\)"
        expectedCastedObject = r"NestedStruct::parse\(localObject, tempContext.*\)"

        self.assertRegex(source, expectedParserContext)
        self.assertRegex(source, expectedCastedObject)

    def test_comparison_operators_generated(self) -> None:
        """Test the generation of 'generate_comparison_operators' and 'comparison_order'."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                ComparisonStruct:
                    description: Test comparison operators.
                    generate_comparison_operators: true
                    fields:
                        field1: int
                        field2: int
                        field3: int
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "friend bool operator==(const ComparisonStruct& a, const ComparisonStruct& b)",
                "std::tuple(idl::relop::Ordering{_field1}, idl::relop::Ordering{_field2}, idl::relop::Ordering{_field3})",
            ],
        )

        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                ComparisonStruct:
                    description: Test comparison operators with specific comparison ordering.
                    generate_comparison_operators: true
                    fields:
                        field1:
                            type: int
                            comparison_order: 1
                        field2: int
                        field3:
                            type: int
                            comparison_order: 3
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "friend bool operator==(const ComparisonStruct& a, const ComparisonStruct& b)",
                "std::tuple(idl::relop::Ordering{_field1}, idl::relop::Ordering{_field3})",
            ],
        )

    def test_is_reply_type(self) -> None:
        """Test generation specific to structs that are reply types."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                ReplyStruct:
                    description: Test struct that is a command reply.
                    is_command_reply: true
                    strict: false
                    fields:
                        reply_field: int
            """
            )
        )
        self.assertStringInFile(header, "static constexpr bool _isCommandReply{true};")

    def test_required_field(self) -> None:
        """Test generation of 'required:' tag."""
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                RequiredStruct:
                    description: Test struct with (implicit) strict field checking.
                    fields:
                        field1: int
            """
            )
        )
        self.assertStringInFile(source, "ctxt.throwUnknownField(fieldName)")
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                NonRequiredStruct:
                    description: Test struct with non strict field checking.
                    strict: false
                    fields:
                        field1: int
            """
            )
        )
        self.assertStringNotInFile(source, "ctxt.throwUnknownField(fieldName)")

    def test_ignored_field(self) -> None:
        """Test generation of fields with 'ignore: true'."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                IgnoredStruct:
                    description: Test struct with an ignored_field.
                    fields:
                        ignored_field:
                            type: int
                            ignore: true
            """
            )
        )
        self.assertStringsInFile(
            header, ['static constexpr std::string_view kIgnored_fieldFieldName = "ignored_field";']
        )
        self.assertStringNotInFile(header, "std::int32_t _ignored_field;")

    def test_default_values(self) -> None:
        """Test generation of the 'default:' tag."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                DefaultValuesStruct:
                    description: Test struct with default values.
                    fields:
                        stringField:
                            type: string
                            default: '"a default"'
                        intField:
                            type: int
                            default: 42
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                'std::string _stringField{"a default"};',
                "std::int32_t _intField{42};",
            ],
        )

    def test_optional_field(self) -> None:
        """Test generation of fields with 'optional: true'."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                OptionalStruct:
                    description: Test struct for an optional field.
                    fields:
                        field1:
                            type: string
                            optional: true
            """
            )
        )

        # Expect generation of boost::optional<T> when optional field is enabled.
        self.assertStringsInFile(
            header,
            [
                "boost::optional<std::string> _field1;",
            ],
        )

    def test_always_serialize(self) -> None:
        """Test generation of fields with 'always_serialize: true'."""
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                AlwaysSerializeStruct:
                    description: Test for struct with always_serialize field.
                    fields:
                        field1:
                            type: string
                            always_serialize: true
                            optional: true
            """
            )
        )
        # Expect generation of appendNull in the case where field1 optional is uninitialized.
        self.assertStringsInFile(
            source,
            [
                "builder->appendNull(kField1FieldName);",
            ],
        )

    def test_enum(self) -> None:
        """Test generation of enum fields."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                EnumStruct:
                    description: Test for struct with an enum field.
                    fields:
                        field1: CollationCaseFirst
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo::CollationCaseFirstEnum _field1",
            ],
        )

    def test_cpp_validator(self) -> None:
        """Test generation of 'cpp_validator_func:' tag."""
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                CppValidatorStruct:
                    description: Test for struct with always_serialize field.
                    cpp_validator_func: checkValuesEqual
                    fields:
                        field1: int
            """
            )
        )
        self.assertStringsInFile(
            source,
            [
                "checkValuesEqual(this)",
            ],
        )

    def test_variant_simple(self) -> None:
        """Test generation of variants uses std::variant."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                VariantStruct:
                    description: Test struct with single variant which accepts int or string.
                    fields:
                        value:
                            type:
                                variant: [int, string]
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "std::variant<std::int32_t, std::string> _value;",
            ],
        )

    def test_chained_struct_variant(self) -> None:
        """Test generated chained structs with variants just generate normal chained structs."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                VariantStruct:
                    description: Struct with a variant.
                    strict: false
                    fields:
                        field1:
                            type:
                                variant:
                                    - string
                                    - int
                                    - bool
                ChainedVariantStruct:
                    description: Struct with chained variant.
                    inline_chained_structs: false
                    chained_structs:
                        VariantStruct: VariantStruct
            """
            )
        )
        self.assertStringsInFile(header, ["mongo::VariantStruct _variantStruct;"])
        # Check that we don't access the fields of `VariantStruct` directly.
        self.assertStringNotInFile(
            header,
            "return _variantStruct.getField1();",
        )
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                VariantStruct:
                    description: Struct with a variant.
                    strict: false
                    fields:
                        field1:
                            type:
                                variant:
                                    - string
                                    - int
                                    - bool
                ChainedVariantStruct:
                    description: Struct with chained variant.
                    inline_chained_structs: true
                    chained_structs:
                        VariantStruct: VariantStruct
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo::VariantStruct _variantStruct;",
                "const std::variant<std::string, std::int32_t, bool>& getField1() const { return getVariantStruct().getField1(); }",
            ],
        )

    def test_nested_chained_structs(self) -> None:
        """Test that nested chained structs generate the right setters and getters."""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                NestedChainedBase:
                    description: "Base struct for testing nested chains"
                    fields:
                        base_field: int
                NestedChainedBottom:
                    description: "Bottom struct for nested chaining"
                    chained_structs:
                        NestedChainedBase: NestedChainedBase
                    fields:
                        bottom_field: int
                NestedChainedMiddle:
                    description: "Middle struct for nested chaining"
                    chained_structs:
                        NestedChainedBottom: NestedChainedBottom
                    fields:
                        middle_field: string
                NestedChainedTop:
                    description: "Top struct for nested chaining"
                    chained_structs:
                        NestedChainedMiddle: NestedChainedMiddle
                    fields:
                        top_field: bool
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo::NestedChainedBase& getNestedChainedBase() { return getNestedChainedBottom().getNestedChainedBase();",
                "void setNestedChainedBase(mongo::NestedChainedBase value) {\n        getNestedChainedBottom().setNestedChainedBase(std::move(value));",
                "void setBase_field(std::int32_t value) {\n        getNestedChainedBase().setBase_field(std::move(value));",
                "mongo::NestedChainedBottom& getNestedChainedBottom() { return getNestedChainedMiddle().getNestedChainedBottom();",
                "void setNestedChainedBottom(mongo::NestedChainedBottom value) {\n        getNestedChainedMiddle().setNestedChainedBottom(std::move(value));",
            ],
        )
        self.assertStringsInFile(
            source,
            [
                "getNestedChainedBase().setBase_field(element._numberInt());",
                "getNestedChainedBottom().setBottom_field(element._numberInt());",
                "getNestedChainedMiddle().setMiddle_field(element.str());",
                "_top_field = element.boolean();",
            ],
        )

        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                NestedChainedNoInlineBase:
                    description: "Base struct for testing nested chains without inline"
                    strict: false
                    fields:
                        base_field: int
                NestedChainedNoInlineBottom:
                    description: "Top struct for nested chaining without inline"
                    inline_chained_structs: false
                    strict: false
                    chained_structs:
                        NestedChainedNoInlineBase: NestedChainedNoInlineBase
                    fields:
                        bottom_field: string
                NestedChainedNoInlineTop:
                    description: "Top struct for nested chaining without inline"
                    strict: false
                    inline_chained_structs: false
                    chained_structs:
                        NestedChainedNoInlineBottom: NestedChainedNoInlineBottom
                    fields:
                        top_field: bool
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo::NestedChainedNoInlineBase& getNestedChainedNoInlineBase() { return getNestedChainedNoInlineBottom().getNestedChainedNoInlineBase();",
                "void setNestedChainedNoInlineBase(mongo::NestedChainedNoInlineBase value) {\n        getNestedChainedNoInlineBottom().setNestedChainedNoInlineBase(std::move(value));",
                "mongo::NestedChainedNoInlineBottom& getNestedChainedNoInlineBottom() { return _nestedChainedNoInlineBottom;",
            ],
        )

        # Inline setters/getters not generated.
        self.assertStringNotInFile(
            header,
            "void setBase_field(std::int32_t value) {\n        getNestedChainedNoInlineBase().setBase_field(std::move(value));",
        )

    def test_callback_validators(self) -> None:
        """Test generation of validators with the 'callback:' tag."""
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                CallbackValidatorStruct:
                    description: Test struct using fields with callback validators.
                    fields:
                        int_even:
                            type: int
                            validator: { callback: 'validateEvenNumber' }
            """
            )
        )
        self.assertStringsInFile(
            source,
            [
                dedent("""\
                        void CallbackValidatorStruct::validateInt_even(IDLParserContext& ctxt, const std::int32_t value)
                        {
                            uassertStatusOK(validateEvenNumber(value));
                        }""")
            ],
        )

    def test_chained_validators(self) -> None:
        """Test generation validators in chained structs."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                BasicValidatorStruct:
                    description: Struct using basic int range validator.
                    fields:
                        field1:
                            type: int
                            validator: { gt: 5 }
                ChainedValidatorStruct:
                    description: Uses a chained struct that includes field with validator.
                    chained_structs:
                        BasicValidatorStruct: BasicValidatorStruct
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["void validateField1(std::int32_t value)"],
        )

    def test_ignore_extra_duplicates(self) -> None:
        """Test generation of structs with 'unsafe_dangerous_disable_extra_field_duplicate_checks: true'."""
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                ExtraCheckStruct:
                    description: Test struct (implicitly) enables checking extra field.
                    strict: false
                    fields:
                        field1: string
            """
            )
        )
        # Without either 'unsafe_dangerous_disable_extra_field_duplicate_checks: false' or
        # 'strict: true', a usedFieldSet is generated to check for extra field duplicates.
        self.assertStringInFile(
            source,
            "std::set<std::string_view> usedFieldSet;",
        )
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                DisableExtraCheckStruct:
                    description: Test struct disables checking extra field.
                    unsafe_dangerous_disable_extra_field_duplicate_checks: false
                    fields:
                        field1: string
            """
            )
        )
        self.assertStringNotInFile(
            source,
            "std::set<std::string_view> usedFieldSet;",
        )

    def test_generic_arguments(self) -> None:
        """Test that structs tagged with 'is_generic_cmd_list: "arg"' generate as a chained struct
        on all commands"""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                GenericStruct:
                    description: Test struct of generic cmd list.
                    is_generic_cmd_list: "arg"
                    fields:
                        field1: int
                        field2: string
            commands:
                BasicCommand:
                    description: Test for a basic command includes generic args.
                    command_name: BasicCommand
                    namespace: ignored
                    api_version: ""
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "const mongo::GenericStruct& getGenericStruct() const",
                "std::int32_t getField1() const",
                "std::string_view getField2() const",
                "mongo::GenericStruct _genericStruct;",
            ],
        )

    def test_concatenate_with_db_command(self) -> None:
        """Test generation command parameters taking a collection name."""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            commands:
                BasicConcatenateWithDbCommand:
                    description: Test for a basic concatenate_with_db command.
                    command_name: BasicConcatenateWithDbCommand
                    namespace: concatenate_with_db
                    api_version: ""
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "NamespaceString _nss;",
            ],
        )
        self.assertStringsInFile(
            source,
            [
                "_nss = NamespaceStringUtil::deserialize(_dbName, collectionName);",
            ],
        )

    def test_supports_doc_sequence(self) -> None:
        """Test generation of fields with 'supports_doc_sequence: true'."""
        _, source = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                BasicStruct:
                    description: Test basic struct.
                    fields:
                        field1: int
            commands:
                DocSequenceCommand:
                    description: Test for a basic command with field marked with supports_doc_sequence.
                    command_name: DocSequenceCommand
                    namespace: ignored
                    api_version: ""
                    fields:
                        field1:
                            type: array<BasicStruct>
                            supports_doc_sequence: true
            """
            )
        )
        self.assertStringsInFile(
            source,
            [
                "for (auto&& sequence : request.sequences)",
                "values.emplace_back(mongo::BasicStruct::parse(sequenceObject, tempContext, dctx));",
            ],
        )

    def test_command_with_type_command_parameter(self) -> None:
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            commands:
                CommandTypeArrayObjectCommand:
                    description: Command with just an array of object parameter
                    command_name: CommandTypeArrayObjectCommand
                    namespace: type
                    api_version: ""
                    type: array<object>
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["std::vector<mongo::BSONObj> _commandParameter;"],
        )

    def test_command_with_reply_type(self) -> None:
        """Test generation of reply types for commands."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                ReplyStruct:
                    description: Test struct that is a reply type.
                    is_command_reply: true
                    strict: false
            commands:
                CommandWithReplyType:
                    description: A command with its reply type specified by an IDL struct.
                    command_name: CommandWithReplyType
                    namespace: ignored
                    api_version: ""
                    reply_type: ReplyStruct
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["using Reply = mongo::ReplyStruct;"],
        )

    def test_stable_api_commands(self) -> None:
        """Test generation of commands with 'api_version: "1"' (non empty string)."""
        header, _ = self.assert_generate_with_basic_types(
            dedent(
                """
            structs:
                EmptyStruct:
                    description: Empty struct.
                    strict: false
            commands:
                APIv1Command:
                    description: A Stable API command.
                    command_name: TestCommandName
                    namespace: ignored
                    strict: true
                    api_version: "1"
                    access_check:
                        none: true
                    reply_type: EmptyStruct
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                dedent("""\
                        template <typename Derived>
                        class TestCommandNameCmdVersion1Gen : public TypedCommand<Derived> {
                       """),
                "using Request = APIv1Command;",
            ],
        )

    def test_binary_compatible_feature_flag_disabled_by_default(self) -> None:
        """Test generation of a disabled by default binary-compatible feature flag"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    default: false
                    fcv_gated: false
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::BinaryCompatibleFeatureFlag gToaster;"],
        )
        self.assertStringNotInFile(header, "mongo/db/incremental_feature_rollout.h")
        self.assertStringsInFile(
            source,
            [
                "mongo::BinaryCompatibleFeatureFlag gToaster{false};",
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_binary_compatible_feature_flag_enabled_by_default(self) -> None:
        """Test generation of an enabled by default binary-compatible feature flag"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    default: true
                    fcv_gated: false
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::BinaryCompatibleFeatureFlag gToaster;"],
        )
        self.assertStringNotInFile(header, "mongo/db/incremental_feature_rollout.h")
        self.assertStringsInFile(
            source,
            [
                "mongo::BinaryCompatibleFeatureFlag gToaster{true};",
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_fcv_gated_feature_flag_disabled_on_all_versions_by_default(self) -> None:
        """Test generation of an FCV-gated feature flag disabled by default for all versions"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    default: false
                    fcv_gated: true
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::FCVGatedFeatureFlag gToaster;"],
        )
        self.assertStringNotInFile(header, "mongo/db/incremental_feature_rollout.h")
        self.assertStringsInFile(
            source,
            [
                'mongo::FCVGatedFeatureFlag gToaster{false, std::string_view{""}};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_fcv_gated_feature_flag_enabled_since_version(self) -> None:
        """Test generation of an FCV-gated feature flag enabled since a specified version"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: >
                      Make toast
                      (Enable on transitional FCV): Lorem ipsum dolor sit amet
                    cpp_varname: gToaster
                    default: true
                    version: 123
                    fcv_gated: true
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::FCVGatedFeatureFlag gToaster;"],
        )
        self.assertStringsInFile(
            source,
            [
                'mongo::FCVGatedFeatureFlag gToaster{true, std::string_view{"123"}};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_fcv_gated_feature_flag_disabled_on_all_versions_by_default_with_enable_on_transitional_fcv(
        self,
    ) -> None:
        """Test generation of an FCV-gated feature flag that specifies to transition on kUpgrading"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: >
                      Make toast
                      (Enable on transitional FCV): Lorem ipsum dolor sit amet
                    cpp_varname: gToaster
                    default: true
                    version: 123
                    fcv_gated: true
                    enable_on_transitional_fcv_UNSAFE: true
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::FCVGatedFeatureFlag gToaster;"],
        )
        self.assertStringsInFile(
            source,
            [
                'mongo::FCVGatedFeatureFlag gToaster{true, std::string_view{"123"}, true};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_fcv_gated_feature_flag_disabled_on_all_versions_by_default_with_enable_on_transitional_fcv_false(
        self,
    ) -> None:
        """Test that the generation of an FCV-gated feature flag that specifies enable_on_transitional_fcv_UNSAFE: false is equivalent to the default"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    default: true
                    version: 123
                    fcv_gated: true
                    enable_on_transitional_fcv_UNSAFE: false
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::FCVGatedFeatureFlag gToaster;"],
        )
        self.assertStringsInFile(
            source,
            [
                'mongo::FCVGatedFeatureFlag gToaster{true, std::string_view{"123"}};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_operation_fcv_only_fcv_gated_feature_flag(self) -> None:
        """Test generation of an FCV-gated feature flag that can only be checked against an Operation FCV"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagOnlyOFCV:
                    description: "Make toast"
                    cpp_varname: gOnlyOFCV
                    default: true
                    version: 123
                    fcv_gated: true
                    check_against_fcv: operation_fcv_only
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::OperationFCVOnlyFCVGatedFeatureFlag gOnlyOFCV;"],
        )
        self.assertStringsInFile(
            source,
            [
                'mongo::OperationFCVOnlyFCVGatedFeatureFlag gOnlyOFCV{true, std::string_view{"123"}};',
                '<FeatureFlagServerParameter>("featureFlagOnlyOFCV", &gOnlyOFCV);',
            ],
        )

    def test_legacy_fcv_snapshot_only_fcv_gated_feature_flag(self) -> None:
        """Test generation of an FCV-gated feature flag that uses the legacy feature flag API"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagLegacyAPIToaster:
                    description: "Make toast"
                    cpp_varname: gLegacyAPIToaster
                    default: true
                    version: 123
                    fcv_gated: true
                    check_against_fcv: legacy_fcv_snapshot_only
            """
            )
        )
        self.assertStringsInFile(
            header,
            ["mongo::LegacyFCVSnapshotOnlyFCVGatedFeatureFlag gLegacyAPIToaster;"],
        )
        self.assertStringsInFile(
            source,
            [
                'mongo::LegacyFCVSnapshotOnlyFCVGatedFeatureFlag gLegacyAPIToaster{true, std::string_view{"123"}};',
                '<FeatureFlagServerParameter>("featureFlagLegacyAPIToaster", &gLegacyAPIToaster);',
            ],
        )

    def test_in_development_incremental_feature_rollout_flag(self) -> None:
        """Test generation of an Incremental Feature Rollout (IFR) feature flag"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    incremental_rollout_phase: in_development
                    fcv_gated: false
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo/db/incremental_feature_rollout.h",
                "mongo::IncrementalRolloutFeatureFlag gToaster;",
            ],
        )
        self.assertStringsInFile(
            source,
            [
                "mongo::IncrementalRolloutFeatureFlag gToaster{"
                + '"featureFlagToaster", RolloutPhase::inDevelopment, false};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_rollout_incremental_feature_rollout_flag(self) -> None:
        """Test generation of an Incremental Feature Rollout (IFR) feature flag"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    incremental_rollout_phase: rollout
                    fcv_gated: false
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo/db/incremental_feature_rollout.h",
                "mongo::IncrementalRolloutFeatureFlag gToaster;",
            ],
        )
        self.assertStringsInFile(
            source,
            [
                "mongo::IncrementalRolloutFeatureFlag gToaster{"
                + '"featureFlagToaster", RolloutPhase::rollout, false};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_release_incremental_feature_rollout_flag(self) -> None:
        """Test generation of an Incremental Feature Rollout (IFR) feature flag"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    incremental_rollout_phase: release
                    fcv_gated: false
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo/db/incremental_feature_rollout.h",
                "mongo::IncrementalRolloutFeatureFlag gToaster;",
            ],
        )
        self.assertStringsInFile(
            source,
            [
                "mongo::IncrementalRolloutFeatureFlag gToaster{"
                + '"featureFlagToaster", RolloutPhase::release, true};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )

    def test_ifr_flag_with_serialize_on_outgoing_requests(self) -> None:
        """Test generation of an IFR flag with serialize_on_outgoing_requests + version"""
        header, source = self.assert_generate_with_basic_types(
            dedent(
                """
            feature_flags:
                featureFlagToaster:
                    description: "Make toast"
                    cpp_varname: gToaster
                    incremental_rollout_phase: in_development
                    fcv_gated: false
                    serialize_on_outgoing_requests: true
                    version: 8.3
            """
            )
        )
        self.assertStringsInFile(
            header,
            [
                "mongo/db/incremental_feature_rollout.h",
                "mongo::IncrementalRolloutFeatureFlag gToaster;",
            ],
        )
        self.assertStringsInFile(
            source,
            [
                "mongo::IncrementalRolloutFeatureFlag gToaster{"
                + '"featureFlagToaster", RolloutPhase::inDevelopment, false, std::string_view{"8.3"}};',
                '<FeatureFlagServerParameter>("featureFlagToaster", &gToaster);',
            ],
        )


class TestAnnotationsCodegen(testcase.IDLTestcase):
    """Direct unit tests for the _gen_annotations_* helpers on _CppSourceFileWriter."""

    def _emit(self, key, value, depth=0):
        # type: (object, object, int) -> str
        """Run _gen_annotations_elem on a fresh writer and return the generated text."""
        stream = io.StringIO()
        source_writer = idl.generator._CppSourceFileWriter(
            idl.writer.IndentedTextWriter(stream), target_arch=""
        )
        source_writer._gen_annotations_elem("builder", key, value, depth=depth)
        return stream.getvalue()

    def test_scalar_string_keyed(self):
        self.assertEqual(self._emit('"k"', "hello"), 'builder.append("k", "hello");\n')

    def test_scalar_string_unkeyed(self):
        self.assertEqual(self._emit(None, "hello"), 'builder.append("hello");\n')

    def test_scalar_bool_true(self):
        self.assertEqual(self._emit('"k"', True), 'builder.append("k", true);\n')

    def test_scalar_bool_false(self):
        self.assertEqual(self._emit('"k"', False), 'builder.append("k", false);\n')

    def test_scalar_int(self):
        self.assertEqual(self._emit('"k"', 3), 'builder.append("k", 3);\n')

    def test_scalar_float(self):
        self.assertEqual(self._emit('"k"', 3.25), 'builder.append("k", 3.25);\n')

    def test_null_keyed(self):
        self.assertEqual(self._emit('"k"', None), 'builder.appendNull("k");\n')

    def test_null_unkeyed(self):
        self.assertEqual(self._emit(None, None), "builder.appendNull();\n")

    def test_empty_dict(self):
        expected = dedent("""\
            {
                BSONObjBuilder sub0(builder.subobjStart("k"));
            }
            """)
        self.assertEqual(self._emit('"k"', {}), expected)

    def test_flat_dict(self):
        expected = dedent("""\
            {
                BSONObjBuilder sub0(builder.subobjStart("k"));
                sub0.append("a", 1);
            }
            """)
        self.assertEqual(self._emit('"k"', {"a": 1}), expected)

    def test_nested_dict_depth_counter(self):
        # Depth increments so nested sub-builder names don't collide.
        expected = dedent("""\
            {
                BSONObjBuilder sub0(builder.subobjStart("root"));
                {
                    BSONObjBuilder sub1(sub0.subobjStart("outer"));
                    sub1.append("inner", 1);
                }
            }
            """)
        self.assertEqual(self._emit('"root"', {"outer": {"inner": 1}}), expected)

    def test_empty_list(self):
        expected = dedent("""\
            {
                BSONArrayBuilder arr0(builder.subarrayStart("k"));
            }
            """)
        self.assertEqual(self._emit('"k"', []), expected)

    def test_flat_list(self):
        expected = dedent("""\
            {
                BSONArrayBuilder arr0(builder.subarrayStart("k"));
                arr0.append(1);
                arr0.append(2);
            }
            """)
        self.assertEqual(self._emit('"k"', [1, 2]), expected)

    def test_list_of_dicts(self):
        # Items inside a list use the unkeyed subobjStart form and advance depth.
        expected = dedent("""\
            {
                BSONArrayBuilder arr0(builder.subarrayStart("k"));
                {
                    BSONObjBuilder sub1(arr0.subobjStart());
                    sub1.append("a", 1);
                }
                {
                    BSONObjBuilder sub1(arr0.subobjStart());
                    sub1.append("b", 2);
                }
            }
            """)
        self.assertEqual(self._emit('"k"', [{"a": 1}, {"b": 2}]), expected)

    def test_scalar_rejects_date(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', datetime.date(2026, 4, 14))

    def test_scalar_rejects_datetime(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', datetime.datetime(2026, 4, 14, 10, 30))

    def test_scalar_rejects_nan(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', float("nan"))

    def test_scalar_rejects_positive_inf(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', float("inf"))

    def test_scalar_rejects_negative_inf(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', float("-inf"))

    def test_scalar_rejects_bytes(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', b"hello")

    def test_scalar_rejects_set(self):
        with self.assertRaises(ValueError):
            self._emit('"k"', {"a", "b"})


if __name__ == "__main__":
    unittest.main()
