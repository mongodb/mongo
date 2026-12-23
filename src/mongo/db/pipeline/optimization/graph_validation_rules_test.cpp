// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/optimization/graph_validation_rules.h"

#include "mongo/bson/json.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/document_source_internal_assert_data_assumptions.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/query/compiler/metadata/path_arrayness.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace mongo {
namespace {

class GraphValidationRulesTest : public AggregationContextFixture {
protected:
    /**
     * Registers path-arrayness metadata for the test namespace that marks 'nonArrayField' as
     * definitely not an array (i.e. an indexed, non-multikey path). This causes the dependency
     * graph's canPathBeArray() to return false for that field when it is resolved against the base
     * collection, which is what triggers validation-stage insertion.
     */
    void markFieldNonArray(const std::string& nonArrayField) {
        auto pathArrayness = std::make_shared<PathArrayness>();
        pathArrayness->addPath(
            FieldPath(nonArrayField), MultikeyComponents{}, /*isFullRebuild=*/true);
        getExpCtx()->setPathArraynessForNss(getExpCtx()->getNamespaceString(),
                                            std::move(pathArrayness));
    }

    std::unique_ptr<Pipeline> makePipeline(std::vector<std::string> stages) {
        std::vector<BSONObj> bsonStages;
        for (auto&& stage : stages) {
            bsonStages.push_back(fromjson(stage));
        }
        return pipeline_factory::makePipeline(
            bsonStages, getExpCtx(), pipeline_factory::kOptionsMinimal);
    }

    static bool isValidationStage(const boost::intrusive_ptr<DocumentSource>& ds) {
        return dynamic_cast<DocumentSourceInternalAssertDataAssumptions*>(ds.get()) != nullptr;
    }
};

using GraphValidationRulesDeathTest = GraphValidationRulesTest;

// A leading stage that references a non-array path must not get a validation stage injected in
// front of it. Doing so would make the validation stage the pipeline front and defeat pushdown of
// the leading stage (e.g. $match, $sort, $geoNear) into the query executor.
TEST_F(GraphValidationRulesTest, DoesNotInsertValidationStageAtFrontOfPipeline) {
    markFieldNonArray("a");
    auto pipeline = makePipeline({"{$match: {a: {$gt: 5}}}"});

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    const auto& sources = pipeline->getSources();
    ASSERT_EQ(sources.size(), 1u);
    ASSERT_FALSE(isValidationStage(sources.front()));
}

// A non-leading stage that references a non-array path still gets a validation stage injected in
// front of it, since it is not eligible for query-executor pushdown.
TEST_F(GraphValidationRulesTest, InsertsValidationStageBeforeNonLeadingStage) {
    markFieldNonArray("a");
    auto pipeline = makePipeline({"{$match: {b: {$gt: 5}}}", "{$match: {a: {$gt: 5}}}"});

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    const auto& sources = pipeline->getSources();
    ASSERT_EQ(sources.size(), 3u);
    auto it = sources.begin();
    ASSERT_FALSE(isValidationStage(*it));    // Leading $match on 'b'.
    ASSERT_TRUE(isValidationStage(*++it));   // Injected before $match on 'a'.
    ASSERT_FALSE(isValidationStage(*++it));  // $match on 'a'.
}

TEST_F(GraphValidationRulesTest, InsertsInferredTypesAndMissing) {
    unittest::ServerParameterGuard flagGuard("featureFlagQueryTypeInference", true);
    auto pipeline = makePipeline({
        R"({$match: {a: {$type: "int", $not: {$type: "array"}},
                    b: {$type: "array"}, c: {$exists: false}}})",
        R"({$project: {_id: 0, a: 1, b: 1, c: 1}})",
    });

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    ASSERT_EQ(pipeline->getSources().size(), 3u);
    const auto& source = *std::next(pipeline->getSources().begin());
    ASSERT_TRUE(isValidationStage(source));
    ASSERT_BSONOBJ_EQ(source->serialize().getDocument().toBson(),
                      fromjson(R"({$_internalAssertDataAssumptions: {
                          types: [{path: "a", bsonTypes: ["int"]},
                                  {path: "c", bsonTypes: []}]
                      }})"));
}

