# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0
"""Utility methods and classes for testing IDL passes."""

import io
import os
import unittest
from pathlib import Path
from textwrap import dedent
from typing import Any

import yaml
from referencing import Registry, Resource
from referencing.jsonschema import DRAFT202012

if __name__ == "testcase":
    import sys
    from os import path

    sys.path.append(path.dirname(path.dirname(path.abspath(__file__))))
    from context import idl
else:
    from .context import idl


_schema_registry: Registry | None = None


def load_idl_schema_registry() -> Registry:
    """Build a registry holding the schema files so `$ref`s across them resolve.

    Cached because the schema files do not change during a run.
    """
    global _schema_registry

    if _schema_registry is None:
        schemas_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        schema_files = (
            "idl_schema.yml",
            "idl/plugins/metrics/metrics_schema.yml",
        )
        registry = Registry()
        for schema_file in schema_files:
            with open(os.path.join(schemas_dir, schema_file), "r", encoding="utf8") as f:
                contents = yaml.safe_load(f)
            resource = Resource(contents=contents, specification=DRAFT202012)
            registry = registry.with_resource(schema_file, resource)
        _schema_registry = registry

    return _schema_registry


def errors_to_str(errors: idl.errors.ParserErrorCollection | None) -> str:
    """Dump the list of errors as a multiline text string."""
    if errors is not None:
        return "\n".join(errors.to_list())
    return "<empty>"


class NothingImportResolver(idl.parser.ImportResolverBase):
    """An import resolver that does nothing."""

    def resolve(self, base_file: str, imported_file_name: str) -> str:
        """Return the complete path to an imported file name."""
        return imported_file_name

    def open(self, resolved_file_name: str) -> Any:
        """Return an empty io.Stream."""
        return io.StringIO("")


class DictionaryImportResolver(idl.parser.ImportResolverBase):
    """An import resolver resolves files from a dictionary."""

    def __init__(self, import_dict: dict[str, str]) -> None:
        """Construct a DictionaryImportResolver."""
        self._import_dict = import_dict
        super().__init__()

    def resolve(self, base_file: str, imported_file_name: str) -> str | None:
        """Return the complete path to an imported file name."""
        if imported_file_name not in self._import_dict:
            return None

        return "imported_%s" % (imported_file_name)

    def open(self, resolved_file_name: str) -> Any:
        """Return an io.Stream for the requested file."""
        assert resolved_file_name.startswith("imported_")
        imported_file_name = resolved_file_name.replace("imported_", "")

        return io.StringIO(self._import_dict[imported_file_name])


