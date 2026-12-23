// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_internal_assert_data_assumptions.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/optimization/optimize.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/framework.h"
#include "mongo/unittest/server_parameter_guard.h"

namespace mongo {
namespace {

using DocumentSourceInternalAssertDataAssumptionsTest = AggregationContextFixture;

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, SerializeForCloning) {
    auto expCtx = getExpCtx();
    DocumentSourceInternalAssertDataAssumptions::PathTypes pathTypes = {
        {FieldPath("a"), {BSONType::numberInt}}, {FieldPath("b.c"), {BSONType::string}}};
    auto validateSource =
        DocumentSourceInternalAssertDataAssumptions::create(expCtx, std::move(pathTypes));

    query_shape::SerializationOptions opts;
    opts.serializeForCloning = true;

    auto serialized = validateSource->serialize(opts).getDocument().toBson();
    ASSERT_BSONOBJ_EQ(serialized, fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a", bsonTypes: ["int"]}, {path: "b.c", bsonTypes: ["string"]}]
    }})"));
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, SerializeWithRedaction) {
    auto expCtx = getExpCtx();
    DocumentSourceInternalAssertDataAssumptions::PathTypes pathTypes = {
        {FieldPath("a"), {BSONType::numberInt}}, {FieldPath("b.c"), {BSONType::string}}};
    auto validateSource =
        DocumentSourceInternalAssertDataAssumptions::create(expCtx, std::move(pathTypes));

    query_shape::SerializationOptions opts;
    opts.transformIdentifiers = true;
    opts.transformIdentifiersCallback = [](std::string_view s) -> std::string {
        return "HASH(" + std::string{s} + ")";
    };

    auto serialized = validateSource->serialize(opts).getDocument().toBson();
    ASSERT_BSONOBJ_EQ(serialized, fromjson(R"json({$_internalAssertDataAssumptions: {
        types: [{path: "HASH(a)", bsonTypes: ["int"]},
                {path: "HASH(b).HASH(c)", bsonTypes: ["string"]}]
    }})json"));
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, CreateFromBson) {
    auto expCtx = getExpCtx();
    BSONObj spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a", bsonTypes: ["int"]}]
    }})");

    auto stage =
        DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(), expCtx);

    ASSERT_TRUE(stage);
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, TypeAssertionsRoundTrip) {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "b.c", bsonTypes: ["string", "int"]},
                {path: "missing", bsonTypes: []}]
    }})");
    auto stage = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                             getExpCtx());

    query_shape::SerializationOptions opts;
    opts.serializeForCloning = true;
    auto serialized = stage->serialize(opts).getDocument().toBson();
    ASSERT_BSONOBJ_EQ(serialized, spec);
    auto reparsed = DocumentSourceInternalAssertDataAssumptions::createFromBson(
        serialized.firstElement(), getExpCtx());
    ASSERT_BSONOBJ_EQ(reparsed->serialize(opts).getDocument().toBson(), spec);
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, SkipsInvalidAutoInsertedFieldPaths) {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "$invalid", bsonTypes: ["int"]},
                {path: "valid", bsonTypes: ["string"]}]
    }})");
    auto stage = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                             getExpCtx());

    ASSERT_BSONOBJ_EQ(stage->serialize().getDocument().toBson(),
                      fromjson(R"({$_internalAssertDataAssumptions: {
                          types: [{path: "valid", bsonTypes: ["string"]}]
                      }})"));
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, TypeAssertionsRedactOnlyPaths) {
    auto spec = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a.b", bsonTypes: ["int"]}]
    }})");
    auto stage = DocumentSourceInternalAssertDataAssumptions::createFromBson(spec.firstElement(),
                                                                             getExpCtx());
    query_shape::SerializationOptions opts;
    opts.transformIdentifiers = true;
    opts.transformIdentifiersCallback = [](std::string_view s) {
        return "HASH(" + std::string{s} + ")";
    };

    ASSERT_BSONOBJ_EQ(stage->serialize(opts).getDocument().toBson(),
                      fromjson(R"json({$_internalAssertDataAssumptions: {
                          types: [{path: "HASH(a).HASH(b)", bsonTypes: ["int"]}]
                      }})json"));
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, RejectsMalformedTypeAssertions) {
    for (auto spec : {
             R"({types: {path: "a", bsonTypes: ["int"]}})",
             R"({types: ["a"]})",
             R"({types: [{path: 1, bsonTypes: ["int"]}]})",
             R"({types: [{path: "a", bsonTypes: "int"}]})",
             R"({types: [{path: "a", bsonTypes: [1]}]})",
         }) {
        auto stage = BSON("$_internalAssertDataAssumptions" << fromjson(spec));
        ASSERT_THROWS_CODE(DocumentSourceInternalAssertDataAssumptions::createFromBson(
                               stage.firstElement(), getExpCtx()),
                           DBException,
                           ErrorCodes::TypeMismatch);
    }
    for (auto spec : {
             R"({})",
             R"({paths: ["a"]})",
             R"({types: [], paths: ["a"]})",
             R"({types: [{bsonTypes: ["int"]}]})",
             R"({types: [{path: "a"}]})",
             R"({types: [{path: "a", bsonTypes: ["int"], typo: true}]})",
             R"({types: [{path: "a", bsonTypes: ["int"]},
                        {path: "a", bsonTypes: ["string"]}]})",
         }) {
        auto stage = BSON("$_internalAssertDataAssumptions" << fromjson(spec));
        ASSERT_THROWS_CODE(DocumentSourceInternalAssertDataAssumptions::createFromBson(
                               stage.firstElement(), getExpCtx()),
                           DBException,
                           ErrorCodes::FailedToParse);
    }
    auto stage = fromjson(R"({$_internalAssertDataAssumptions: {
        types: [{path: "a", bsonTypes: ["notAType"]}]
    }})");
    ASSERT_THROWS_CODE(DocumentSourceInternalAssertDataAssumptions::createFromBson(
                           stage.firstElement(), getExpCtx()),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, AutoInsertedWhenKnobEnabled) {
    unittest::ServerParameterGuard knob("internalEnableDependencyGraphValidation", true);

    auto expCtx = getExpCtx();

    // Pipeline: {$set: {a: 1}} followed by {$match: {a: 1}}.
    // After $set, field 'a' is a scalar constant so the dependency graph should report
    // canPathBeArray("a") == false for $match. This causes a $_internalAssertDataAssumptions
    // stage to be inserted before $match.
    auto pipeline =
        pipeline_factory::makePipeline({fromjson("{$set: {a: 1}}"), fromjson("{$match: {a: 1}}")},
                                       expCtx,
                                       pipeline_factory::kOptionsMinimal);

    pipeline_optimization::optimizePipeline(*pipeline);

    // Check that at least one $_internalAssertDataAssumptions stage was inserted.
    bool foundValidationStage = false;
    for (const auto& source : pipeline->getSources()) {
        if (dynamic_cast<DocumentSourceInternalAssertDataAssumptions*>(source.get())) {
            foundValidationStage = true;
            break;
        }
    }
    ASSERT_TRUE(foundValidationStage);
}

TEST_F(DocumentSourceInternalAssertDataAssumptionsTest, NotInsertedWhenKnobDisabled) {
    unittest::ServerParameterGuard knob("internalEnableDependencyGraphValidation", false);

    auto expCtx = getExpCtx();

    auto pipeline =
        pipeline_factory::makePipeline({fromjson("{$set: {a: 1}}"), fromjson("{$match: {a: 1}}")},
                                       expCtx,
                                       pipeline_factory::kOptionsMinimal);

    pipeline_optimization::optimizePipeline(*pipeline);

    // With the knob disabled, no validation stages should be present.
    for (const auto& source : pipeline->getSources()) {
        ASSERT_FALSE(dynamic_cast<DocumentSourceInternalAssertDataAssumptions*>(source.get()));
    }
}

}  // namespace
}  // namespace mongo