TEST_F(GraphValidationRulesTest, MissingValuePassesInferredPresentTypeAssertion) {
    unittest::ServerParameterGuard flagGuard("featureFlagQueryTypeInference", true);
    auto pipeline = makePipeline({
        R"({$match: {a: {$type: "int", $not: {$type: "array"}}}})",
        R"({$project: {_id: 0, a: 1}})",
    });

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    ASSERT_EQ(pipeline->getSources().size(), 3u);
    const auto& source = *std::next(pipeline->getSources().begin());
    ASSERT_TRUE(isValidationStage(source));
    ASSERT_BSONOBJ_EQ(source->serialize().getDocument().toBson(),
                      fromjson(R"({$_internalAssertDataAssumptions: {
                          types: [{path: "a", bsonTypes: ["int"]}]
                      }})"));
    auto mock = exec::agg::MockStage::createForTest("{}", getExpCtx());
    auto stage = exec::agg::buildStageAndStitch(source, mock);
    ASSERT_TRUE(stage->getNext().isAdvanced());
    ASSERT_TRUE(stage->getNext().isEOF());
}

DEATH_TEST_F(GraphValidationRulesDeathTest,
             PresentValueFailsInferredMissingOnlyAssertion,
             "type validation failed") {
    unittest::ServerParameterGuard flagGuard("featureFlagQueryTypeInference", true);
    auto pipeline = makePipeline({
        R"({$match: {a: {$exists: false}}})",
        R"({$project: {_id: 0, a: 1}})",
    });

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    ASSERT_EQ(pipeline->getSources().size(), 3u);
    const auto& source = *std::next(pipeline->getSources().begin());
    ASSERT_TRUE(isValidationStage(source));
    ASSERT_BSONOBJ_EQ(source->serialize().getDocument().toBson(),
                      fromjson(R"({$_internalAssertDataAssumptions: {
                          types: [{path: "a", bsonTypes: []}]
                      }})"));
    auto mock = exec::agg::MockStage::createForTest("{a: 1}", getExpCtx());
    auto stage = exec::agg::buildStageAndStitch(source, mock);
    stage->getNext();
}

TEST_F(GraphValidationRulesTest, InsertsInferredUnionTypesButSkipsUnrestrictedPaths) {
    unittest::ServerParameterGuard flagGuard("featureFlagQueryTypeInference", true);
    auto pipeline = makePipeline({
        R"({$match: {a: {$type: ["int", "string"], $not: {$type: "array"}}}})",
        R"({$project: {_id: 0, a: 1, unknown: 1}})",
    });

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    ASSERT_EQ(pipeline->getSources().size(), 3u);
    const auto& source = *std::next(pipeline->getSources().begin());
    ASSERT_TRUE(isValidationStage(source));
    ASSERT_BSONOBJ_EQ(source->serialize().getDocument().toBson(),
                      fromjson(R"({$_internalAssertDataAssumptions: {
                          types: [{path: "a", bsonTypes: ["string", "int"]}]
                      }})"));
}

DEATH_TEST_F(GraphValidationRulesDeathTest,
             InferredTypeAssertionRejectsArrayWithoutRedundantPath,
             "type validation failed") {
    unittest::ServerParameterGuard flagGuard("featureFlagQueryTypeInference", true);
    auto pipeline = makePipeline({
        R"({$match: {a: {$type: "int", $not: {$type: "array"}}}})",
        R"({$project: {_id: 0, a: 1}})",
    });

    pipeline_optimization::insertArraynessValidationStages(*pipeline);
    ASSERT_EQ(pipeline->getSources().size(), 3u);
    const auto& source = *std::next(pipeline->getSources().begin());
    ASSERT_BSONOBJ_EQ(source->serialize().getDocument().toBson(),
                      fromjson(R"({$_internalAssertDataAssumptions: {
                          types: [{path: "a", bsonTypes: ["int"]}]
                      }})"));
    auto mock = exec::agg::MockStage::createForTest("{a: [1]}", getExpCtx());
    auto stage = exec::agg::buildStageAndStitch(source, mock);
    stage->getNext();
}