class IDLTestcase(unittest.TestCase):
    """IDL Test case base class."""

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

    @property
    def src_dir(self) -> str:
        """Get the repo's src directory, which holds the .idl files the tests import."""
        return str(Path(__file__).absolute().parents[3] / "src")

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
        basic_types_path = os.path.join(self.src_dir, "mongo", "db", "basic_types.idl")
        idl_file = self.IDLFile(self, basic_types_path)
        # Remove existing class definitions in `basic_types.idl` for structs and commands because
        # we want to test our own structs and commands in `idl_defs`.
        idl_file.clear_structs_and_commands()
        idl_file.merge_with_idl_string(idl_defs)
        return self.assert_generate(str(idl_file))

    def _parse(
        self, doc_str: str, resolver: idl.parser.ImportResolverBase, file_name: str = "unknown"
    ) -> idl.syntax.IDLParsedSpec:
        """Parse a document and throw a unittest failure if it fails to parse as a valid YAML document."""

        try:
            return idl.parser.parse(doc_str, file_name, resolver)
        except:
            self.fail("Failed to parse document:\n%s" % (doc_str))

    def _assert_parse(self, doc_str: str, parsed_doc: idl.syntax.IDLParsedSpec) -> None:
        """Assert a document parsed correctly and produced no errors."""
        self.assertIsNone(
            parsed_doc.errors,
            "Expected no parser errors\nFor document:\n%s\nReceived errors:\n\n%s"
            % (doc_str, errors_to_str(parsed_doc.errors)),
        )
        self.assertIsNotNone(parsed_doc.spec, "Expected a parsed doc")

    def assert_parse(
        self,
        doc_str: str,
        resolver: idl.parser.ImportResolverBase = NothingImportResolver(),
        file_name: str = "unknown",
    ) -> idl.syntax.IDLParsedSpec:
        """Assert a document parsed correctly by the IDL compiler and return the parsed doc."""
        parsed_doc = self._parse(doc_str, resolver, file_name)
        self._assert_parse(doc_str, parsed_doc)
        return parsed_doc

    def assert_parse_fail(
        self,
        doc_str: str,
        error_id: str,
        multiple: bool = False,
        resolver: idl.parser.ImportResolverBase = NothingImportResolver(),
        file_name: str = "unknown",
        error_substr: str | None = None,
    ) -> None:
        """
        Assert a document parsed correctly by the YAML parser, but not by the IDL compiler.

        Asserts only one error is found in the document to make future IDL changes easier.
        """
        parsed_doc = self._parse(doc_str, resolver, file_name)

        self.assertIsNone(parsed_doc.spec, "Expected no parsed doc")
        self.assertIsNotNone(parsed_doc.errors, "Expected parser errors")
        assert parsed_doc.errors is not None  # Checked by the assertion above.

        # Assert that negative test cases are only testing one fault in a test.
        # This is impossible to assert for all tests though.
        self.assertTrue(
            multiple or parsed_doc.errors.count() == 1,
            "For document:\n%s\nExpected only error message '%s' but received multiple errors:\n\n%s"
            % (doc_str, error_id, errors_to_str(parsed_doc.errors)),
        )

        self.assertTrue(
            parsed_doc.errors.contains(error_id),
            "For document:\n%s\nExpected error message '%s' but received only errors:\n %s"
            % (doc_str, error_id, errors_to_str(parsed_doc.errors)),
        )

        self._assert_error_substr(doc_str, error_substr, parsed_doc.errors)

    def _assert_error_substr(
        self,
        doc_str: str,
        error_substr: str | None,
        errors: idl.errors.ParserErrorCollection | None,
    ) -> None:
        """When `error_substr` is given, assert some error's text contains it."""
        if error_substr is not None:
            assert errors is not None  # Callers check for errors first.
            self.assertTrue(
                any(error_substr in line for line in errors.to_list()),
                "For document:\n%s\nExpected error text '%s' but received only errors:\n\n%s"
                % (doc_str, error_substr, errors_to_str(errors)),
            )

    def assert_bind(
        self,
        doc_str: str,
        resolver: idl.parser.ImportResolverBase = NothingImportResolver(),
        file_name: str = "unknown",
    ) -> idl.ast.IDLAST:
        """Assert a document parsed and bound correctly by the IDL compiler and return the bound doc."""
        parsed_doc = self._parse(doc_str, resolver, file_name)
        self._assert_parse(doc_str, parsed_doc)

        bound_doc = idl.binder.bind(parsed_doc.get_spec())

        self.assertIsNone(
            bound_doc.errors,
            "Expected no binder errors\nFor document:\n%s\nReceived errors:\n\n%s"
            % (doc_str, errors_to_str(bound_doc.errors)),
        )
        self.assertIsNotNone(bound_doc.spec, "Expected a bound doc")

        return bound_doc.get_spec()

    def assert_bind_fail(
        self,
        doc_str: str,
        error_id: str,
        multiple: bool = False,
        resolver: idl.parser.ImportResolverBase = NothingImportResolver(),
        file_name: str = "unknown",
        error_substr: str | None = None,
    ) -> None:
        """
        Assert a document parsed correctly by the YAML parser and IDL parser, but not bound by the IDL binder.

        Asserts only one error is found in the document to make future IDL changes easier.
        """
        parsed_doc = self._parse(doc_str, resolver, file_name)
        self._assert_parse(doc_str, parsed_doc)

        bound_doc = idl.binder.bind(parsed_doc.get_spec())

        self.assertIsNone(bound_doc.spec, "Expected no bound doc\nFor document:\n%s\n" % (doc_str))
        self.assertIsNotNone(bound_doc.errors, "Expected binder errors")
        assert bound_doc.errors is not None  # Checked by the assertion above.

        # Assert that negative test cases are only testing one fault in a test.
        # This is impossible to assert for all tests though.
        self.assertTrue(
            (multiple and bound_doc.errors.count() >= 1) or bound_doc.errors.count() == 1,
            "For document:\n%s\nExpected only error message '%s' but received multiple errors:\n\n%s"
            % (doc_str, error_id, errors_to_str(bound_doc.errors)),
        )

        self.assertTrue(
            bound_doc.errors.contains(error_id),
            "For document:\n%s\nExpected error message '%s' but received only errors:\n %s"
            % (doc_str, error_id, errors_to_str(bound_doc.errors)),
        )

        self._assert_error_substr(doc_str, error_substr, bound_doc.errors)

    def assert_generate(
        self, doc_str: str, resolver: idl.parser.ImportResolverBase = NothingImportResolver()
    ) -> tuple[str, str]:
        """Assert a document parsed, bound, and generated correctly by the IDL compiler."""
        spec = self.assert_bind(doc_str, resolver)

        header = idl.generator.generate_header_str(spec)
        source = idl.generator.generate_source_str(spec, "fake", "fake_header")

        return (header, source)
