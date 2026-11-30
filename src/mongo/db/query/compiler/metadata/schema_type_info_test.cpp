// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/metadata/schema_type_info.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/json.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/compiler/parsers/matcher/expression_parser.h"
#include "mongo/unittest/unittest.h"

#include <string>
#include <string_view>

namespace mongo {
namespace {

using namespace pipeline::type_system;

std::unique_ptr<MatchExpression> parseMatchExpr(const std::string& query) {
    boost::intrusive_ptr<ExpressionContextForTest> expCtx(new ExpressionContextForTest());
    auto result = MatchExpressionParser::parse(fromjson(query),
                                               expCtx,
                                               ExtensionsCallbackNoop(),
                                               MatchExpressionParser::kAllowAllSpecialFeatures);
    ASSERT_OK(result.getStatus()) << query;
    return std::move(result.getValue());
}

TEST(SchemaTypeInfoTest, DefaultConstructedIsAnyObject) {
    SchemaTypeInfo info;
    ASSERT_TRUE(info.getPathType(FieldRef("x")) == Type::any());
    ASSERT_TRUE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, EmptySchemaTypeInfoIsAnyObject) {
    auto info = SchemaTypeInfo::empty();
    ASSERT_TRUE(info.getPathType(FieldRef("x")) == Type::any());
    ASSERT_TRUE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, PopulateFromNullValidatorLeavesAnyObject) {
    SchemaTypeInfo info;
    info.populateFromValidator(nullptr);
    ASSERT_TRUE(info.getPathType(FieldRef("x")) == Type::any());
    ASSERT_TRUE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, PopulateFromValidatorNarrowsFieldType) {
    auto expr = parseMatchExpr("{x: {$_internalSchemaType: 'string'}}");

    SchemaTypeInfo info;
    info.populateFromValidator(expr.get());

    // The predicate is narrowed to 'string', but 'object' is definitely excluded.
    ASSERT_TRUE(info.getPathType(FieldRef("x")).hasType(BSONType::string));
    ASSERT_FALSE(info.getPathType(FieldRef("x")).hasType(BSONType::object));
}

TEST(SchemaTypeInfoTest, PopulateFromValidatorRebuildsFromScratch) {
    auto stringExpr = parseMatchExpr("{x: {$_internalSchemaType: 'string'}}");
    auto numberExpr = parseMatchExpr("{x: {$_internalSchemaType: 'number'}}");

    SchemaTypeInfo info;
    info.populateFromValidator(stringExpr.get());
    info.populateFromValidator(numberExpr.get());

    // The second call must not narrow on top of the first, but rebuild from 'anyObject'.
    ASSERT_FALSE(info.getPathType(FieldRef("x")).hasType(BSONType::string));
    ASSERT_TRUE(info.getPathType(FieldRef("x")).hasType(BSONType::numberInt));
}

TEST(SchemaTypeInfoTest, PopulateFromValidatorLeavesFieldUnknownForNonTypePredicate) {
    auto expr = parseMatchExpr("{x: {$gt: 5}}");

    SchemaTypeInfo info;
    info.populateFromValidator(expr.get());

    // Narrowing doesn't understand $gt, so nothing can be determined about 'x': it's still
    // possible for 'x' to hold any type, including an array.
    ASSERT_TRUE(info.getPathType(FieldRef("x")) == Type::any());
    ASSERT_TRUE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, PopulateFromValidatorNarrowsOptionalFieldForJSONSchemaBsonType) {
    auto expr = parseMatchExpr("{$jsonSchema: {properties: {x: {bsonType: 'string'}}}}");

    SchemaTypeInfo info;
    info.populateFromValidator(expr.get());

    // Without "required", 'x' may be absent, but if present its "bsonType" keyword translates to an
    // InternalSchemaTypeExpression that forces it to be a string. InternalSchemaTypeExpression does
    // not traverse leaf arrays, so 'x' can never be an array.
    ASSERT_EQ(info.getPathType(FieldRef("x")).toDebugString(), "missing|string");
    ASSERT_FALSE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, PopulateFromValidatorWithTypedRequiredField) {
    auto expr =
        parseMatchExpr("{$jsonSchema: {required: ['x'], properties: {x: {bsonType: 'string'}}}}");
    auto serialized =
        "{ $and: [ { $and: [{ $and: [{ x: { $_internalSchemaType: [2] } }] }] },"
        "          { $and: [{ x: { $exists: true } }] }]}";
    ASSERT_BSONOBJ_EQ(expr->serialize(), fromjson(serialized));

    SchemaTypeInfo info;
    info.populateFromValidator(expr.get());

    // "required" forces 'x' to exist and "bsonType" forces it to be a string, so 'x' is exactly a
    // string and can never be an array.
    ASSERT_EQ(info.getPathType(FieldRef("x")).toDebugString(), "string");
    ASSERT_FALSE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayIsTrueByDefault) {
    SchemaTypeInfo info;
    ASSERT_TRUE(info.canPathBeArray(FieldRef("x")));
    ASSERT_TRUE(info.canPathBeArray(FieldRef("x.y")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayWithEmptyPath) {
    ASSERT_TRUE(SchemaTypeInfo().canPathBeArray(FieldRef("")));
    ASSERT_FALSE(SchemaTypeInfo(Type::never()).canPathBeArray(FieldRef("")));
    SchemaTypeInfo known(Type::object({{"", Type(BSONType::string, Extent::kAll)}}, Open::kNo));
    ASSERT_FALSE(known.canPathBeArray(FieldRef("")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayWithUnusualFieldNames) {
    SchemaTypeInfo unknown;
    SchemaTypeInfo known(Type::object({{"a", Type(BSONType::string, Extent::kAll)}}, Open::kNo));

    for (const auto* path : {"a.", "a..b", ".a", "$invalidField", "a.$invalidField"}) {
        ASSERT_TRUE(unknown.canPathBeArray(FieldRef(path))) << path;
        ASSERT_FALSE(known.canPathBeArray(FieldRef(path))) << path;
    }

    Type inner = Type::object({{"", Type(BSONType::array, Extent::kAll)},
                               {"$invalidField", Type(BSONType::array, Extent::kAll)}},
                              Open::kNo);
    SchemaTypeInfo named(Type::object({{"a", inner},
                                       {"", Type(BSONType::array, Extent::kAll)},
                                       {"$invalidField", Type(BSONType::array, Extent::kAll)}},
                                      Open::kNo));
    for (const auto* path : {"a.", "a..b", ".a", "$invalidField", "a.$invalidField"}) {
        ASSERT_TRUE(named.canPathBeArray(FieldRef(path))) << path;
    }
}

TEST(SchemaTypeInfoTest, CanPathBeArrayWithOverDeepPath) {
    std::string path = "a";
    for (int i = 0; i < BSONDepth::kDefaultMaxAllowableDepth; ++i) {
        path += ".b";
    }

    ASSERT_TRUE(SchemaTypeInfo().canPathBeArray(FieldRef(path)));
    SchemaTypeInfo known(Type::object({{"a", Type(BSONType::string, Extent::kAll)}}, Open::kNo));
    ASSERT_FALSE(known.canPathBeArray(FieldRef(path)));
}

TEST(SchemaTypeInfoTest, EmbeddedNullCannotBePassedAsFieldRef) {
    ASSERT_THROWS_CODE(FieldRef(std::string_view("a\0b", 3)), AssertionException, 9867600);
}

TEST(SchemaTypeInfoTest, CanPathBeArrayIsFalseWhenFieldTypeExcludesArray) {
    Type root = Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes);
    SchemaTypeInfo info(root);

    ASSERT_FALSE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayStopsAtScalarField) {
    Type root = Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes);
    SchemaTypeInfo info(root);

    ASSERT_FALSE(info.canPathBeArray(FieldRef("x.y")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayStopsAtNever) {
    SchemaTypeInfo info(Type::never());

    ASSERT_FALSE(info.canPathBeArray(FieldRef("x.y")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayIsTrueWhenFieldTypeIsArray) {
    auto expr = parseMatchExpr("{x: {$type: 'array'}}");

    SchemaTypeInfo info;
    info.populateFromValidator(expr.get());

    ASSERT_TRUE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayIsFalseWhenFieldTypeIsNotArray) {
    auto expr = parseMatchExpr("{x: {$not: {$type: 'array'}}}");

    SchemaTypeInfo info;
    info.populateFromValidator(expr.get());

    ASSERT_FALSE(info.canPathBeArray(FieldRef("x")));
}

TEST(SchemaTypeInfoTest, CanPathBeArrayChecksEveryPathComponent) {
    Type inner = Type::object({{"b", Type(BSONType::array, Extent::kAll)}}, Open::kYes);
    Type root = Type::object({{"a", inner}}, Open::kYes);
    SchemaTypeInfo info(root);

    // 'a' itself is never an array, only its 'b' field is.
    ASSERT_FALSE(info.canPathBeArray(FieldRef("a")));
    ASSERT_TRUE(info.canPathBeArray(FieldRef("a.b")));
    // 'a.b.c' traverses through the array at 'a.b', so it can also be an array.
    ASSERT_TRUE(info.canPathBeArray(FieldRef("a.b.c")));
}

const NamespaceString kTestNss = NamespaceString::createNamespaceString_forTest("test.schema");

TEST(CollectionSchemaCheckerTest, DoesNotKillWhenTypeIsUnchanged) {
    SchemaTypeInfo current(Type::anyObject());
    CollectionSchemaChecker checker;
    checker.uassertIfInvalidatedAndSyncSchema(current, kTestNss);

    checker.uassertIfInvalidatedAndSyncSchema(current, kTestNss);
}

TEST(CollectionSchemaCheckerTest, KillsPlanWhenTypeChanges) {
    SchemaTypeInfo current(Type::anyObject());
    CollectionSchemaChecker checker;
    checker.uassertIfInvalidatedAndSyncSchema(current, kTestNss);

    current =
        SchemaTypeInfo(Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes));
    ASSERT_THROWS_CODE(checker.uassertIfInvalidatedAndSyncSchema(current, kTestNss),
                       DBException,
                       ErrorCodes::QueryPlanKilled);
}

TEST(CollectionSchemaCheckerTest, SyncsTypeAfterKill) {
    SchemaTypeInfo current(Type::anyObject());
    CollectionSchemaChecker checker;
    checker.uassertIfInvalidatedAndSyncSchema(current, kTestNss);

    current =
        SchemaTypeInfo(Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes));
    ASSERT_THROWS_CODE(checker.uassertIfInvalidatedAndSyncSchema(current, kTestNss),
                       DBException,
                       ErrorCodes::QueryPlanKilled);

    checker.uassertIfInvalidatedAndSyncSchema(current, kTestNss);
}

TEST(CollectionSchemaCheckerTest, DoesNotKillWhenRebuiltTypeIsEqual) {
    CollectionSchemaChecker checker;
    checker.uassertIfInvalidatedAndSyncSchema(
        SchemaTypeInfo(Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes)),
        kTestNss);
    checker.uassertIfInvalidatedAndSyncSchema(
        SchemaTypeInfo(Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes)),
        kTestNss);
}

TEST(CollectionSchemaCheckerTest, KillsPlanWhenTypeBecomesUnconstrained) {
    CollectionSchemaChecker checker;
    checker.uassertIfInvalidatedAndSyncSchema(
        SchemaTypeInfo(Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes)),
        kTestNss);
    ASSERT_THROWS_CODE(checker.uassertIfInvalidatedAndSyncSchema(SchemaTypeInfo(), kTestNss),
                       DBException,
                       ErrorCodes::QueryPlanKilled);
}

TEST(CollectionSchemaCheckerTest, KillsPlanWhenNestedFieldTypeChanges) {
    const auto schemaWithNestedField = [](BSONType fieldType) {
        return SchemaTypeInfo(Type::object(
            {{"x", Type::object({{"y", Type(fieldType, Extent::kAll)}}, Open::kYes)}}, Open::kYes));
    };
    CollectionSchemaChecker checker;
    checker.uassertIfInvalidatedAndSyncSchema(schemaWithNestedField(BSONType::string), kTestNss);
    ASSERT_THROWS_WHAT(checker.uassertIfInvalidatedAndSyncSchema(
                           schemaWithNestedField(BSONType::numberInt), kTestNss),
                       DBException,
                       "query plan killed :: collection schema metadata changed during yield: "
                       "namespace=test.schema");
}

TEST(CollectionSchemaCheckerTest, EachCheckerTracksItsOwnNamespaceIndependently) {
    const auto otherNss = NamespaceString::createNamespaceString_forTest("test.other");
    const SchemaTypeInfo constrained(
        Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes));

    CollectionSchemaChecker first;
    CollectionSchemaChecker second;
    first.uassertIfInvalidatedAndSyncSchema(constrained, kTestNss);
    second.uassertIfInvalidatedAndSyncSchema(constrained, otherNss);

    // Only the checker whose schema changed kills, and it names its own namespace.
    ASSERT_THROWS_WHAT(first.uassertIfInvalidatedAndSyncSchema(SchemaTypeInfo(), kTestNss),
                       DBException,
                       "query plan killed :: collection schema metadata changed during yield: "
                       "namespace=test.schema");
    second.uassertIfInvalidatedAndSyncSchema(constrained, otherNss);
}

TEST(SchemaTypeInfoTest, GetPathTypeOfEmptyPathIsTheEmptyField) {
    const Type root = Type::object({{"", Type(BSONType::string, Extent::kAll)}}, Open::kYes);
    ASSERT_TRUE(SchemaTypeInfo(root).getPathType(FieldRef("")) ==
                Type(BSONType::string, Extent::kAll));
}

TEST(SchemaTypeInfoTest, GetPathTypeIsMissingWhenTheRootCoversNoObject) {
    ASSERT_TRUE(SchemaTypeInfo(Type::anyScalar()).getPathType(FieldRef("a")) == Type::missing());
}

TEST(SchemaTypeInfoTest, GetPathTypeIsNeverWhenTheRootCoversNoValue) {
    ASSERT_TRUE(SchemaTypeInfo(Type::never()).getPathType(FieldRef("a")) == Type::never());
}

TEST(SchemaTypeInfoTest, GetPathTypeOfADeepUnmodelledPathIsAny) {
    ASSERT_TRUE(SchemaTypeInfo().getPathType(FieldRef("a.b.c")) == Type::any());
}

}  // namespace
}  // namespace mongo