TEST_F(GraphValidationRulesTest, RetainsNonArrayOnlyAssertionAlongsideInferredTypes) {
    unittest::ServerParameterGuard flagGuard("featureFlagQueryTypeInference", true);
    markFieldNonArray("a");
    auto pipeline = makePipeline({
        R"({$match: {b: {$type: "int", $not: {$type: "array"}}}})",
        R"({$project: {_id: 0, a: 1, b: 1}})",
    });

    pipeline_optimization::insertArraynessValidationStages(*pipeline);
    ASSERT_EQ(pipeline->getSources().size(), 3u);
    const auto& source = *std::next(pipeline->getSources().begin());
    auto* validation = dynamic_cast<DocumentSourceInternalAssertDataAssumptions*>(source.get());
    ASSERT_TRUE(validation);
    const auto& assertions = validation->getPathTypes();
    ASSERT_EQ(assertions.size(), 2u);
    const auto& allowedTypes = assertions.at(FieldPath("a"));
    for (int typeCode = static_cast<int>(BSONType::minKey);
         typeCode <= static_cast<int>(BSONType::maxKey);
         ++typeCode) {
        if (isValidBSONType(typeCode) && typeCode != static_cast<int>(BSONType::eoo)) {
            ASSERT_EQ(allowedTypes.contains(static_cast<BSONType>(typeCode)),
                      typeCode != static_cast<int>(BSONType::array));
        }
    }
    ASSERT_EQ(assertions.at(FieldPath("b")), std::set<BSONType>{BSONType::numberInt});
}

TEST_F(GraphValidationRulesTest, PreservesArraynessValidationWithTypeInferenceDisabled) {
    unittest::ServerParameterGuard flagGuard("featureFlagQueryTypeInference", false);
    markFieldNonArray("a");
    auto pipeline = makePipeline({"{$match: {b: {$gt: 5}}}", "{$match: {a: {$gt: 5}}}"});

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    ASSERT_EQ(pipeline->getSources().size(), 3u);
    const auto& source = *std::next(pipeline->getSources().begin());
    ASSERT_TRUE(isValidationStage(source));
    auto* validation = dynamic_cast<DocumentSourceInternalAssertDataAssumptions*>(source.get());
    ASSERT_TRUE(validation);
    const auto& assertions = validation->getPathTypes();
    ASSERT_EQ(assertions.size(), 1u);
    const auto& allowedTypes = assertions.at(FieldPath("a"));
    ASSERT_FALSE(allowedTypes.contains(BSONType::array));
    ASSERT_TRUE(allowedTypes.contains(BSONType::numberInt));
}

// Validation stages are runtime-only and must not be inserted during explain.
TEST_F(GraphValidationRulesTest, DoesNotInsertValidationStageDuringExplain) {
    markFieldNonArray("a");
    getExpCtx()->setExplain(ExplainOptions::Verbosity::kQueryPlanner);
    auto pipeline = makePipeline({"{$match: {b: {$gt: 5}}}", "{$match: {a: {$gt: 5}}}"});

    pipeline_optimization::insertArraynessValidationStages(*pipeline);

    const auto& sources = pipeline->getSources();
    ASSERT_EQ(sources.size(), 2u);
    for (const auto& source : sources) {
        ASSERT_FALSE(isValidationStage(source));
    }
}

// removeArraynessValidationStages() undoes insertArraynessValidationStages().
TEST_F(GraphValidationRulesTest, RemoveUndoesInsert) {
    markFieldNonArray("a");
    auto pipeline = makePipeline({"{$match: {b: {$gt: 5}}}", "{$match: {a: {$gt: 5}}}"});

    pipeline_optimization::insertArraynessValidationStages(*pipeline);
    ASSERT_EQ(pipeline->getSources().size(), 3u);

    pipeline_optimization::removeArraynessValidationStages(*pipeline);

    const auto& sources = pipeline->getSources();
    ASSERT_EQ(sources.size(), 2u);
    for (const auto& source : sources) {
        ASSERT_FALSE(isValidationStage(source));
    }
}

}  // namespace
}  // namespace mongo
