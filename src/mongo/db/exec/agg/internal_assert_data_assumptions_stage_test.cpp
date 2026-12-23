// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/internal_assert_data_assumptions_stage.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/document_source_internal_assert_data_assumptions.h"
#include "mongo/db/pipeline/document_source_mock.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/framework.h"

namespace mongo {
namespace {

using InternalInternalAssertDataAssumptionsStageTest = AggregationContextFixture;
using InternalInternalAssertDataAssumptionsStageDeathTest = AggregationContextFixture;

DocumentSourceInternalAssertDataAssumptions::PathTypes nonArrayTypes(
    std::initializer_list<std::string_view> paths) {
    std::set<BSONType> allowed;
    for (int code = static_cast<int>(BSONType::minKey); code <= static_cast<int>(BSONType::maxKey);
         ++code) {
        if (isValidBSONType(code) && code != static_cast<int>(BSONType::eoo) &&
            code != static_cast<int>(BSONType::array)) {
            allowed.insert(static_cast<BSONType>(code));
        }
    }
    DocumentSourceInternalAssertDataAssumptions::PathTypes result;
    for (auto path : paths) {
        result.emplace(FieldPath(path), allowed);
    }
    return result;
}

TEST_F(InternalInternalAssertDataAssumptionsStageTest, EmptyPathSetAllowsAllDocuments) {
    auto expCtx = getExpCtx();
    auto validateSource = DocumentSourceInternalAssertDataAssumptions::create(expCtx, {});

    auto mockStage = exec::agg::MockStage::createForTest({"{a: 1}", "{a: [1, 2]}"}, expCtx);
    auto query = exec::agg::buildStageAndStitch(validateSource, mockStage);

    // With an empty path set, all documents should pass through
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isEOF());
}

TEST_F(InternalInternalAssertDataAssumptionsStageTest, ScalarFieldsPassValidation) {
    auto expCtx = getExpCtx();
    auto validateSource = DocumentSourceInternalAssertDataAssumptions::create(
        expCtx, nonArrayTypes({"a", "b", "c.d"}));

    auto mockStage = exec::agg::MockStage::createForTest(
        {"{a: 1, b: 'string', c: {d: 42}}", "{a: 2, b: 'another', c: {d: 100}}"}, expCtx);
    auto query = exec::agg::buildStageAndStitch(validateSource, mockStage);

    // All documents have scalar values, should pass validation
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isEOF());
}

TEST_F(InternalInternalAssertDataAssumptionsStageTest, MissingFieldsPassValidation) {
    auto expCtx = getExpCtx();
    auto validateSource = DocumentSourceInternalAssertDataAssumptions::create(
        expCtx, nonArrayTypes({"nonExistent", "another"}));

    auto mockStage = exec::agg::MockStage::createForTest({"{a: 1}", "{b: 2}"}, expCtx);
    auto query = exec::agg::buildStageAndStitch(validateSource, mockStage);

    // Fields don't exist in documents, should pass validation
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isEOF());
}

DEATH_TEST_F(InternalInternalAssertDataAssumptionsStageDeathTest,
             ArrayFieldFailsValidation,
             "type validation failed") {
    auto expCtx = getExpCtx();
    auto validateSource =
        DocumentSourceInternalAssertDataAssumptions::create(expCtx, nonArrayTypes({"a"}));

    auto mockStage = exec::agg::MockStage::createForTest({"{a: [1, 2]}"}, expCtx);
    auto query = exec::agg::buildStageAndStitch(validateSource, mockStage);

    query->getNext();
}

DEATH_TEST_F(InternalInternalAssertDataAssumptionsStageDeathTest,
             NestedArrayFieldFailsValidation,
             "type validation failed") {
    auto expCtx = getExpCtx();
    auto validateSource =
        DocumentSourceInternalAssertDataAssumptions::create(expCtx, nonArrayTypes({"a.b.c"}));

    auto mockStage = exec::agg::MockStage::createForTest({"{a: {b: {c: [1]}}}"}, expCtx);
    auto query = exec::agg::buildStageAndStitch(validateSource, mockStage);

    // Nested array should trigger validation failure
    query->getNext();
}

TEST_F(InternalInternalAssertDataAssumptionsStageTest, MultipleFieldsValidation) {
    auto expCtx = getExpCtx();
    auto validateSource = DocumentSourceInternalAssertDataAssumptions::create(
        expCtx, nonArrayTypes({"x", "y", "z.nested"}));

    auto mockStage = exec::agg::MockStage::createForTest(
        {"{x: 1, y: 'text', z: {nested: 42}}", "{x: 2, y: 'more', z: {nested: 100}}"}, expCtx);
    auto query = exec::agg::buildStageAndStitch(validateSource, mockStage);

    // Multiple scalar fields should all pass
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isAdvanced());
    ASSERT_TRUE(query->getNext().isEOF());
}

TEST_F(InternalInternalAssertDataAssumptionsStageTest, PresentTypesAndMissingFieldsPassValidation) {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a", bsonTypes: ["int", "string"]},
                {path: "b.c", bsonTypes: ["null", "object"]},
                {path: "array", bsonTypes: ["array"]}]
    }})");
    auto source = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                              getExpCtx());
    auto mockStage = exec::agg::MockStage::createForTest({"{a: 1, b: {c: null}, array: [1, 'x']}",
                                                          "{a: 'x', b: {c: {nested: [1]}}}",
                                                          "{}",
                                                          "{b: 1}"},
                                                         getExpCtx());
    auto query = exec::agg::buildStageAndStitch(source, mockStage);

    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(query->getNext().isAdvanced());
    }
    ASSERT_TRUE(query->getNext().isEOF());
}

DEATH_TEST_F(InternalInternalAssertDataAssumptionsStageDeathTest,
             WrongTypeFailsValidation,
             "field 'a.b'") {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a.b", bsonTypes: ["int", "string"]}]
    }})");
    auto source = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                              getExpCtx());
    auto mockStage = exec::agg::MockStage::createForTest({"{a: {b: true}}"}, getExpCtx());
    auto query = exec::agg::buildStageAndStitch(source, mockStage);
    query->getNext();
}

DEATH_TEST_F(InternalInternalAssertDataAssumptionsStageDeathTest,
             NumericTypesAreNotCoerced,
             "type validation failed") {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a", bsonTypes: ["int"]}]
    }})");
    auto source = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                              getExpCtx());
    auto mockStage = exec::agg::MockStage::createForTest({"{a: 1.5}"}, getExpCtx());
    auto query = exec::agg::buildStageAndStitch(source, mockStage);
    query->getNext();
}

DEATH_TEST_F(InternalInternalAssertDataAssumptionsStageDeathTest,
             NullIsNotMissing,
             "type validation failed") {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a", bsonTypes: ["int"]}]
    }})");
    auto source = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                              getExpCtx());
    auto mockStage = exec::agg::MockStage::createForTest({"{a: null}"}, getExpCtx());
    auto query = exec::agg::buildStageAndStitch(source, mockStage);
    query->getNext();
}

DEATH_TEST_F(InternalInternalAssertDataAssumptionsStageDeathTest,
             EmptyTypeSetRejectsPresentValues,
             "type validation failed") {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a", bsonTypes: []}]
    }})");
    auto source = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                              getExpCtx());
    auto mockStage = exec::agg::MockStage::createForTest({"{}", "{a: []}"}, getExpCtx());
    auto query = exec::agg::buildStageAndStitch(source, mockStage);
    ASSERT_TRUE(query->getNext().isAdvanced());
    query->getNext();
}

}  // namespace
}  // namespace mongo
