// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/query/compiler/dependency_analysis/pipeline_dependency_graph.h"

#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/matcher/matcher.h"
#include "mongo/db/matcher/path.h"
#include "mongo/db/pipeline/aggregate_command_gen.h"
#include "mongo/db/pipeline/document_source_facet.h"
#include "mongo/db/pipeline/document_source_group.h"
#include "mongo/db/pipeline/document_source_lookup.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_single_document_transformation.h"
#include "mongo/db/pipeline/document_source_unwind.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/optimization/optimize.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/query/compiler/dependency_analysis/pipeline_dependency_graph_test_util.h"
#include "mongo/db/query/compiler/metadata/schema_type_info.h"
#include "mongo/db/query/compiler/type_system/matcher_typing.h"
#include "mongo/db/query/compiler/type_system/type.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/tenant_id.h"
#include "mongo/dbtests/dbtests.h"  // IWYU pragma: keep
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/tick_source_mock.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/str_split.h"
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

using namespace std::literals::string_view_literals;

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

using namespace std::literals::string_view_literals;
namespace mongo::pipeline::dependency_graph {
namespace {

using namespace pipeline::type_system;

using Stages = std::vector<const DocumentSource*>;

class PipelineDependencyGraphTest : public unittest::Test {
protected:
    void SetUp() override {
        expCtx = new ExpressionContextForTest();
        pathArrayness = std::make_shared<PathArrayness>();
        schemaTypeInfo = std::make_shared<SchemaTypeInfo>();
        metrics = std::make_shared<Metrics>();
    }

    void setPipeline(std::unique_ptr<Pipeline> p) {
        pipeline = std::move(p);
        const auto& nss = expCtx->getNamespaceString();
        expCtx->setPathArraynessForNss(nss, pathArrayness);
        expCtx->setSchemaTypeInfoForNss(nss, schemaTypeInfo);
        stages.assign(pipeline->getSources().begin(), pipeline->getSources().end());
        graph = std::make_unique<DependencyGraph>(
            pipeline->getSources(), nss, CollectionMetadataAccessor{*expCtx}, metrics);
    }

    void setPipeline(const std::string& array) {
        setPipeline(parsePipeline(array));
    }

    void setOptimizedPipeline(const std::string& array) {
        auto p = parsePipeline(array);
        pipeline_optimization::optimizePipeline(*p);
        setPipeline(std::move(p));
    }

    void setSchemaType(Type type) {
        schemaTypeInfo = std::make_shared<SchemaTypeInfo>(type);
    }

    void setSchemaTypeFromMatch(std::string expr) {
        auto match = MatchExpressionParser::parse(fromjson(expr),
                                                  expCtx,
                                                  ExtensionsCallbackNoop(),
                                                  MatchExpressionParser::kAllowAllSpecialFeatures);
        auto type = narrowType(Type::anyObject(), match.getValue().get(), true);
        setSchemaType(type);
    }

    static auto suppressTypeAndArraynessConsistencyVerification() {
        return ScopeGuard(
            [previous =
                 DependencyGraph::debugVerifyTypeAndArraynessConsistency_forTest.swap(false)] {
                DependencyGraph::debugVerifyTypeAndArraynessConsistency_forTest.store(previous);
            });
    }

    /**
     * Asserts that 'graph->getDeadFields()' produces the given (stage, path) pairs.
     */
    void assertDeadFieldsEq(std::vector<std::pair<const DocumentSource*, std::string>> expected) {
        auto dead = graph->getDeadFields();
        std::vector<std::pair<const DocumentSource*, std::string>> actual;
        actual.reserve(dead.size());
        for (const auto& df : dead) {
            actual.emplace_back(df.stage.get(), df.path.fullPath());
        }
        std::sort(actual.begin(), actual.end());
        std::sort(expected.begin(), expected.end());
        ASSERT_EQ(actual, expected);
    }

    /**
     * Runs the given assertions after rebuilding the graph from every stage.
     *
     * NOTE: We cannot directly compare equality of dependency graphs due to non-deterministic
     * iteration of fields, which leads to unstable FieldIDs. Instead, we verify specific properties
     * that should hold regardless of the field order.
     */
    template <typename F>
    void runTest(F&& func) {
        recomputeAndAssert(*graph, *pipeline, std::forward<F>(func));
    }

    unittest::ServerParameterGuard typeInferenceFlagGuard{"featureFlagQueryTypeInference", true};
    boost::intrusive_ptr<ExpressionContextForTest> expCtx;
    std::unique_ptr<Pipeline> pipeline;
    std::shared_ptr<PathArrayness> pathArrayness;
    std::shared_ptr<SchemaTypeInfo> schemaTypeInfo;
    std::shared_ptr<Metrics> metrics;
    std::vector<boost::intrusive_ptr<DocumentSource>> stages;
    std::unique_ptr<DependencyGraph> graph;

private:
    BSONObj pipelineFromJsonArray(const std::string& array) const {
        return fromjson("{pipeline: " + array + "}");
    }
    std::unique_ptr<Pipeline> parsePipeline(const std::string& inputPipeJson) const {
        const BSONObj inputBson = pipelineFromJsonArray(inputPipeJson);

        ASSERT_EQUALS(inputBson["pipeline"].type(), BSONType::array);
        std::vector<BSONObj> rawPipeline;
        for (auto&& stageElem : inputBson["pipeline"].Array()) {
            ASSERT_EQUALS(stageElem.type(), BSONType::object);
            rawPipeline.push_back(stageElem.embeddedObject());
        }

        const std::string_view kDBName = "test";
        const NamespaceString kTestNss =
            NamespaceString::createNamespaceString_forTest(kDBName, "collection");

        auto additionalNs = std::vector<NamespaceString>(
            {NamespaceString::createNamespaceString_forTest("test.coll_b"sv),
             NamespaceString::createNamespaceString_forTest("test.coll_c"sv),
             NamespaceString::createNamespaceString_forTest("test2.coll_d"sv)});

        ResolvedNamespaceMap resolvedNs;
        resolvedNs.insert_or_assign(kTestNss, {kTestNss, std::vector<BSONObj>{}});
        for (auto&& ns : additionalNs) {
            resolvedNs.insert_or_assign(ns, {ns, std::vector<BSONObj>{}});
        }

        AggregateCommandRequest request(kTestNss, rawPipeline);
        expCtx->setResolvedNamespaces(resolvedNs);

        return pipeline_factory::makePipeline(
            request.getPipeline(), expCtx, pipeline_factory::kOptionsMinimal);
    }
};

TEST_F(PipelineDependencyGraphTest, ComputedFieldIsLogged) {
    unittest::MinimumLoggedSeverityGuard severityGuard{logv2::LogComponent::kQuery,
                                                       logv2::LogSeverity::Debug(5)};
    unittest::LogCaptureGuard logs;
    setPipeline(R"([
        {$set: {a: {$add: ['$x', 1]}, b: 1, c: '$x'}},
        {$unset: 'd'},
        {$project: {e: {$toLower: '$y'}}}
    ])");
    logs.stop();
    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13985904)), 2);
    ASSERT_EQ(
        logs.countBSONContainingSubset(BSON("id" << 13985904 << "attr"
                                                 << BSON("path" << "a" << "stage" << BSONUndefined
                                                                << "expression" << BSONUndefined))),
        1);
    ASSERT_EQ(
        logs.countBSONContainingSubset(BSON("id" << 13985904 << "attr" << BSON("path" << "e"))), 1);
}

TEST_F(PipelineDependencyGraphTest, SubPipelineLookupHasSubGraph) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [
            {$match: {b_ssn: 1}},
            {$set: {extra: 1}}
        ]
    }}])");

    runTest([&] {
        // $lookup should have a sub-pipeline graph.
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineNullForRegularStage) {
    setPipeline("[{$set: { a: 'foo' }}, {$match: { a: 'foo' }}]");
    runTest([&] {
        // Regular stages should not have sub-pipeline graphs.
        ASSERT_EQUALS(graph->getSubpipelineGraph(stages[0].get()), nullptr);
        ASSERT_EQUALS(graph->getSubpipelineGraph(stages[1].get()), nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineGetDeclaringStageDelegatesToSubGraph) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [{$set: {b_ssn: 2}}]
    }}])");

    runTest([&] {
        // 'docs' itself is declared by the $lookup stage.
        ASSERT_EQUALS(
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs").srcStages,
            stages);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "docs"), stages[0]);

        // 'docs.b_ssn' should resolve across the $lookup into the sub-pipeline's $set stage.
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        auto result =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.b_ssn");

        // The declaring stage should come from the sub-pipeline (the $set).
        auto subDeclaringStage = subGraph->getPrevModifyingStage(nullptr, "b_ssn");
        ASSERT_EQUALS(result.srcStages.back(), subDeclaringStage);
        ASSERT_TRUE(result.fromSubpipeline);
    });
}

TEST_F(PipelineDependencyGraphTest,
       SubPipelineWithDottedAsPathGetDeclaringStageDelegatesToSubGraph) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs.x",
        let: {},
        pipeline: [{$set: {b_ssn: 2}}]
    }}])");

    runTest([&] {
        // 'docs.x' itself is declared by the $lookup stage.
        ASSERT_EQUALS(
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.x").srcStages,
            stages);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "docs.x"), stages[0]);

        // 'docs.x.b_ssn' should resolve across the $lookup into the sub-pipeline's $set stage.
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        auto result =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.x.b_ssn");

        // The declaring stage should come from the sub-pipeline (the $set).
        auto subDeclaringStage = subGraph->getPrevModifyingStage(nullptr, "b_ssn");
        ASSERT_EQUALS(result.srcStages.back(), subDeclaringStage);
        ASSERT_TRUE(result.fromSubpipeline);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineGetDeclaringStageUnknownSubField) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [{$set: {b_ssn: 2}}]
    }}])");

    runTest([&] {
        // 'docs.unknown' - the sub-pipeline's $set does not define 'unknown',
        // so getPrevModifyingStage() should return nullptr (comes from the sub-pipeline's input).
        auto result =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.unknown");
        ASSERT_EQUALS(result.srcStages.back(), nullptr);
        ASSERT_TRUE(result.fromSubpipeline);
    });
}

TEST_F(PipelineDependencyGraphTest, NestedSubPipelineGetDeclaringStageSubField) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [{$lookup: {
            from: "coll_c",
            localField: "b_foo",
            foreignField: "c_foo",
            as: "rocks",
            let: {},
            pipeline: [{$set: {c_ssn: 2}}]
        }}]
    }}])");

    runTest([&] {
        // 'docs.rocks.unknown' - the inner sub-pipeline's $set does not define 'unknown',
        // so getPrevModifyingStage should return nullptr (comes from the sub-pipeline's input).
        auto unknownResult = graph->getPrevModifyingStageIncludingSubpipelines_forTest(
            nullptr, "docs.rocks.unknown");
        ASSERT_EQUALS(unknownResult.srcStages.back(), nullptr);
        ASSERT_TRUE(unknownResult.fromSubpipeline);

        // 'docs.rocks.c_ssn' is declared by the innermost $set stage.
        auto knownResult =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.rocks.c_ssn");
        // get the stage generating 'c_ssn' (subpipeline of the subpipeline)
        auto innerSetStage = stages[0]->getSubPipeline()->front()->getSubPipeline()->front();
        ASSERT_EQUALS(knownResult.srcStages.back(), innerSetStage);
        ASSERT_TRUE(knownResult.fromSubpipeline);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineGetDeclaringStageWithInclusionProjection) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [{$project: {b_ssn: 1}}]
    }}])");

    runTest([&] {
        auto resultSubPipelines =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.b_ssn");
        ASSERT_EQUALS(resultSubPipelines.srcStages.back(), nullptr);
        ASSERT_TRUE(resultSubPipelines.fromSubpipeline);

        auto resultMainPipeline = graph->getPrevModifyingStage(nullptr, "docs.b_ssn");
        ASSERT_EQUALS(resultMainPipeline, stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineCanPathBeArrayDelegatesToSubGraph) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 42}}]
        }},
        {$unwind: "$docs"}
    ])");

    runTest([&] {
        // 'docs.b_ssn' is set to a constant integer, which cannot be an array.
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        ASSERT_FALSE(subGraph->canPathBeArray(nullptr, "b_ssn"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs.b_ssn"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineLookupDottedPathDelegation) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [
            {$set: {a: {b: 42}}}
        ]
    }},
    {$match: {"docs.a": 1}}])");

    runTest([&] {
        auto* matchStage = stages[1].get();
        // 'docs.a' should resolve through the $lookup into the subpipeline's $set.
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        auto subDeclStage = subGraph->getPrevModifyingStage(nullptr, "a");
        auto result =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(matchStage, "docs.a");
        ASSERT_EQUALS(result.srcStages.back(), subDeclStage);
        ASSERT_TRUE(result.fromSubpipeline);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineLookupInclusionProjection) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [{$project: {b_ssn: 1}}]
    }}])");

    runTest([&] {
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);

        ASSERT_EQUALS(graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs")
                          .srcStages.back(),
                      stages[0]);

        // 'docs.b_ssn' crosses into the sub-pipeline. The inclusion projection preserves
        // b_ssn from the sub-pipeline's input, so it originates from the base collection.
        auto result =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.b_ssn");
        ASSERT_EQUALS(result.srcStages.back(), nullptr);
        ASSERT_TRUE(result.fromSubpipeline);

        // 'docs.other' is excluded by the inclusion projection, so it's declared by the $project
        // (deleted).
        auto otherResult =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "docs.other");
        ASSERT_NOT_EQUALS(otherResult.srcStages.back(), nullptr);
        ASSERT_TRUE(otherResult.fromSubpipeline);

        // Within the sub-pipeline, b_ssn comes from the base collection (unknown arrayness).
        ASSERT_TRUE(subGraph->canPathBeArray(nullptr, "b_ssn"));
    });
}

TEST_F(PipelineDependencyGraphTest, AddFieldsUnionWithMatchDependencies) {
    // Pipeline:
    //   [0] $addFields: { s: "A" }
    //   [1] $unionWith: { coll: "coll_c", pipeline: [{ $addFields: { s: "B" } }] }
    //   [2] $match: { s: "A" }
    setPipeline(R"([
        {$addFields: {s: "A"}},
        {$unionWith: {
            coll: "coll_c",
            pipeline: [{$addFields: {s: "B"}}]
        }},
        {$match: {s: "A"}}
    ])");

    runTest([&] {
        // $unionWith should have a sub-pipeline with exactly one stage.
        auto* subGraph = graph->getSubpipelineGraph(stages[1].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);

        // $addFields and $match should not have sub-pipelines.
        ASSERT_EQUALS(graph->getSubpipelineGraph(stages[0].get()), nullptr);
        ASSERT_EQUALS(graph->getSubpipelineGraph(stages[2].get()), nullptr);

        // From $match (stages[2]), 's' is attributed to $unionWith (stages[1]) since
        // $unionWith replaces all paths with an exhaustive scope.
        ASSERT_EQUALS(
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(stages[2].get(), "s")
                .srcStages.back(),
            stages[1]);

        // Within the sub-pipeline, 's' is declared by the sub-pipeline's $addFields.
        auto subDeclStage =
            subGraph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "s")
                .srcStages.back();
        ASSERT_NOT_EQUALS(subDeclStage, nullptr);

        // After $unionWith, 's' could come from either branch so canPathBeArray is true.
        ASSERT_TRUE(graph->canPathBeArray(stages[2].get(), "s"));

        // Within the sub-pipeline, 's' is set to constant string "B", so it cannot be an array.
        ASSERT_FALSE(subGraph->canPathBeArray(nullptr, "s"));
    });
}

TEST_F(PipelineDependencyGraphTest, AddFieldsUnionWithMatchDependenciesWithAddingArrayValue) {
    // Pipeline:
    //   [0] $addFields: { s: ["A", "B"] }
    //   [1] $unionWith: { coll: "coll_c", pipeline: [{ $addFields: { s: "B" } }] }
    //   [2] $match: { s: "A" }
    setPipeline(R"([
        {$addFields: {s: ["A", "B"]}},
        {$unionWith: {
            coll: "coll_c",
            pipeline: [{$addFields: {s: "B"}}]
        }},
        {$match: {s: "A"}}
    ])");

    runTest([&] {
        // After $unionWith, 's' could come from either branch so canPathBeArray is true.
        ASSERT_TRUE(graph->canPathBeArray(stages[2].get(), "s"));
    });
}

TEST_F(PipelineDependencyGraphTest, LookupWithoutAbsorbedUnwindAsFieldIsArray) {
    // Without an absorbed $unwind, the 'as' field is an array of lookup results.
    setPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: []
        }}
    ])");

    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "docs")); });
}

TEST_F(PipelineDependencyGraphTest, LookupWithAbsorbedUnwindAsFieldIsNotArray) {
    // After $lookup+$unwind, the 'as' field holds a single document per output row, not an array.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: []
        }},
        {$unwind: "$docs"}
    ])");

    runTest([&] { ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs")); });
}

TEST_F(PipelineDependencyGraphTest, LookupWithAbsorbedUnwindArrayIndexIsNotArray) {
    // The includeArrayIndex field is a numeric position, never an array.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: []
        }},
        {$unwind: {path: "$docs", includeArrayIndex: "docsIdx"}}
    ])");

    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docsIdx"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayUnwindArrayIndexIsNotSubpipeline) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 2}}]
        }},
        {$unwind: {path: "$docs", includeArrayIndex: "docsIdx"}}
    ])");

    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "docsIdx.b_ssn"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs.b_ssn"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayUnwindIndexOverwritesAsIsNotSubpipeline) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 2}}]
        }},
        {$unwind: {path: "$docs", includeArrayIndex: "docs"}}
    ])");

    runTest([&] {
        // The sub-pipeline constant is not an array, so a subpipeline lookup would give false.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "docs.b_ssn"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayUnwindIndexNestedUnderAsIsNotSubpipeline) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 2}}]
        }},
        {$unwind: {path: "$docs", includeArrayIndex: "docs.idx"}}
    ])");

    // includeArrayIndex overlapping with the unwind path is not handled.
    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "docs.b_ssn")); });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineCanPathBeArrayUnknownSubField) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 2}}]
        }},
        {$unwind: "$docs"}
    ])");

    runTest([&] {
        // 'docs.unknown' comes from the sub-pipeline's input collection, arrayness is unknown.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "docs.unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanRenamedSubPipelinePathBeArray) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 42}}]
        }},
        {$unwind: "$docs"},
        {$set: {x: "$docs.b_ssn"}}
    ])");

    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "docs.b_ssn"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanIncludedSubPipelinePathBeArray) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 42}}]
        }},
        {$unwind: "$docs"},
        {$project: {"docs.b_ssn": 1}}
    ])");

    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "docs.b_ssn"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs.b_ssn"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineGetDeclaringStageThenMatch) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [{$set: {b_ssn: 2}}]
    }},
    {$match: {"docs.b_ssn": 1}}])");

    runTest([&] {
        auto* last = stages.back().get();
        // 'docs.b_ssn' visible from the $match stage should still resolve into the sub-pipeline.
        auto result = graph->getPrevModifyingStageIncludingSubpipelines_forTest(last, "docs.b_ssn");
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        auto subDeclaringStage = subGraph->getPrevModifyingStage(nullptr, "b_ssn");
        ASSERT_EQUALS(result.srcStages.back(), subDeclaringStage);
        ASSERT_TRUE(result.fromSubpipeline);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnwindArrayIndexNotFromSubpipeline) {
    setOptimizedPipeline(
        "[{$lookup: {from: 'coll_b', localField: 'x', foreignField: 'y', as: 'e', "
        "            pipeline: [{$set: {b_ssn: 2}}]}}, "
        " {$unwind: {path: '$e', includeArrayIndex: 'idx'}}]");
    runTest([&] {
        auto idxResult =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "idx.b_ssn");
        ASSERT_FALSE(idxResult.fromSubpipeline);

        auto embeddedResult =
            graph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "e.b_ssn");
        ASSERT_TRUE(embeddedResult.fromSubpipeline);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithHasSubGraph) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}, {$set: {y: 2}}]
    }}])");

    runTest([&] {
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithNullForRegularStage) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}]
    }},
    {$match: {x: 1}}])");

    runTest([&] {
        // $unionWith has a sub-pipeline graph.
        ASSERT_NOT_EQUALS(graph->getSubpipelineGraph(stages[0].get()), nullptr);
        // $match does not.
        ASSERT_EQUALS(graph->getSubpipelineGraph(stages[1].get()), nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithDeclaringStage) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}]
    }},
    {$match: {x: 1}}])");

    runTest([&] {
        auto* matchStage = stages[1].get();
        // After $unionWith, any field is attributed to the $unionWith stage since it
        // replaces all paths (kAllPaths).
        auto declStage = graph->getPrevModifyingStageIncludingSubpipelines_forTest(matchStage, "x")
                             .srcStages.back();
        ASSERT_EQUALS(declStage, stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithDeclaringStageUnknownField) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}]
    }},
    {$match: {y: 1}}])");

    runTest([&] {
        auto* matchStage = stages[1].get();
        // Even fields NOT in the sub-pipeline are attributed to $unionWith since
        // it creates an exhaustive scope.
        auto declStage = graph->getPrevModifyingStageIncludingSubpipelines_forTest(matchStage, "y")
                             .srcStages.back();
        ASSERT_EQUALS(declStage, stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineLookupEmptyPipeline) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs"
    }}])");

    runTest([&] {
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineMultipleStagesWithSubPipelines) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [{$set: {extra: 1}}]
    }},
    {$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}]
    }},
    {$match: {x: 1}}])");

    runTest([&] {
        // Both $lookup and $unionWith should have subpipeline graphs.
        auto* lookupSubGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(lookupSubGraph, nullptr);

        auto* unionSubGraph = graph->getSubpipelineGraph(stages[1].get());
        ASSERT_NOT_EQUALS(unionSubGraph, nullptr);

        // $match should not have a subpipeline graph.
        ASSERT_EQUALS(graph->getSubpipelineGraph(stages[2].get()), nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineNestedLookup) {
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "b_foo",
        as: "docs",
        let: {},
        pipeline: [
            {$set: {extra: 1}},
            {$lookup: {
                from: "coll_c",
                localField: "bar",
                foreignField: "c_bar",
                as: "inner_docs",
                let: {},
                pipeline: [{$set: {deep: 99}}]
            }}
        ]
    }}])");

    runTest([&] {
        // Outer $lookup has a subpipeline graph.
        auto* outerSubGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(outerSubGraph, nullptr);

        // The inner $lookup (second stage of outer subpipeline) should also have
        // its own subpipeline graph via the outer subgraph.
        auto* outerSubStages = pipeline->getSources().front()->getSubPipeline();
        auto innerLookupIt = outerSubStages->begin();
        std::advance(innerLookupIt, 1);  // second stage = inner $lookup
        auto* innerSubGraph = outerSubGraph->getSubpipelineGraph(innerLookupIt->get());
        ASSERT_NOT_EQUALS(innerSubGraph, nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithCanPathBeArray) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 42}}]
    }},
    {$match: {x: 1}}])");

    runTest([&] {
        auto* matchStage = stages[1].get();
        // After $unionWith (exhaustive scope), canPathBeArray is conservatively true
        // because documents can come from either stream.
        ASSERT_TRUE(graph->canPathBeArray(matchStage, "x"));
        ASSERT_TRUE(graph->canPathBeArray(matchStage, "y"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithCanPathBeArrayBothNonArray) {
    setPipeline(R"([
        {$set: {x: 42}},
        {$unionWith: {
            coll: "coll_c",
            pipeline: [{$set: {x: 99}}]
        }},
        {$match: {x: 1}}
    ])");

    runTest([&] {
        auto* matchStage = stages[2].get();
        // Even though 'x' is a non-array constant in both the main pipeline ($set: {x: 42})
        // and the sub-pipeline ($set: {x: 99}), after $unionWith the field is conservatively
        // considered to potentially be an array because $unionWith creates an exhaustive scope.
        ASSERT_TRUE(graph->canPathBeArray(matchStage, "x"));

        // Within the sub-pipeline, x=99 (constant int), so canPathBeArray is false.
        auto* subGraph = graph->getSubpipelineGraph(stages[1].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        ASSERT_FALSE(subGraph->canPathBeArray(nullptr, "x"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithSubGraphDeclaringStage) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}]
    }},
    {$match: {x: 1}}])");

    runTest([&] {
        // Although getPrevModifyingStage() for the main pipeline returns $unionWith,
        // we can independently query the sub-pipeline graph.
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);

        auto subDeclStage =
            subGraph->getPrevModifyingStageIncludingSubpipelines_forTest(nullptr, "x")
                .srcStages.back();
        ASSERT_NOT_EQUALS(subDeclStage, nullptr);
        // The sub-pipeline's $set declares "x".
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithSubGraphCanPathBeArray) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 42}}]
    }},
    {$match: {x: 1}}])");

    runTest([&] {
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);

        // Within the sub-pipeline, x=42 (constant int), so canPathBeArray is false.
        ASSERT_FALSE(subGraph->canPathBeArray(nullptr, "x"));
        // Unknown fields in the sub-pipeline: conservative true.
        ASSERT_TRUE(subGraph->canPathBeArray(nullptr, "unknown_field"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithThenSet) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}]
    }},
    {$set: {x: 99}},
    {$match: {x: 1}}])");

    runTest([&] {
        auto* matchStage = stages[2].get();
        // $set after $unionWith overrides: field "x" is now declared by the $set.
        auto declStage = graph->getPrevModifyingStageIncludingSubpipelines_forTest(matchStage, "x")
                             .srcStages.back();
        ASSERT_EQUALS(declStage, stages[1]);

        // "y" not set by the outer $set, still attributed to $unionWith.
        auto declY = graph->getPrevModifyingStageIncludingSubpipelines_forTest(matchStage, "y")
                         .srcStages.back();
        ASSERT_EQUALS(declY, stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUnionWithThenSetCanPathBeArray) {
    setPipeline(R"([{$unionWith: {
        coll: "coll_c",
        pipeline: [{$set: {x: 1}}]
    }},
    {$set: {x: 42}},
    {$match: {x: 1}}])");

    runTest([&] {
        auto* matchStage = stages[2].get();
        // $set {x: 42} after $unionWith: x is a constant int, not an array.
        ASSERT_FALSE(graph->canPathBeArray(matchStage, "x"));
        // "y" still comes from the exhaustive scope, so conservatively true.
        ASSERT_TRUE(graph->canPathBeArray(matchStage, "y"));
    });
}

TEST_F(PipelineDependencyGraphTest,
       SubPipelineUnionWithExhaustiveScopesBothBranchesExcludeFieldCanPathBeArray) {
    // Both branches have inclusion projections that keep only 'x' — 'y' is truly absent
    // from the outer pipeline and from the $unionWith sub-pipeline.  Despite this, the
    // graph cannot reason across both branches of a $unionWith, so after the union it
    // still conservatively reports canPathBeArray(y) = true.
    setPipeline(R"([
        {$project: {x: 1, _id: 0}},
        {$unionWith: {
            coll: "coll_c",
            pipeline: [{$project: {x: 1, _id: 0}}]
        }},
        {$match: {y: 1}}
    ])");

    runTest([&] {
        pathArrayness->addPath("y", {}, true);
        // Before $unionWith: the outer $project {x: 1} makes 'y' truly absent.
        auto unionWith = stages[1].get();
        ASSERT_FALSE(graph->canPathBeArray(unionWith, "y"));

        // Inside the sub-pipeline: same $project also makes 'y' truly absent.
        auto* subGraph = graph->getSubpipelineGraph(unionWith);
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        ASSERT_FALSE(subGraph->canPathBeArray(nullptr, "y"));

        // After $unionWith: the graph cannot cross-reference both branches, so 'y'
        // is conservatively assumed to be potentially present and array-typed.
        auto match = stages[2].get();
        ASSERT_TRUE(graph->canPathBeArray(match, "y"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUsesSecondaryCollPathArrayness) {
    // The sub-pipeline DependencyGraph should query the PathArrayness of the subpipeline.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {b_foo: 1}}]
        }},
        {$unwind: "$docs"}
    ])");

    // Get the sub-pipeline's ExpressionContext (the $lookup's _fromExpCtx). The sub-pipeline
    // has one stage ($match) whose ExpCtx is the from-collection context.
    auto* subPipeline = stages[0]->getSubPipeline();
    ASSERT_NOT_EQUALS(subPipeline, nullptr);
    ASSERT_FALSE(subPipeline->empty());

    // Set up a PathArrayness for coll_b that marks 'b_non_array' as provably not an array.
    auto secondaryPathArrayness = std::make_shared<PathArrayness>();
    secondaryPathArrayness->addPath(
        FieldPath("b_non_array"), /*multikeyPath=*/{}, /*isFullRebuild=*/true);

    // Inject the main ExpCtx using the sub-pipeline NSS as the key.
    auto subExpCtx = subPipeline->front()->getExpCtx();
    pipeline->getContext()->setPathArraynessForNss(subExpCtx->getNamespaceString(),
                                                   secondaryPathArrayness);

    runTest([&] {
        // This is refering to 'b_non_array' originating from the base collection.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "b_non_array"));

        // This refers to the 'docs.b_non_array' originating from the secondary collection which
        // cannot be an array.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs.b_non_array"));

        // An unindexed field not in the PathArrayness trie is conservatively true.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "b_unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubPipelineEmptyCanPathBeArray) {
    // $lookup with a truly empty sub-pipeline. Inject PathArrayness for the secondary
    // collection to verify it propagates even when there are no sub-pipeline stages.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            localField: "foo",
            foreignField: "b_foo",
            as: "docs"
        }},
        {$unwind: "$docs"}
    ])");

    // Set up a PathArrayness for coll_b that marks 'b_non_array' as provably not an array.
    auto secondaryPathArrayness = std::make_shared<PathArrayness>();
    secondaryPathArrayness->addPath(
        FieldPath("b_non_array"), /*multikeyPath=*/{}, /*isFullRebuild=*/true);

    // Use getSubpipelineExpCtx() to obtain the from-collection's ExpCtx
    // even though the sub-pipeline is empty.
    auto subExpCtx = stages[0]->getSubpipelineExpCtx();
    ASSERT_NOT_EQUALS(subExpCtx, nullptr);
    // Inject the main ExpCtx using the sub-pipeline NSS as the key.
    pipeline->getContext()->setPathArraynessForNss(subExpCtx->getNamespaceString(),
                                                   secondaryPathArrayness);

    runTest([&] {
        // The sub-pipeline graph should exist even though the pipeline is empty.
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);

        // 'docs.b_non_array' crosses into the empty sub-pipeline and resolves via
        // coll_b's PathArrayness — provably not an array.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs.b_non_array"));

        // An unindexed field in coll_b is conservatively true.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "docs.b_unknown"));

        // Base-collection field is unrelated to the sub-pipeline — conservatively true.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "base_field"));
    });
}

TEST_F(PipelineDependencyGraphTest, SimpleCase) {
    setPipeline(
        "[{$set: { a: 'foo' }},"
        "{$match: { a: 'foo' }}]");

    runTest([&] { ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[0]); });
}

TEST_F(PipelineDependencyGraphTest, Shadowing) {
    setPipeline(
        "[{$set: { a: 'foo' }},"
        "{$set: { b: 'bar' }},"
        "{$set: { a: 'baz' }},"
        "{$match: { a: 'baz' }}]");

    runTest([&] { ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[2]); });
}

TEST_F(PipelineDependencyGraphTest, Shadowing2) {
    setPipeline(
        "[{$set: { a: 'foo' }},"
        "{$set: { b: 'bar' }},"
        "{$match: { a: 'baz' }},"
        "{$set: { a: 'baz' }}]");

    runTest([&] {
        // Expected stage is the first one since $match comes before the last $set
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages[2].get(), "a"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, UnknownField) {
    setPipeline("[{$match: { a: 'baz' }}]");

    runTest([&] {
        // Return nullptr to indicate it comes from document.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, UnknownComplex) {
    setPipeline("[{$match: { 'a.b': 'baz' }}]");

    runTest([&] {
        // Return nullptr to indicate it comes from document.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, UnknownComplexPrefix) {
    setPipeline("[{$set: { 'a.b': 'baz' }}]");

    runTest([&] {
        // Return stages[0] to indicate it was modified by setting the prefix.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.c"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, UnknownFieldAfterExhaustive) {
    setPipeline(
        "[{$replaceRoot: { newRoot: {} }},"
        "{$set: { b: 'bar' }},"
        "{$match: { a: 'baz' }}]");

    runTest([&] {
        // Return stage[0] to indicate it would be modified by $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, UnknownComplexAfterExhaustive) {
    setPipeline(
        "[{$replaceRoot: { newRoot: {} }},"
        "{$set: { b: 'bar' }},"
        "{$match: { 'a.b': 'baz' }}]");

    runTest([&] {
        // Return stage[0] to indicate it would be modified by $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, MatchMultiple) {
    setPipeline(
        "[{$set: { a: 'foo' }},"
        "{$set: { b: 'bar' }},"
        "{$match: { a: 'foo', b: 'bar' }}]");

    runTest([&] {
        // For field 'a', expect first stage.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[0]);
        // For field 'b', expect second stage.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "b"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, MatchMultipleWithShadowing) {
    setPipeline(
        "[{$set: { a: 'foo', b: 'bar' }},"
        "{$set: { a: 'foo2' }},"
        "{$set: { b: 'bar2' }},"
        "{$match: { a: 'foo', b: 'bar' }}]");

    runTest([&] {
        // For field 'a', expect stage 2 (the shadowing stage)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[1]);
        // For field 'b', expect stage 3
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "b"), stages[2]);
    });
}

TEST_F(PipelineDependencyGraphTest, MatchMultipleWithPartialShadowing) {
    setPipeline(
        "[{$set: { a: 'foo', b: 'bar' }},"
        "{$set: { b: 'foo2' }},"
        "{$match: { a: 'foo', b: 'foo2' }}]");

    runTest([&] {
        // For field 'a', expect stage 1 (no shadowing for 'a')
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[0]);

        // For field 'b', expect stage 2 (shadowing stage)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "b"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, FalseDependency) {
    setPipeline(
        "[{$set: { a: 'foo' }},"
        "{$set: { b: 'bar' }},"
        "{$set: { a: '$$REMOVE' }},"
        "{$match: { a: 'foo', b: 'bar' }}]");

    runTest([&] {
        // For field 'a', expect stage 3 (the $$REMOVE stage)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[2]);
    });
}

TEST_F(PipelineDependencyGraphTest, FalseDependencyFromInclusionProjection) {
    setPipeline(
        "[{$set: { a: 'foo' }},"
        "{$set: { b: 'bar' }},"
        "{$set: { c: 'baz' }},"
        "{$project: { b: 1, c: 1 }},"
        "{$match: { a: 'foo', b: 'bar' }}]");

    runTest([&] {
        // For field 'a', expect stage 4 (the $project that excludes 'a')
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[3]);
    });
}

TEST_F(PipelineDependencyGraphTest, FalseDependencyFromInclusionProjectionWithUndefinedField) {
    setPipeline(
        "[{$set: { b: 'bar' }},"
        "{$set: { c: 'baz' }},"
        "{$project: { b: 1, c: 1 }},"
        "{$match: { a: 'foo', b: 'bar' }}]");

    runTest([&] {
        // For field 'a', expect stage 3 (the $project)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[2]);
    });
}

TEST_F(PipelineDependencyGraphTest, ComplexPathShadowing) {
    setPipeline(
        "[{$set: { d: 1 }},"
        "{$set: { 'd.b.c': 1 }},"
        "{$set: { 'd.b': 1, 'd.a': 1 }}]");

    runTest([&] {
        // Lookup from the end of the pipeline.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "d.b.c"), stages.back());
    });
}

TEST_F(PipelineDependencyGraphTest, ComplexPathInclusionProjection) {
    setPipeline(
        "[{$set: { 'a.b.c': 1 }},"
        "{$project: { 'a.b': 1 }},"
        "{$set: { 'c': 1 }}]");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b.c"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, ComplexPathInclusionProjectionNonExistent) {
    setPipeline(
        "[{$set: { 'a.b.c': 1 }},"
        "{$project: { 'a.b.d': 1 }},"
        "{$set: { 'c': 1 }}]");

    runTest([&] {
        // The inclusion modified a (filtered its subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a"), stages[1]);
        // The inclusion modified a.b (filtered its subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b"), stages[1]);
        // Excluded by the inclusion.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b.c"), stages[1]);
        // Preserved from the base doc, never defined by any stage.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b.d"), nullptr);
        // Excluded by the inclusion.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b.c.e"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, ComplexPathInclusionProjectionModifiedPath) {
    setPipeline(
        "[{$set: { 'a.b.c': 1 }},"
        "{$project: { 'a.b.c.d': 1 }},"
        "{$set: { 'c': 1 }}]");

    runTest([&] {
        // The inclusion modified a (filtered its subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a"), stages[1]);
        // The inclusion modified a.b (filtered its subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b"), stages[1]);
        // The inclusion modified a.b.c (filtered its subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b.c"), stages[1]);
        // TODO(SERVER-129134): This is technically kept by the inclusion (prefix "a.b.c" was
        // defined by the $set), so the declaring field should be $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b.c.d"), stages[1]);
        // Excluded by the inclusion.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages.back().get(), "a.b.c.e"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionBaseCollectionField) {
    setPipeline(
        "[{$set: { a: 1 }},"
        "{$project: { a: 1, b: 1 }},"
        "{$set: { c: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' was set by stage 0, preserved by inclusion.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[0]);
        // 'b' never defined — from base collection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), nullptr);
        // 'd' not included — excluded by projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "d"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionAfterExhaustiveStage) {
    setPipeline(
        "[{$replaceRoot: { newRoot: '$x' }},"
        "{$project: { a: 1, b: 1 }},"
        "{$set: { c: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' included but originates from $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[0]);
        // 'b' same — from $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[0]);
        // 'd' not included — excluded by projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "d"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionDottedBaseCollectionMultipleSubfields) {
    setPipeline(
        "[{$project: { 'a.b': 1, 'a.c': 1 }},"
        "{$match: { 'a.b': 1, 'a.c': 1, 'a.d': 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' modified by inclusion (by excluding subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[0]);
        // 'a.b' and 'a.c' included from base collection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.b"), nullptr);
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.c"), nullptr);
        // 'a.d' excluded.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.d"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionLongDottedBaseCollectionMultipleSubfields) {
    setPipeline(
        "[{$project: { 'a.b.c': 1, 'a.b.d': 1 }},"
        "{$match: { 'a.b': 1, 'a.b.c': 1, 'a.b.d': 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' modified by inclusion (by excluding subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[0]);
        // 'a.b' modified by inclusion (by excluding subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.b"), stages[0]);
        // 'a.b.c' and 'a.b.d' included from base collection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.b.d"), nullptr);
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.b.c"), nullptr);
        // 'a.d' excluded.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.d"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, ChainedInclusionProjections) {
    setPipeline(
        "[{$set: { a: 1, b: 1, c: 1 }},"
        "{$project: { a: 1, b: 1 }},"
        "{$project: { a: 1 }},"
        "{$match: { a: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' preserved through both inclusions, defined by from $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[0]);
        // 'b' excluded by second projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[2]);
        // 'c' excluded by both projections, but most recently by the second projection.
        // One could argue that the second $project didn't change 'c' since it was already excluded
        // by the first one, but for simplicity we don't consider that when building the graph. This
        // is consistent with dependency tracking for exclusion projections (see
        // 'ChainedExclusionProjections').
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "c"), stages[2]);
    });
}

TEST_F(PipelineDependencyGraphTest, ChainedExclusionProjections) {
    setPipeline(
        "[{$set: { a: 1, b: 1, c: 1 }},"
        "{$project: { c: 0 }},"
        "{$project: { b: 0, c: 0 }},"
        "{$match: { a: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' preserved through both inclusions, defined by from $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[0]);
        // 'b' excluded by second projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[2]);
        // 'c' excluded by both projections, but most recently by the second projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "c"), stages[2]);
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionDottedAfterExhaustive) {
    setPipeline(
        "[{$replaceRoot: { newRoot: '$x' }},"
        "{$project: { 'a.b': 1 }},"
        "{$match: { 'a.b': 1, 'a.c': 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' modified by inclusion.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[1]);
        // 'a.b' included — originates from $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.b"), stages[0]);
        // 'a.c' not included — excluded by projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.c"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionAndModificationOfSubfields) {
    setPipeline(
        "[{$set: { 'a.b.c': 1 }},"
        " {$project: { 'a.str': 'value', 'a.b.c': 1 }}]");
    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.c"), stages[0]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.str"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, ModificationOfSubfieldDropsPriorSiblings) {
    setPipeline(
        "[{$set: { 'a.b.c': 1 }},"
        " {$project: { 'a.str': 'value' }}]");
    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[1]);
        // 'a.b' is not included by the projection, so it does not pass through from $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.c"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.str"), stages[1]);
        // The constant from $set must not survive the projection.
        ASSERT_FALSE(graph->getConstant(nullptr, "a.b.c").has_value());
    });
}

TEST_F(PipelineDependencyGraphTest, ModificationOfNestedSubfieldDropsPriorSiblings) {
    setPipeline(
        "[{$set: { 'a.b.c': 1, 'a.b.d': 2 }},"
        " {$project: { 'a.b.str': 'value', 'a.b.c': 1 }}]");
    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[1]);
        // 'a.b.c' is included, so it passes through from $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.c"), stages[0]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.str"), stages[1]);
        // 'a.b.d' is not included, so it does not pass through from $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.d"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, SetFieldThenIncludeDottedPath) {
    setPipeline(
        "[{$set: { a: 1 }},"
        "{$project: { 'a.b': 1 }},"
        "{$match: { 'a.b': 1, 'a.c': 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' modified by inclusion (by filtering subfields).
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[1]);
        // TODO(SERVER-129134): 'a.b' preserved by projection, originates from $set (we currently
        // report it as being declared by the inclusion projection).
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.b"), stages[1]);
        // 'a.c' excluded by projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a.c"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, DottedPathAfterBaseField) {
    setPipeline(
        "[{$set: { a: 1 }},"
        "{$set: { 'a.a': 1 }},"
        "{$set: { 'a.b.a': 1 }}]");

    runTest([&] {
        // The a.x seen from the first stage is whatever a.x comes from the base document.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages[0].get(), "a.x"), nullptr);
        // The a.x seen from the second stage is non-existent erased by the first stage.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages[1].get(), "a.x"), stages[0]);
        // The a.x seen from the second stage is still the non-existent erased by the first stage.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages[2].get(), "a.x"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.x"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, ComplexPathsMultiple) {
    setPipeline(
        "[{$set: { a: 1, b: 1, 'c.c': 1 }},"
        "{$set: { 'a.a': 1, 'a.b': 1, 'b.b.b': 1, c: 1 }},"
        "{$set: { 'a.b.a': 1, 'b.b': 1, 'b.a': 1 }}]");

    runTest([&] {
        // Lookup from the end of the pipeline.
        DocumentSource* ds = nullptr;
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "a"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "b"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "c"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "c.c"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "a.b"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "a.a"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "b.b.b"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "b.b"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "b.a"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(ds, "a.b.a"), stages[2]);
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayWithoutArraynessInfo) {
    setPipeline("[{$set: { a: '$b' }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        auto* ds = stages.back().get();
        ASSERT_TRUE(graph->canPathBeArray(ds, "b"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.a"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.unknown"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayWhenMissing) {
    setPipeline("[{$replaceWith: {}}]");
    runTest([&] {
        // TODO(SERVER-129132): With constant propagation for $replaceRoot these should be
        // non-array.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.a"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayWhenKnown) {
    setPipeline("[{$set: { 'a.b': 1, 'a.c': [], 'a.d': {$add: [2, 2]} }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        auto* ds = stages.back().get();
        ASSERT_TRUE(graph->canPathBeArray(ds, "a"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.a"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.b"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.c"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.d"));
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanRenamedPathBeArray) {
    pathArrayness->addPath("b", {}, true);
    setPipeline("[{$set: { a: '$b' }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.unknown"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanRenamedChainBeArray) {
    pathArrayness->addPath("a.x", {}, true);
    setPipeline(
        "[{$set: { b: '$a' }}, "
        " {$set: { c: '$b' }}, "
        " {$set: { d: '$c' }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "c"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "d"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "d.x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanRenamedWithProjectBeArray) {
    pathArrayness->addPath("a", {}, true);
    setPipeline("[{$set: {}}, {$group: { _id: '$a' }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "_id"));
        // 'a' is not defined after the $group but may exist as an implicitly created field (e.g.
        // accumulator), so we conservatively assume it can be an array.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(stages.front().get(), "a"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanInclusionProjectionDottedPrefixInheritAccumulatorArrayness) {
    setPipeline(
        "[{$group: {_id: null, m: {$minN: {input: '$a', n: 1}}}},"
        " {$project: {'m.m2': '$a'}}]");
    runTest([&] {
        // The $minN accumulator output 'm' is always an array, and the dotted inclusion projection
        // '{m.m2: ...}' must preserve that arrayness.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "m"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanRenamedAccumulatorResultBeArray) {
    // $minN produces an array field 'm'. We move it to a new field 'n' via a rename.
    setPipeline(
        "[{$group: {_id: null, m: {$minN: {input: '$a', n: 1}}}},"
        " {$set: {n: '$m'}}]");
    runTest([&] {
        // 'm' is the $minN accumulator result, which is an array.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "m"));
        // 'n' is a rename of 'm', so it inherits the accumulator's arrayness and can be an array.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "n"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanInclusionProjectionDottedPrefixInheritDeclaredArrayness) {
    setPipeline(
        "[{$addFields: {m: {$literal: [1, 2]}}},"
        " {$project: {'m.m2': '$a'}}]");
    runTest([&] {
        // 'm' has a declared array value that must be preserved across the dotted inclusion
        // projection.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "m"));
    });
}

TEST_F(PipelineDependencyGraphTest,
       CanInclusionProjectionComputedDottedPrefixInheritDeclaredArrayness) {
    // Like the rename variant above, but the dotted projection uses a computed expression
    // ('{m.m2: {$add: [2, 2]}}') so it exercises the non-RenamePath (ModifyPath) code path. The
    // declared array value of the prefix 'm' must still be preserved.
    setPipeline(
        "[{$addFields: {m: {$literal: [1, 2]}}},"
        " {$project: {'m.m2': {$add: [2, 2]}}}]");
    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "m")); });
}

TEST_F(PipelineDependencyGraphTest, InclusionProjectionDottedPrefixScalarStaysNonArray) {
    setPipeline(
        "[{$addFields: {m: {$literal: 5}}},"
        " {$project: {'m.m2': '$a'}}]");
    runTest([&] {
        // A scalar prefix must not be reported as able to be an array by the dotted inclusion
        // projection.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "m"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionProjectionComputedDottedPrefixScalarStaysNonArray) {
    // Like the rename variant above, but the dotted projection uses a computed expression so it
    // exercises the non-RenamePath (ModifyPath) code path. A scalar prefix must not be reported as
    // able to be an array.
    setPipeline(
        "[{$addFields: {m: {$literal: 5}}},"
        " {$project: {'m.m2': {$add: [2, 2]}}}]");
    runTest([&] { ASSERT_FALSE(graph->canPathBeArray(nullptr, "m")); });
}

TEST_F(PipelineDependencyGraphTest,
       CanInclusionPreservePathDottedPrefixInheritAccumulatorArrayness) {
    // A pure (non-computed) dotted inclusion '{m.x: 1}' is described as a PreservePath and handled
    // by includeField(), a different code path than computed dotted projections. It must still
    // preserve the prior arrayness of the prefix 'm' produced by the $minN accumulator.
    setPipeline(
        "[{$group: {_id: null, m: {$minN: {input: '$a', n: 1}}}},"
        " {$project: {'m.x': 1}}]");
    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "m")); });
}

TEST_F(PipelineDependencyGraphTest, CanInclusionPreservePathDottedPrefixInheritArrayLeafArrayness) {
    // 'm' is a concrete array leaf from the previous stage. A pure dotted inclusion '{m.x: 1}'
    // shadows the leaf and must still preserve 'm's array-ness across the fresh inclusion root.
    setPipeline(
        "[{$addFields: {m: {$literal: [1, 2]}}},"
        " {$project: {'m.x': 1}}]");
    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "m")); });
}

TEST_F(PipelineDependencyGraphTest, GroupCompoundKeyDoesNotPreservePrefixArrayness) {
    // '_id' is itself a concrete array [1, 2] from the $set stage, so its prefix arrayness is true.
    // The $group compound key rewrites '_id' as a freshly constructed object '{a: "$x"}': the
    // rename x -> _id.a *builds* the '_id' prefix rather than array-traversing it, so the
    // reconstructed '_id' is a plain object and must NOT inherit the prior array-ness of '_id'.
    setPipeline(
        "[{$set: {_id: {$literal: [1, 2]}}},"
        " {$group: {_id: {a: '$x'}}}]");
    runTest([&] {
        // Before the $group, '_id' is the array [1, 2].
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "_id"));
        // After the $group, the reconstructed '_id' is a plain object, not an array: the rename
        // does not preserve the prior array-ness of '_id'.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "_id"));
        // '_id' and its compound-key subfield '_id.a' are declared by $group, not carried over
        // from $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "_id"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "_id.a"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, CanGroupAccumulatorFieldBeArray) {
    pathArrayness->addPath("c", {}, true);
    setPipeline("[{$set: {}}, {$group: { _id: '$a', b: { $avg: '$c' } }}, {$match: {b: 1}}]");
    runTest([&] {
        auto* ds = stages.back().get();
        // '_id' is a rename from 'a' which has no arrayness info, so it can be array.
        ASSERT_TRUE(graph->canPathBeArray(ds, "_id"));
        // 'b' is an accumulator field created by $group: it exists but is not reported in
        // getModifiedPaths(). The graph attributes it to the $group scope.
        ASSERT_TRUE(graph->canPathBeArray(ds, "b"));
        // getModifiedPaths() for $group doesn't report accumulated fields so we can't assume that
        // unknown fields are definitely missing.
        ASSERT_TRUE(graph->canPathBeArray(ds, "unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanMissingBaseFieldBeArray) {
    setPipeline("[{$project: { a: 1 }}, {$set: { 'b.c': 1 }}, {$match: {b: 1}}]");
    runTest([&] {
        auto* ds = stages.back().get();
        // 'b' is missing after the inclusion projection.
        ASSERT_FALSE(graph->canPathBeArray(ds, "b"));
        ASSERT_FALSE(graph->canPathBeArray(ds, "b.c"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanDottedRenamedPathsBeArray) {
    pathArrayness->addPath("x.y.z", {}, true);
    setPipeline("[{$set: { a: '$x', b: '$x.y', 'c.d': '$x', 'e.f': '$x.y.z', 'g': '$x.y.z' }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.unknown"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "b.unknown"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b.z"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "g"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "c"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "c.d"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "c.unknown"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "e"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "e.f"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "e.unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanRedefinedBaseFieldBeArray) {
    setPipeline(
        "[{$set: { a: 1, b: 1, 'c.c': 1 }},"
        "{$set: { 'a.a': 1, 'a.b': 1, 'b.b.b': 1, c: 1 }},"
        "{$set: { 'a.b.a': 1, 'b.b': 1, 'b.a': 1 }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b.b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b.a"));
        // 'b.b.b' is shadowed by scalar 'b.b = 1'; walking its constant yields missing.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b.b.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanBeArraysLooksThroughDottedRenamedPaths) {
    pathArrayness->addPath("x.y.z", {}, true);
    setPipeline("[{$set: { a: '$x', b: '$x.y', 'c.d': '$x', 'e.f': '$x.y.z' }}]");
    runTest([&] {
        // Lookup from the end of the pipeline.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.y.z"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.y"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b.z"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.unknown"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanAliasChainWithDottedRenameBeArray) {
    pathArrayness->addPath("a.x.y", {}, true);
    setPipeline(
        "[{$set: { b: '$a' }}, "
        " {$set: { c: '$b.x' }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "c"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "c.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanOverwrittenAliasBeArray) {
    pathArrayness->addPath("x", {}, true);
    setPipeline(
        "[{$set: { a: '$x' }}, "
        " {$set: { a: 1 }}]");
    runTest([&] {
        auto* ds = stages.back().get();
        // After overwrite, 'a' is 1 (constant), not an alias.
        ASSERT_FALSE(graph->canPathBeArray(ds, "a"));
        // a.y is shadowed by constant, no alias.
        ASSERT_TRUE(graph->canPathBeArray(ds, "a.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanBaseCollectionFieldInPrefixBeArray) {
    pathArrayness->addPath("a.b", {}, true);
    setPipeline("[{$set: { 'a.c': '$a.b' }}]");
    runTest([&] {
        // "a" is a collection field known to be non-array from path arrayness.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        // "a.c" is renamed from "a.b" which is non-array, and prefix "a" is also non-array.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.c"));
    });
}

TEST_F(PipelineDependencyGraphTest, DottedNewPathBaseFieldMetadataUsesFullCollectionPath) {
    pathArrayness->addPath("a.b.c", {}, true);
    setPipeline("[{$set: { 'a.b.c': 1 }}]");
    runTest([&] {
        auto* ds = stages.back().get();
        ASSERT_FALSE(graph->canPathBeArray(ds, "a"));
        // The intermediate "b" must check "a.b" (indexed, non-array), not just "b" (unknown).
        ASSERT_FALSE(graph->canPathBeArray(ds, "a.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionDottedPathAfterPriorStageIsNotArray) {
    pathArrayness->addPath("a.b.c", {}, true);
    setPipeline(
        "[{$match: {m: 1}}, "
        " {$project: {'a.b.c': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c"));
        // To be done: a.b.d is definitely missing.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.d"));
    });
}

TEST_F(PipelineDependencyGraphTest, RepeatedInclusionIsNotArray) {
    pathArrayness->addPath("a.b.c", {}, true);
    setPipeline(
        "[{$project: {'a.b.c': 1}}, "
        " {$project: {'a.b.c': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionNestedSiblingIsNotArray) {
    pathArrayness->addPath("a.b.d", {}, true);
    setPipeline("[{$project: {'a.b.c': 1, 'a.b.d': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.d"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionSameStageSiblingIsNotArray) {
    pathArrayness->addPath("a.c.d", {}, true);
    setPipeline("[{$project: {'a.b.x': 1, 'a.c.d': 1}}]");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.c.d"));
    });
}

TEST_F(PipelineDependencyGraphTest, DeepestSubpathRedefinedMaybeArray) {
    pathArrayness->addPath("a.b.c.d", {}, true);
    setPipeline(
        "[{$set: { 'a.b.c': '$m' }}, "
        " {$set: { 'a.b.c.d.e': 1 }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c.d"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c.d.e"));
    });
}

TEST_F(PipelineDependencyGraphTest, DeepestSubpathRedefinedNotArray) {
    pathArrayness->addPath("a.b.c.d", {}, true);
    setPipeline(
        "[{$project: { 'a.b.c': 1 }}, "
        " {$set: { 'a.b.c.e': 1 }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c.d"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c.e"));
    });
}

TEST_F(PipelineDependencyGraphTest, DeepestSubpathRedefinedSiblingNotArray) {
    pathArrayness->addPath("a.b.c.d", {}, true);
    pathArrayness->addPath("a.b.c.x", {}, true);
    setPipeline(
        "[{$project: { 'a.b.c': 1 }}, "
        " {$set: { 'a.b.c.d.e': 1 }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c.d"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c.d.e"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c.x"));
    });
}

TEST_F(PipelineDependencyGraphTest, ModifiedDottedPathAfterPriorStageIsNotArray) {
    pathArrayness->addPath(FieldPath("a.b"), {}, true);
    setPipeline(R"([{$match: {m: 1}}, {$project: {"a.b.c": "$x"}}])");

    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c"));
    });
}

TEST_F(PipelineDependencyGraphTest, ModifiedSiblingAfterPriorStageIsNotArray) {
    pathArrayness->addPath(FieldPath("a.b"), {}, true);
    pathArrayness->addPath(FieldPath("a.b.d"), {}, true);
    setPipeline(R"([{$match: {m: 1}}, {$project: {"a.b.c": "$x", "a.b.d.e": "$y"}}])");

    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b")) << graph->toDebugString();
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.d"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.d.e"));
    });
}

TEST_F(PipelineDependencyGraphTest, LaterStageSiblingIsNotArray) {
    pathArrayness->addPath("a.b.c", {}, true);
    pathArrayness->addPath("a.x", {}, true);
    setPipeline(
        "[{$set: {'a.b.c': 1}}, "
        " {$set: {'a.x.y': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.x"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionDottedSiblingDroppedByPriorInclusionIsMissing) {
    pathArrayness->addPath("a.b.c", {}, true);
    setPipeline(
        "[{$project: {'a.b.c': 1}}, "
        " {$project: {'a.x.y': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        // To be done: a.x is non-array, since the project definitely removes all paths except a.b.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.x"));
    });
}

TEST_F(PipelineDependencyGraphTest,
       InclusionWithComputedDottedSiblingDroppedByPriorInclusionIsMissing) {
    pathArrayness->addPath("a.b.c", {}, true);
    setPipeline(
        "[{$project: {'a.b.c': 1}}, "
        " {$project: {'a.x.y': {$rand: {}}}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        // To be done: a.x is non-array, since the project definitely removes all paths except a.b.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.x"));
    });
}


TEST_F(PipelineDependencyGraphTest, RedefinedSubpathIgnoresSameNamedCollectionField) {
    pathArrayness->addPath("d.e", {}, true);
    pathArrayness->addPath("a.b", {}, true);
    pathArrayness->addPath("m", {}, true);
    setPipeline(
        "[{$set: { 'a.b.c': '$m' }}, "
        " {$set: { 'a.b.c.d.e': 1 }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c"));
        // 'a.b.c.d' is 'm.d', whose arrayness is unknown, and not the top-level 'd'.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c.d")) << graph->toDebugString();
    });
}

TEST_F(PipelineDependencyGraphTest, BaseDocumentFieldAliasAfterDottedInclusion) {
    pathArrayness->addPath("a.b.c", {}, true);
    setPipeline(
        "[{$project: {'a.b.c': 1}}, "
        " {$set: {n: '$a.b.c'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "a.b.c"), FieldPath("n"));
        ASSERT_FALSE(graph->getBaseDocumentFieldAlias(nullptr, "zzz"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayChecksShadowingFieldArrayness) {
    pathArrayness->addPath("x.y", {}, true);
    // c can be array (a is not indexed). c.y is shadowed by c: even though c's alias
    // resolves to x.y (non-array), c itself can be array so c.y must be too.
    setPipeline(
        "[{$set: { 'a.b': '$x' }}, "
        " {$set: { c: '$a.b' }}]");
    runTest([&] {
        auto* ds = stages.back().get();
        ASSERT_TRUE(graph->canPathBeArray(ds, "c.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, ShadowedRenameChecksShadowingFieldArrayness) {
    pathArrayness->addPath("x.y", {}, true);
    // Same setup: c can be array (a is not indexed). d renames c.y, so d can be array too.
    setPipeline(
        "[{$set: { 'a.b': '$x' }}, "
        " {$set: { c: '$a.b' }}, "
        " {$set: { d: '$c.y' }}]");
    runTest([&] {
        auto* ds = stages.back().get();
        ASSERT_TRUE(graph->canPathBeArray(ds, "d"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionRedefinedBaseFieldAfterUnrelated) {
    setPipeline("[{$set: {unrelated: 1}}, {$project: {'a.b': '$foo'}}]");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionRedefinedBaseFieldAfterPriorBaseInclusion) {
    setPipeline("[{$project: {a: 1}}, {$project: {'a.b': '$foo'}}]");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, InclusionRedefinedBaseFieldAfterPriorInclusion) {
    setPipeline("[{$project: {'a.b': 1}}, {$project: {'a.b': '$foo'}}]");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanIncludedAliasSubPathBeArray) {
    pathArrayness->addPath("b.x", {}, true);
    setPipeline(
        "[{$set: { a: '$b' }}, "
        " {$project: { 'a.x': 1 }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "a.x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanModifiedAliasSubPathBeArray) {
    pathArrayness->addPath("b.x", {}, true);
    setPipeline(
        "[{$set: { a: '$b' }}, "
        " {$set: { 'a.x.y': 1 }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "a.x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanIncludedDottedBaseCollectionPrefixBeArray) {
    pathArrayness->addPath("a.b", {}, true);
    setPipeline("[{$project: { 'a.b': 1 }}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, ReplaceRootAttributesAllFields) {
    setPipeline(
        "[{$set: { a: 1 }},"
        "{$replaceRoot: { newRoot: '$a' }},"
        "{$set: { c: 1 }}]");

    runTest([&] {
        // All pre-existing fields are attributed to $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "b"), stages[1]);
        // 'c' set after $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "c"), stages[2]);
    });
}


TEST_F(PipelineDependencyGraphTest, ReplaceRootShadowsPriorDefinitions) {
    setPipeline(
        "[{$set: { a: 1, b: 1 }},"
        "{$replaceRoot: { newRoot: {} }},"
        "{$match: { a: 1, b: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // Both fields are attributed to $replaceRoot, not the $set.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, ReplaceRootThenSetThenLookup) {
    setPipeline(
        "[{$replaceRoot: { newRoot: '$x' }},"
        "{$set: { a: 1 }},"
        "{$match: { a: 1, b: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // 'a' redefined after $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[1]);
        // 'b' not redefined — still attributed to $replaceRoot.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, ChainedReplaceRoots) {
    setPipeline(
        "[{$set: { a: 1 }},"
        "{$replaceRoot: { newRoot: '$a' }},"
        "{$replaceRoot: { newRoot: '$b' }},"
        "{$match: { a: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // Second $replaceRoot is the last exhaustive stage.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[2]);
    });
}

TEST_F(PipelineDependencyGraphTest, GroupSimpleKey) {
    setPipeline(
        "[{$set: { x: 1 }},"
        "{$group: { _id: '$x', count: { $sum: 1 } }},"
        "{$match: { _id: 1, count: 1, a: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // _id declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id"), stages[1]);
        // 'count' is also declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "count"), stages[1]);
        // 'a' from the base document is made missing by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[1]);
        // 'x' is also made missing by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "x"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, GroupKeyFromBaseDocument) {
    setPipeline(
        "[{$group: { _id: '$x' }},"
        "{$match: { _id: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // _id declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, GroupCompoundKey) {
    setPipeline(
        "[{$set: { x: 1, y: 1 }},"
        "{$group: { _id: { a: '$x', b: '$y' } }},"
        "{$match: { '_id.a': 1, '_id.b': 1, '_id.c': 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // _id.a declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id.a"), stages[1]);
        // _id.b declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id.b"), stages[1]);
        // _id declared by group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id"), stages[1]);
        // _id.c is not a group key field — attributed to $group via missing sentinel.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id.c"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, GroupDottedKeyNoRename) {
    setPipeline(
        "[{$set: { x: 1 }},"
        "{$group: { _id: '$x.y' }},"
        "{$match: { _id: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // _id declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id"), stages[1]);
        // Everything else is made missing by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "x"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "x.y"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, GroupNullKey) {
    setPipeline(
        "[{$group: { _id: null, total: { $sum: 1 } }},"
        "{$set: { a: 1 }},"
        "{$match: { _id: 1, total: 1, a: 1, b: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // _id is declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id"), stages[0]);
        // 'total' is declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "total"), stages[0]);
        // 'a' set after $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[1]);
        // 'b' is made missing by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[0]);
    });
}

TEST_F(PipelineDependencyGraphTest, GroupThenInclusion) {
    setPipeline(
        "[{$group: { _id: {foo: {bar: 1}}, count: { $sum: 1 } }},"
        "{$project: { _id: 1 }},"
        "{$match: { _id: 1, count: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // _id preserved through inclusion, most recently declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id"), stages[0]);
        // 'count' excluded by inclusion projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "count"), stages[1]);
        // Any arbitrary field last excluded by the inclusion projection.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "foo"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, SetThenGroupThenSetThenMatch) {
    setPipeline(
        "[{$set: { x: 1 }},"
        "{$group: { _id: '$x' }},"
        "{$set: { a: 1 }},"
        "{$match: { _id: 1, a: 1, b: 1 }}]");

    runTest([&] {
        auto* last = stages.back().get();
        // _id declared by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "_id"), stages[1]);
        // 'a' set after $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "a"), stages[2]);
        // 'b' made missing by $group.
        ASSERT_EQUALS(graph->getPrevModifyingStage(last, "b"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, TruncateWithSwappedStages) {
    setPipeline(
        "[{$set: {a: 1}},"
        "{$set: {b: 1}},"
        "{$set: {c: 1}},"
        "{$set: {d: 1}},"
        "{$set: {e: 1}}]");
    auto& container = pipeline->getSources();

    // We used to leave stale entries in _dsToStageId which would cause a crash in the sequence
    // below, thinking incorrectly that B is still a position 2.
    graph->resize(std::next(container.begin(), 3));
    // Move B to the end: [A, C, D, E, B].
    container.splice(container.end(), container, std::next(container.begin()));
    // Rebuild graph over [A, C, D].
    graph->resize(container.begin());
    graph->resize(std::next(container.begin(), 3));

    // Must grow to size 5, not truncate because of stale B.
    ASSERT_DOES_NOT_THROW(graph->resize(container.end()));
}

using PipelineDependencyGraphDeathTest = PipelineDependencyGraphTest;

DEATH_TEST_REGEX_F(PipelineDependencyGraphDeathTest,
                   PipelineEndOnPartialGraphThrows,
                   "Tripwire assertion.*13118101") {
    setPipeline(
        "[{$set: {a: 1}},"
        " {$set: {a: 2}}]");
    auto& container = pipeline->getSources();
    graph = std::make_unique<DependencyGraph>(
        container, std::next(container.begin()), pipeline->getContext()->getNamespaceString());

    ASSERT_THROWS_CODE(graph->getPrevModifyingStage(nullptr, "a"), AssertionException, 13118101);
}

DEATH_TEST_REGEX_F(PipelineDependencyGraphDeathTest,
                   PipelineEndOnPartialGraphAfterResizeThrows,
                   "Tripwire assertion.*13118101") {
    setPipeline(
        "[{$set: {a: 1}},"
        " {$set: {a: 2}}]");
    auto& container = pipeline->getSources();
    ASSERT_DOES_NOT_THROW(graph->getPrevModifyingStage(nullptr, "a"));

    graph->resize(std::next(container.begin()));
    ASSERT_THROWS_CODE(graph->getPrevModifyingStage(nullptr, "a"), AssertionException, 13118101);
}

DEATH_TEST_REGEX_F(PipelineDependencyGraphDeathTest,
                   PipelineEndOnEmptyGraphThrows,
                   "Tripwire assertion.*13118101") {
    setPipeline("[{$set: {a: 1}}]");
    auto& container = pipeline->getSources();
    graph = std::make_unique<DependencyGraph>(
        container, container.begin(), pipeline->getContext()->getNamespaceString());

    ASSERT_THROWS_CODE(graph->getPrevModifyingStage(nullptr, "a"), AssertionException, 13118101);
}

TEST_F(PipelineDependencyGraphTest, PipelineEndOnEmptyPipelineWorks) {
    setPipeline("[]");
    ASSERT_DOES_NOT_THROW(graph->getPrevModifyingStage(nullptr, "a"));
}

TEST_F(PipelineDependencyGraphTest, ArrayLeafSiblingRedeclared) {
    pathArrayness->addPath("a.b", {}, true);
    setPipeline(
        "[{$set: {a: [{b: 99}]}},"
        " {$set: {'a.c': 1}}]");

    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[0].get(), "a"));
        ASSERT_FALSE(graph->canPathBeArray(stages[0].get(), "a.b"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
    });
}

// $lookup writes its 'as' field directly. When the prefix component 'a' is an array, $lookup
// replaces it with an object, destroying any subfields that existed before (e.g. 'a.c').
TEST_F(PipelineDependencyGraphTest, ModifyPathLookupDottedAsMayDestroySibling) {
    setPipeline(R"([{$lookup: {from: "coll_b", as: "a.b", pipeline: []}}])");

    runTest([&] {
        // 'a.c' may have been destroyed if 'a' was an array, so we attribute it to the lookup.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.c"), stages[0]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[0]);
        // The prefix is always a plain object.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.c"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubFieldExistsAndIsNonMultikey) {
    pathArrayness->addPath("a", {}, true);
    pathArrayness->addPath("a.sub", {}, true);

    setPipeline(R"([
        {$project: {'a': 1}}
    ])");

    runTest([&] {
        // "a" is defined as non-array.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));

        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.sub"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubFieldExistsIsSetAndIsNonMultikey) {
    pathArrayness->addPath("a", {}, true);
    pathArrayness->addPath("a.sub", {}, true);

    setPipeline(R"([
        {$set: {'a.b': 'baz'}}
    ])");

    runTest([&] {
        // "a" is defined as non-array.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));

        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.sub"));
    });
}

TEST_F(PipelineDependencyGraphTest, SubFieldDoesNotExistAndIsNonMultikey) {
    pathArrayness->addPath("a.sub", {}, true);

    setPipeline(R"([
        {$set: {a: 1}}
    ])");

    runTest([&] {
        // "a" is defined as non-array, and goes through kExact.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));

        // After setting 'a', this goes through 'kShadowed'
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.sub"));
    });
}

TEST_F(PipelineDependencyGraphTest, LeafRedeclaredAsDottedPath) {
    setPipeline(
        "[{$set: {a: 1}},"
        " {$set: {'a.b.c': 1}}]");

    runTest([&] {
        // Before stage 1: 'a.unknown' is shadowed by a:1, declared by stage 0.
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages[1].get(), "a.unknown"), stages[0]);
        // After stage 1: 'a.unknown' is now attributed to stage 1.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.unknown"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, MissingPathChecksPrefixArrayness) {
    setPipeline(
        "[{$project: {a: 1}},"
        " {$set: {a: [1, 2, 3]}},"
        " {$set: {'a.b': 1}}]");

    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.unknown")); });
}

TEST_F(PipelineDependencyGraphTest, MissingRenameChecksPrefixArrayness) {
    setPipeline(
        "[{$project: {a: 1}},"
        " {$set: {a: [1, 2, 3]}},"
        " {$set: {'a.b': 1}},"
        " {$set: {y: '$a.unknown'}}]");

    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "y"));
    });
}

// Tests for malformed/edge-case paths

TEST_F(PipelineDependencyGraphTest, PathEmptyString) {
    // Empty string field names are rejected by $set because FieldPath construction
    // requires non-empty path components.
    ASSERT_THROWS(setPipeline(R"([{$set: {"": 1}}])"), DBException);

    ASSERT_THROWS(pathArrayness->addPath("", {}, true), DBException);

    // $match accepts empty string field names as its using FieldRef.
    setPipeline(R"([{$match: {"": 1}}])");

    runTest([&] {
        // getPrevModifyingStage() with empty string returns nullptr (comes from base collection)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, ""), nullptr);

        // canPathBeArray uses FieldRef.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, ""));
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithLeadingDot) {
    // Field name ".a" has a leading dot which creates an empty path component before 'a'.
    // $set rejects this because FieldPath construction requires non-empty components.
    ASSERT_THROWS(setPipeline(R"([{$set: {".a": 1}}])"), DBException);

    // $match accepts ".a" as a literal field name since we can have field names containing dots.
    setPipeline(R"([{$set: {"a": 1}}, {$match: {".a": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, ".a"), nullptr);

        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[0]);

        // canPathBeArray uses FieldRef.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, ".a"));
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithLeadingDotInExpression) {
    // Field path expression "$.a" has a dollar sign followed by a dot, creating an empty
    // path component. $set rejects this because FieldPath construction requires non-empty
    // components.
    ASSERT_THROWS(setPipeline(R"([{$set: {b: "$.a"}}])"), DBException);

    // $match interprets field names starting with '$' as operators (e.g., $gt, $eq).
    // Since "$.a" is not a recognized operator, it fails.
    ASSERT_THROWS(setPipeline(R"([{$match: {"$.a": 1}}])"), DBException);
}

TEST_F(PipelineDependencyGraphTest, PathWithTrailingDot) {
    // Field name "a." has a trailing dot which creates an empty path component after 'a'.
    // $set rejects this because FieldPath construction requires non-empty components.
    ASSERT_THROWS(setPipeline(R"([{$set: {"a.": 1}}])"), DBException);

    // $match accepts "a." as a literal field name since MongoDB documents can have
    // field names containing dots.
    setPipeline(R"([{$set: {"a": 1}}, {$match: {"a.": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns stage[0] (field comes from the preceding stage)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a."), stages[0]);

        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a"), stages[0]);

        // canPathBeArray accepts both FieldPath and FieldRef.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a."));
    });
}

TEST_F(PipelineDependencyGraphTest, RenamedPathWithTrailingDotCanBeArray) {
    pathArrayness->addPath("a", {}, true);
    setPipeline("[{$set: {b: '$a'}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "b"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "b."));
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithBareDot) {
    // Field name "." is a bare dot which represents an empty path component.
    // $set rejects this because FieldPath construction requires non-empty components.
    ASSERT_THROWS(setPipeline(R"([{$set: {".": 1}}])"), DBException);

    // $match accepts "." as a literal field name since MongoDB documents can have
    // field names containing dots.
    setPipeline(R"([{$match: {".": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "."), nullptr);

        // canPathBeArray uses FieldRef which is less restrictive.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "."));
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithDoubleDot) {
    // Field name "a..b" has consecutive dots which create an empty path component between
    // 'a' and 'b'. $set rejects this because FieldPath construction requires non-empty
    // components.
    ASSERT_THROWS(setPipeline(R"([{$set: {"a..b": 1}}])"), DBException);

    // $match accepts "a..b" as a literal field name since MongoDB documents can have
    // field names containing dots.
    setPipeline(R"([{$match: {"a..b": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a..b"), nullptr);

        // canPathBeArray uses FieldRef which is less restrictive.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a..b"));
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithDoubleDotInExpression) {
    // Field path expression "$a..b" has consecutive dots which create an empty path
    // component between 'a' and 'b'. $set rejects this because FieldPath construction
    // requires non-empty components.
    ASSERT_THROWS(setPipeline(R"([{$set: {"result": "$a..b"}}])"), DBException);

    // $match interprets field names starting with '$' as operators (e.g., $gt, $eq).
    // Since "$a..b" is not a recognized operator, it fails.
    ASSERT_THROWS(setPipeline(R"([{$match: {"$a..b": 1}}])"), DBException);
}

TEST_F(PipelineDependencyGraphTest, PathWithManyDotsInExpression) {
    // Test a very long path with 257 components to ensure we properly reject extremely long
    // paths. FieldPath has a maximum depth limit and should throw an exception when exceeded.
    std::string longPath = "a";
    for (int i = 1; i < 257; ++i) {
        longPath += ".a";
    }

    // $set with a field path expression containing 257 components should fail with
    // "FieldPath is too long" error.
    std::string setStage = R"([{$set: {"result": "$)" + longPath + R"("}}])";
    ASSERT_THROWS_WITH_CHECK(setPipeline(setStage), DBException, [](const DBException& ex) {
        ASSERT_STRING_CONTAINS(ex.what(), "FieldPath is too long");
    });

    // Very long path as a target field name should also fail
    std::string setStageTarget = R"([{$set: {")" + longPath + R"(": 1}}])";
    ASSERT_THROWS_WITH_CHECK(setPipeline(setStageTarget), DBException, [](const DBException& ex) {
        ASSERT_STRING_CONTAINS(ex.what(), "FieldPath is too long");
    });

    // $match also rejects the long path, even though it uses FieldRef which is generally
    // more permissive. Both FieldPath and FieldRef have depth limits.
    std::string matchStage = R"([{$match: {")" + longPath + R"(": 1}}])";
    ASSERT_THROWS_WITH_CHECK(setPipeline(matchStage), DBException, [](const DBException& ex) {
        ASSERT_STRING_CONTAINS(ex.what(), "FieldPath is too long");
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithEmptyComponentInMiddle) {
    // Field name "a..b.c" has consecutive dots in the middle which create an empty path
    // component. $set rejects this because FieldPath construction requires non-empty
    // components.
    ASSERT_THROWS(setPipeline(R"([{$set: {"a..b.c": 1}}])"), DBException);

    // $match accepts "a..b.c" as a literal field name since MongoDB documents can have
    // field names containing dots.
    setPipeline(R"([{$match: {"a..b.c": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a..b.c"), nullptr);

        // canPathBeArray accepts both FieldPath and FieldRef.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a..b.c"));
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithMultipleEmptyComponents) {
    // Field name "a...b" has three consecutive dots which create multiple empty path
    // components. $set rejects this because FieldPath construction requires non-empty
    // components.
    ASSERT_THROWS(setPipeline(R"([{$set: {"a...b": 1}}])"), DBException);

    // $match accepts "a...b" as a literal field name since MongoDB documents can have
    // field names containing dots.
    setPipeline(R"([{$match: {"a...b": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a...c"), nullptr);

        // canPathBeArray accepts both FieldPath and FieldRef.
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a...c"));
    });
}

TEST_F(PipelineDependencyGraphTest, PathWithDollarPrefixEmptyComponent) {
    // Field path expression "$." has a dollar sign followed by a dot, creating an empty
    // path component. $set rejects this because FieldPath construction requires non-empty
    // components.
    ASSERT_THROWS(setPipeline(R"([{$set: {result: "$."}}])"), DBException);

    // $match interprets field names starting with '$' as operators (e.g., $gt, $eq).
    // Since "$." is not a recognized operator, it fails.
    ASSERT_THROWS(setPipeline(R"([{$match: {"$.": 1}}])"), DBException);
}

// Tests for dollar sign in path components

TEST_F(PipelineDependencyGraphTest, DollarSignAsComponentInFieldName) {
    // $match interprets "$a" as an operator (like $eq, $gt, etc).
    ASSERT_THROWS(setPipeline(R"([{$match: {"$a": 1}}])"), DBException);

    // The dollar prefixed field '$' in 'a.$' is not valid
    ASSERT_THROWS(setPipeline(R"([{$set: {"a.$": 1}}])"), DBException);

    // $match accepts "a.$" as a literal field name.
    setPipeline(R"([{$match: {"a.$": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQ(graph->getPrevModifyingStage(nullptr, "a.$"), nullptr);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.$"));
    });
}

TEST_F(PipelineDependencyGraphTest, BareDollarSignAsFieldName) {
    // The dollar prefixed field '$' in '$' is not valid
    ASSERT_THROWS(setPipeline(R"([{$set: {"$": 1}}])"), DBException);

    // $match interprets "$" as an operator (like $eq, $gt, etc).
    ASSERT_THROWS(setPipeline(R"([{$match: {"$": 1}}])"), DBException);
}


TEST_F(PipelineDependencyGraphTest, DollarSignInMiddleOfFieldName) {
    // Dollar sign in the middle of a field name like 'field$name' is valid
    // $match accepts it as a literal field name.
    setPipeline(R"([{$match: {"field$name": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQ(graph->getPrevModifyingStage(nullptr, "field$name"), nullptr);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "field$name"));
    });
}

TEST_F(PipelineDependencyGraphTest, DollarSignInMiddleOfNestedPath) {
    // Dollar sign in the middle of a nested path component like 'a.b$c.d' is valid
    // $match accepts it as a literal field name path.
    setPipeline(R"([{$match: {"a.b$c.d": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQ(graph->getPrevModifyingStage(nullptr, "a.b$c.d"), nullptr);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b$c"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b$c.d"));
    });
}

TEST_F(PipelineDependencyGraphTest, DollarSignAtEndOfNestedPath) {
    // Dollar sign at the end of a nested path like 'a.b.c$' is valid (not the bare '$')
    // $match accepts it as a literal field name path.
    setPipeline(R"([{$match: {"a.b.c$": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQ(graph->getPrevModifyingStage(nullptr, "a.b.c$"), nullptr);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b.c$"));
    });
}

TEST_F(PipelineDependencyGraphTest, MultipleDollarSignsInFieldName) {
    // Multiple dollar signs like 'a$b$c' in the middle/end positions are valid
    // $match accepts it as a literal field name.
    setPipeline(R"([{$match: {"a$b$c": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQ(graph->getPrevModifyingStage(nullptr, "a$b$c"), nullptr);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a$b$c"));
    });
}

TEST_F(PipelineDependencyGraphTest, DollarPrefixedNestedPathComponent) {
    // Dollar-prefixed path component in nested path like 'foo.$bar' is invalid in $set
    ASSERT_THROWS(setPipeline(R"([{$set: {"foo.$bar": 1}}])"), DBException);

    // $match accepts "foo.$bar" as a literal field name path.
    setPipeline(R"([{$match: {"foo.$bar": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQ(graph->getPrevModifyingStage(nullptr, "foo.$bar"), nullptr);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "foo"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "foo.$bar"));
    });
}

TEST_F(PipelineDependencyGraphTest, LookupWithDollarInAsField) {
    // $lookup with a dollar-prefixed component in the 'as' field should fail
    ASSERT_THROWS(setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "bar",
        as: "results.$data"
    }}])"),
                  DBException);

    // $lookup with a field containing dollar in the middle is valid
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "foo",
        foreignField: "bar",
        as: "result$data"
    }}])");

    runTest([&] {
        // The $lookup stage declares "result$data"
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "result$data"), stages[0]);

        // "result$data" can be an array (it's the output array from $lookup)
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "result$data"));
    });
}

TEST_F(PipelineDependencyGraphTest, UnwindOnFieldWithDollarSign) {
    // $unwind on a field with a dollar-prefixed component should fail
    ASSERT_THROWS(setPipeline(R"([{$unwind: "$foo.$bar"}])"), DBException);

    // $unwind on a field with dollar in the middle is valid
    setPipeline(R"([
        {$match: {"items$list": [1, 2, 3]}},
        {$unwind: "$items$list"}
    ])");

    runTest([&] {
        // The dependency graph conservatively assumes "items$list" can be an array
        // even after $unwind (it doesn't track the unwinding semantics precisely)
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "items$list"));
    });
}

// Tests for numeric path component handling (numeric component in prefix)

TEST_F(PipelineDependencyGraphTest, NumericFirstComponentIsFieldName) {
    pathArrayness->addPath("a", {}, true);
    pathArrayness->addPath("a.sub", {}, true);
    pathArrayness->addPath("0.sub", {}, true);

    setPipeline(R"([
        {$project: {"0": 1}},
        {$project: {result: "$0.sub"}}
    ])");

    runTest([&] {
        // First component "0" is treated as a field name. Will look up path "0.sub".
        // Should find the stage removing "0.sub"
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "0.sub"), stages[1]);
        // 0 comes originally from the collection
        ASSERT_EQUALS(graph->getPrevModifyingStage(stages[0].get(), "0"), nullptr);

        // "a" is removed by the 'project' operator and goes to 'kMissing'.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "a"));

        // Similarly, a.sub goes to 'kMissing'
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.sub"));

        ASSERT_FALSE(graph->canPathBeArray(nullptr, "0"));
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "0"));

        ASSERT_FALSE(graph->canPathBeArray(nullptr, "0.sub"));
    });
}

// Tests for numeric path component handling (numeric component in between other components)

TEST_F(PipelineDependencyGraphTest, NumericPathComponentInMiddle) {
    pathArrayness->addPath("items", {}, true);
    pathArrayness->addPath("items.0.details", {}, true);

    setPipeline(R"([
        {$project: {items: 1}},
        {$project: {result: "$items.0.details"}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "items.0.details"), stages[1]);

        // "items.0.details" was set as non-array, thus this should be false.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "result"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "items.0.details"));
    });
}

TEST_F(PipelineDependencyGraphTest, MultipleNumericComponentsInMiddle) {
    pathArrayness->addPath("matrix", {}, true);

    setPipeline(R"([
        {$project: {matrix: 1}},
        {$set: {'matrix.0.1.value': [1,2,3]}},
        {$project: {val: "$matrix.0.1.value"}}
    ])");

    runTest([&] {
        // Should handle nested numeric paths without crashing
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix.0.1"), stages[2]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix.0.1.value"), stages[2]);

        // "matrix" was set as non-array, thus this should be false.
        // This goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "matrix"));

        // "matrix" is not an array, however we set matrix.0.1.value to an array.
        // This goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "matrix.0.1.value"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "val"));
    });
}

TEST_F(PipelineDependencyGraphTest, NumericWithLeadingZeroNotTruncated) {
    pathArrayness->addPath("data", {}, true);
    pathArrayness->addPath("data.01", {}, true);

    setPipeline(R"([
        {$project: {data: {"01": {value: 1}}}},
        {$project: {result: "$data.01.value"}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "data.01.value"), stages[1]);

        // goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "data"));
        // goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "data.01"));
        // goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "data.01.value"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "result"));
    });
}

TEST_F(PipelineDependencyGraphTest, CheckingValidityOfNumericWithLeadingZeroNotTruncatedTest) {
    pathArrayness->addPath("data", {}, true);
    pathArrayness->addPath("data.foo", {}, true);

    setPipeline(R"([
        {$project: {data: {"foo": {value: 1}}}},
        {$project: {result: "$data.foo.value"}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "data.foo.value"), stages[1]);

        // goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "data"));
        // goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "data.foo"));
        // goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "data.foo.value"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "result"));
    });
}

// Tests for numeric path component handling (numeric component in suffix components)

TEST_F(PipelineDependencyGraphTest, SuffixNumericPathComponentSimple) {
    pathArrayness->addPath("arr", {}, true);

    setPipeline(R"([
        {$project: {arr: 1}},
        {$project: {val: "$arr.0"}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "arr.0"), stages[1]);

        // goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "arr.0"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "val"));
    });
}

TEST_F(PipelineDependencyGraphTest, SuffixNumericPathSetToArray) {
    setPipeline(R"([
        {$set: {items: [1, 2, 3]}},
        {$project: {first: "$items.0"}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "items.0"), stages[1]);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "first"));

        // "items" is explicitly set to an array.
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "items"));
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "items.0"));
    });
}

TEST_F(PipelineDependencyGraphTest, SuffixNumericPathMultipleComponents) {
    setPipeline(R"([
        {$set: {matrix: [[1, 2], [3, 4]]}},
        {$project: {val: "$matrix.0.1"}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix.0"), stages[1]);

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "val"));

        // "matrix" is explicitly set to an array.
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "matrix"));
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "matrix.0"));
    });
}

TEST_F(PipelineDependencyGraphTest, SuffixNumericPathSetToNonArray) {
    setPipeline(R"([
        {$set: {matrix: "foo"}},
        {$project: {val: "$matrix.0.1"}}
    ])");

    runTest([&] {
        // The $project stage declares "matrix.0" (and by extension "matrix.0.1")
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix.0"), stages[1]);

        ASSERT_FALSE(graph->canPathBeArray(nullptr, "val"));
    });
}

TEST_F(PipelineDependencyGraphTest, SuffixNumericPathSetToNonArrayWithSet) {
    setPipeline(R"([
        {$set: {matrix: "foo"}},
        {$set: {val: "$matrix.0.1"}}
    ])");

    runTest([&] {
        // The $set stage declares "val"
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "val"), stages[1]);

        ASSERT_FALSE(graph->canPathBeArray(nullptr, "val"));
    });
}

TEST_F(PipelineDependencyGraphTest, DollarPrefixedNestedPathComponentWithArrayness) {
    // PathArrayness API should reject paths with dollar-prefixed components like "foo.$bar"
    // because field path components may not start with '$'
    ASSERT_THROWS(pathArrayness->addPath("foo.$bar", {}, false), DBException);

    // $match accepts "foo.$bar" as a literal field name path.
    setPipeline(R"([{$match: {"foo.$bar": 1}}])");

    runTest([&] {
        // getPrevModifyingStage returns nullptr (field comes from base collection)
        ASSERT_EQ(graph->getPrevModifyingStage(nullptr, "foo.$bar"), nullptr);

        // Without PathArrayness metadata, both conservatively assume they can be an array
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "foo"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "foo.$bar"));
    });
}

TEST_F(PipelineDependencyGraphTest, SuffixNumericPathSetToNonArrayWithArrayness) {
    // Add PathArrayness metadata for the non-array base path
    pathArrayness->addPath("matrix", {}, true);
    pathArrayness->addPath("matrix.0", {}, true);
    pathArrayness->addPath("matrix.0.1", {}, true);

    setPipeline(R"([
        {$set: {matrix: "foo"}},
        {$project: {val: "$matrix.0.1"}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix"), stages[1]);
        // The $project stage declares "matrix.0" (and by extension "matrix.0.1")
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix.0"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "matrix.0.1"), stages[1]);

        // "matrix" is explicitly marked as non-array in PathArrayness, but
        // after the $set it goes to kMissing since the $project doesn't include it
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "matrix"));
        // "matrix.0.1" is also marked as non-array and goes to kMissing
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "matrix.0.1"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "val"));
    });
}

TEST_F(PipelineDependencyGraphTest, SuffixNumericPathSetToNonArrayWithSetAndArrayness) {
    // Add PathArrayness metadata for the non-array base path
    pathArrayness->addPath("matrix", {}, true);
    pathArrayness->addPath("matrix.0", {}, true);
    pathArrayness->addPath("matrix.0.1", {}, true);

    setPipeline(R"([
        {$set: {matrix: "foo"}},
        {$set: {val: "$matrix.0.1"}}
    ])");

    runTest([&] {
        // The $set stage declares "val"
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "val"), stages[1]);

        // With $set (unlike $project), "matrix" is still accessible
        // "matrix" is explicitly marked as non-array in PathArrayness
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "matrix"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "matrix.0.1"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "val"));
    });
}

// When 'a' is known to be non-array, $lookup will preserve all siblings, same as $set in this case.
TEST_F(PipelineDependencyGraphTest, ModifyPathLookupDottedAsPreservesSiblingWhenNonArray) {
    pathArrayness->addPath("a.c", {}, true);
    setPipeline(R"([{$lookup: {from: "coll_b", as: "a.b", pipeline: []}}])");

    runTest([&] {
        // 'a.c' definitely comes from the base document, if it exists.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.c"), nullptr);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[0]);
        // The prefix is always a plain object.
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.c"));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

// Same as above, given that 'a' could be an array, the $lookup is considered to not preserve the
// sibling paths.
TEST_F(PipelineDependencyGraphTest, ModifyPathLookupDottedAsShadowsPriorSibling) {
    setPipeline(R"([
        {$set: {'a.c': 1}},
        {$lookup: {from: "coll_b", as: "a.b", pipeline: []}}
    ])");

    runTest([&] {
        // The $set declared 'a.c', but the $lookup will discard it if 'a' is an array.
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.c"), stages[1]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[1]);
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
    });
}

// When the prefix is known to be non-array, $lookup will preserve 'a.c'.
TEST_F(PipelineDependencyGraphTest, ModifyPathLookupDottedAsPreservesPriorSiblingWhenNonArray) {
    pathArrayness->addPath("a", {}, true);
    setPipeline(R"([
        {$set: {'a.c': 1}},
        {$lookup: {from: "coll_b", as: "a.b", pipeline: []}}
    ])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.c"), stages[0]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[1]);
    });
}

// $lookup with a 3-level deep path, ensures 'a' is non-array, 'a.b' is non-array.
TEST_F(PipelineDependencyGraphTest, LookupDeepAsDestroySiblingsAtAllLevels) {
    setPipeline(R"([{$lookup: {from: "coll_b", as: "a.b.c", pipeline: []}}])");
    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.d"), stages[0]);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.d"), stages[0]);
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

// Only 'a' is non-array, but 'a.b' could be. So siblings of 'a.b' are preserved, but not siblings
// of 'a.b.c'.
TEST_F(PipelineDependencyGraphTest, LookupDeepAsPartialPreservation) {
    pathArrayness->addPath("a", {}, true);
    setPipeline(R"([{$lookup: {from: "coll_b", as: "a.b.c", pipeline: []}}])");

    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.d"), nullptr);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b.d"), stages[0]);
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantScalarLiteral) {
    setPipeline("[{$set: {a: 1}}]");
    runTest([&] {
        auto c = graph->getConstant(nullptr, "a");
        ASSERT_TRUE(c.has_value());
        ASSERT_VALUE_EQ(*c, Value(1));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantStringLiteral) {
    setPipeline("[{$set: {a: 'hello'}}]");
    runTest([&] {
        auto c = graph->getConstant(nullptr, "a");
        ASSERT_TRUE(c.has_value());
        ASSERT_VALUE_EQ(*c, Value("hello"sv));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantSubpathOfScalarIsMissing) {
    setPipeline("[{$set: {a: 1}}]");
    runTest([&] {
        auto c = graph->getConstant(nullptr, "a.b");
        ASSERT_TRUE(c.has_value());
        ASSERT_TRUE(c->missing());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantSiblingOfDottedSetAfterInclusionIsMissing) {
    setPipeline(R"([
        {$project: {_id: 0, x: 1}},
        {$set: {"a.b": 1}}
    ])");
    runTest([&] {
        auto ab = graph->getConstant(nullptr, "a.b");
        ASSERT_TRUE(ab.has_value());
        ASSERT_VALUE_EQ(*ab, Value(1));
        // TODO(SERVER-139658): This should report Value().
        ASSERT_FALSE(graph->getConstant(nullptr, "a.c").has_value());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantSiblingOfDottedSetAfterScalarSetIsUnknown) {
    setPipeline(R"([
        {$set: {a: 1}},
        {$set: {"a.b": 1}}
    ])");
    runTest([&] {
        auto ab = graph->getConstant(nullptr, "a.b");
        ASSERT_TRUE(ab.has_value());
        ASSERT_VALUE_EQ(*ab, Value(1));
        // TODO(SERVER-139658): This should report Value().
        ASSERT_FALSE(graph->getConstant(nullptr, "a.c").has_value());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantObjectLiteralCapturesLeafConstants) {
    pathArrayness->addPath("a", {}, false);
    pathArrayness->addPath("a.b", {}, false);
    pathArrayness->addPath("a.c", {}, false);
    setPipeline("[{$set: {a: {b: 1, c: 'two'}}}]");
    runTest([&] {
        ASSERT_FALSE(graph->getConstant(nullptr, "a").has_value());

        auto ab = graph->getConstant(nullptr, "a.b");
        ASSERT_TRUE(ab.has_value());
        ASSERT_VALUE_EQ(*ab, Value(1));

        auto ac = graph->getConstant(nullptr, "a.c");
        ASSERT_TRUE(ac.has_value());
        ASSERT_VALUE_EQ(*ac, Value("two"sv));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantNestedObjectLiteralReachesLeaf) {
    pathArrayness->addPath("a", {}, false);
    pathArrayness->addPath("a.b", {}, false);
    pathArrayness->addPath("a.b.c", {}, false);
    setPipeline("[{$set: {a: {b: {c: 99}}}}]");
    runTest([&] {
        auto abc = graph->getConstant(nullptr, "a.b.c");
        ASSERT_TRUE(abc.has_value());
        ASSERT_VALUE_EQ(*abc, Value(99));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantArrayLiteralCaptured) {
    setOptimizedPipeline("[{$set: {a: [1, 2, 3]}}]");
    runTest([&] {
        auto a = graph->getConstant(nullptr, "a");
        ASSERT_TRUE(a.has_value());
        ASSERT_VALUE_EQ(*a, Value(std::vector<Value>{Value(1), Value(2), Value(3)}));
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "a"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantNestedArrayCapturedButSubpathsAreNot) {
    setOptimizedPipeline("[{$set: {a: [[1, 2], [3, 4]]}}]");
    runTest([&] {
        auto a = graph->getConstant(nullptr, "a");
        ASSERT_TRUE(a.has_value());
        ASSERT_VALUE_EQ(*a,
                        Value(std::vector<Value>{Value(std::vector<Value>{Value(1), Value(2)}),
                                                 Value(std::vector<Value>{Value(3), Value(4)})}));
        ASSERT_FALSE(graph->getConstant(nullptr, "a.0").has_value());
        ASSERT_FALSE(graph->getConstant(nullptr, "a.x").has_value());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantArrayOfObjectsCapturedButSubpathsAreNot) {
    setOptimizedPipeline("[{$set: {a: [{b: 1}, {b: 2}]}}]");
    runTest([&] {
        auto a = graph->getConstant(nullptr, "a");
        ASSERT_TRUE(a.has_value());
        ASSERT_VALUE_EQ(
            *a, Value(std::vector<Value>{Value(Document{{"b", 1}}), Value(Document{{"b", 2}})}));
        ASSERT_FALSE(graph->getConstant(nullptr, "a.b").has_value());
        ASSERT_FALSE(graph->getConstant(nullptr, "a.b.c").has_value());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantDottedPathSet) {
    pathArrayness->addPath("a", {}, false);
    pathArrayness->addPath("a.b", {}, false);
    pathArrayness->addPath("a.b.c", {}, false);
    setPipeline("[{$set: {'a.b.c': 42}}]");
    runTest([&] {
        auto abc = graph->getConstant(nullptr, "a.b.c");
        ASSERT_TRUE(abc.has_value());
        ASSERT_VALUE_EQ(*abc, Value(42));

        auto abcx = graph->getConstant(nullptr, "a.b.c.x");
        ASSERT_TRUE(abcx.has_value());
        ASSERT_TRUE(abcx->missing());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantDottedPathSetWithoutPrefixArraynessIsNotTrusted) {
    setPipeline("[{$set: {'a.b.c': 42}}]");
    runTest([&] {
        ASSERT_FALSE(graph->getConstant(nullptr, "a.b.c").has_value());
        ASSERT_FALSE(graph->getConstant(nullptr, "a.b.c.x").has_value());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantPropagatesThroughSimpleRename) {
    setPipeline(
        "[{$set: {a: 1}},"
        " {$set: {b: '$a'}}]");
    runTest([&] {
        auto b = graph->getConstant(nullptr, "b");
        ASSERT_TRUE(b.has_value());
        ASSERT_VALUE_EQ(*b, Value(1));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantPropagatesThroughDottedRename) {
    pathArrayness->addPath("a", {}, false);
    pathArrayness->addPath("a.b", {}, false);
    setPipeline(
        "[{$set: {'a.b': 7}},"
        " {$set: {c: '$a.b'}}]");
    runTest([&] {
        auto c = graph->getConstant(nullptr, "c");
        ASSERT_TRUE(c.has_value());
        ASSERT_VALUE_EQ(*c, Value(7));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantRenameOfMissingSubpath) {
    setPipeline(
        "[{$set: {a: 1}},"
        " {$set: {b: '$a.x'}}]");
    runTest([&] { ASSERT_FALSE(graph->canPathBeArray(nullptr, "b")); });
}

TEST_F(PipelineDependencyGraphTest, GetConstantLiteralExpression) {
    setPipeline("[{$set: {a: {$literal: '$x'}}}]");
    runTest([&] {
        auto a = graph->getConstant(nullptr, "a");
        ASSERT_TRUE(a.has_value());
        ASSERT_VALUE_EQ(*a, Value("$x"sv));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantNoConstantForRuntimeVariable) {
    setPipeline("[{$set: {a: '$$NOW'}}]");
    runTest([&] { ASSERT_FALSE(graph->getConstant(nullptr, "a").has_value()); });
}

TEST_F(PipelineDependencyGraphTest, GetConstantNoConstantForFieldReference) {
    setPipeline("[{$set: {a: '$x'}}]");
    runTest([&] { ASSERT_FALSE(graph->getConstant(nullptr, "a").has_value()); });
}

TEST_F(PipelineDependencyGraphTest, GetConstantPartialObjectIsNotTracked) {
    // ExpressionObject with a non-constant child does not fold to ExpressionConstant.
    setPipeline("[{$set: {a: {b: 1, c: '$x'}}}]");
    runTest([&] { ASSERT_FALSE(graph->getConstant(nullptr, "a").has_value()); });
}

TEST_F(PipelineDependencyGraphTest, GetConstantDroppedWhenLeafRedeclared) {
    setPipeline(
        "[{$set: {a: 1}},"
        " {$set: {a: 2}}]");
    runTest([&] {
        auto a = graph->getConstant(nullptr, "a");
        ASSERT_TRUE(a.has_value());
        ASSERT_VALUE_EQ(*a, Value(2));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantNoneForBaseDocument) {
    setPipeline("[{$set: {a: 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->getConstant(nullptr, "b").has_value());
        // No previous stage relative to the first stage.
        ASSERT_FALSE(graph->getConstant(stages.front().get(), "a").has_value());
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantFromSubPipeline) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 42}}]
        }},
        {$unwind: "$docs"}
    ])");

    runTest([&] {
        auto constant = graph->getConstant(nullptr, "docs.b_ssn");
        ASSERT_TRUE(constant.has_value());
        ASSERT_VALUE_EQ(*constant, Value(42));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantFromSubPipelineWithDottedAsPath) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs.x",
            pipeline: [{$set: {b_ssn: 42}}]
        }},
        {$unwind: "$docs.x"}
    ])");

    runTest([&] {
        auto constant = graph->getConstant(nullptr, "docs.x.b_ssn");
        ASSERT_TRUE(constant.has_value());
        ASSERT_VALUE_EQ(*constant, Value(42));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantFromSubPipelineWithoutUnwind) {
    // Without an $unwind we have an array at 'docs'.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 42}}]
        }}
    ])");

    runTest([&] { ASSERT_FALSE(graph->getConstant(nullptr, "docs.b_ssn").has_value()); });
}

TEST_F(PipelineDependencyGraphTest, GetConstantFromSubPipelineWithPreservedEmptyResult) {
    // With preserveNullAndEmptyArrays, we can have a missing field here (normally we just don't
    // produce anything past the $unwind).'docs.b_ssn' may not be 42 after the $unwind.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 42}}]
        }},
        {$unwind: {path: "$docs", preserveNullAndEmptyArrays: true}}
    ])");

    runTest([&] {
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        const auto childConstant = subGraph->getConstant(nullptr, "b_ssn");
        ASSERT_TRUE(childConstant.has_value());
        ASSERT_VALUE_EQ(*childConstant, Value(42));

        ASSERT_FALSE(graph->getConstant(nullptr, "docs.b_ssn").has_value());
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "docs.b_ssn"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetConstantFromSubPipelineUnknownSubField) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$set: {b_ssn: 42}}]
        }},
        {$unwind: "$docs"}
    ])");

    runTest([&] { ASSERT_FALSE(graph->getConstant(nullptr, "docs.unknown").has_value()); });
}

TEST_F(PipelineDependencyGraphTest, IncludeFieldShadowedByObjectConstant) {
    pathArrayness->addPath("a", {}, false);
    pathArrayness->addPath("a.b", {}, false);
    setPipeline(
        "[{$set: {a: {$literal: {b: 7, c: 'x'}}}},"
        " {$project: {'a.b': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b"));
        auto ab = graph->getConstant(nullptr, "a.b");
        ASSERT_TRUE(ab.has_value());
        ASSERT_VALUE_EQ(*ab, Value(7));
    });
}

TEST_F(PipelineDependencyGraphTest, IncludeFieldShadowedByObjectConstantMissingSubpath) {
    pathArrayness->addPath("a", {}, false);
    pathArrayness->addPath("a.x", {}, false);
    setPipeline(
        "[{$set: {a: {$literal: {b: 7}}}},"
        " {$project: {'a.x': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.x"));
        auto ax = graph->getConstant(nullptr, "a.x");
        ASSERT_TRUE(ax.has_value());
        ASSERT_TRUE(ax->missing());
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayDeepScalarShadow) {
    pathArrayness->addPath("a", {}, false);
    pathArrayness->addPath("a.b", {}, false);
    pathArrayness->addPath("a.b.c", {}, false);
    setPipeline("[{$set: {'a.b.c': 1}}]");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c.d"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.b.c.d.e"));
    });
}

// Regression test for SERVER-139165.
TEST_F(PipelineDependencyGraphTest, GetConstantFromObjectOnDottedPath) {
    setPipeline(R"([
        {$project: {_id: 0, a: {$const: {c: 5}}}},
        {$set: {"a.b": 1}}
    ])");
    runTest([&] {
        auto c = graph->getConstant(nullptr, "a.c");
        ASSERT_TRUE(!c || !c->missing()) << "a.c wrongly folded to missing";
    });
}

TEST_F(PipelineDependencyGraphTest, AlivenessFlagsUnreadAddFields) {
    setPipeline("[{$addFields: {foo: 1}}, {$group: {_id: '$bar'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessKeepsAliveAddFields) {
    setPipeline("[{$addFields: {foo: 1}}, {$group: {_id: '$foo'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessPartialAddFields) {
    setPipeline("[{$addFields: {foo: 1, bar: 2}}, {$group: {_id: '$bar'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessUsedInMatchThenDropped) {
    setPipeline("[{$match: {foo: 5}}, {$project: {_id: 1}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessOverwriteMakesEarlierDead) {
    setPipeline("[{$set: {foo: 1}}, {$set: {foo: 2}}, {$group: {_id: '$foo'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameTargetUnreadIsDead) {
    setPipeline("[{$set: {foo: 1}}, {$set: {bar: '$foo'}}, {$group: {_id: '$foo'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[1].get(), "bar"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameTargetAliveKeepsSource) {
    setPipeline("[{$set: {foo: 1}}, {$set: {bar: '$foo'}}, {$group: {_id: '$bar'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessFieldOnlyUsedByDeadFieldIsDead) {
    setPipeline("[{$set: {foo: 1}}, {$set: {bar: '$foo'}}, {$group: {_id: '$baz'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}, {stages[1].get(), "bar"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessThreeStageDeadChain) {
    setPipeline("[{$set: {a: 1}}, {$set: {b: '$a'}}, {$set: {c: '$b'}}, {$group: {_id: '$x'}}]");
    runTest([&] {
        assertDeadFieldsEq(
            {{stages[0].get(), "a"}, {stages[1].get(), "b"}, {stages[2].get(), "c"}});
    });
}

TEST_F(PipelineDependencyGraphTest, AlivenessAliveSiblingKeepsSharedSource) {
    setPipeline("[{$set: {a: 1}}, {$set: {b: '$a', c: '$a'}}, {$group: {_id: '$b'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[1].get(), "c"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessAllDeadSiblingsKillSharedSource) {
    setPipeline("[{$set: {a: 1}}, {$set: {b: '$a', c: '$a'}}, {$group: {_id: '$x'}}]");
    runTest([&] {
        assertDeadFieldsEq(
            {{stages[0].get(), "a"}, {stages[1].get(), "b"}, {stages[1].get(), "c"}});
    });
}

TEST_F(PipelineDependencyGraphTest, AlivenessMultiDepDeadFieldKillsAllDeps) {
    setPipeline("[{$set: {a: 1, b: 2}}, {$set: {c: {$add: ['$a', '$b']}}}, {$group: {_id: '$x'}}]");
    runTest([&] {
        assertDeadFieldsEq(
            {{stages[0].get(), "a"}, {stages[0].get(), "b"}, {stages[1].get(), "c"}});
    });
}

TEST_F(PipelineDependencyGraphTest, AlivenessAliveSiblingDoesNotReviveDeadSiblingSource) {
    setPipeline("[{$set: {a: 1, b: 1}}, {$set: {c: '$a', d: '$b'}}, {$group: {_id: '$c'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "b"}, {stages[1].get(), "d"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessInclusionThenExclusionProjection) {
    setPipeline("[{$project: {a: 1}}, {$project: {a: 0}}, {$group: {_id: '$x'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[1].get(), "a"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessNestedPathDeadChain) {
    setPipeline("[{$set: {'a.b': 1}}, {$set: {c: '$a.b'}}, {$group: {_id: '$x'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "a.b"}, {stages[1].get(), "c"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessInclusionProjectionKeepsUpstreamAlive) {
    setPipeline("[{$set: {foo: '$x'}}, {$project: {foo: 1}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessReplaceRootKeepsUpstreamAlive) {
    setPipeline("[{$set: {foo: 1, user: {a: 1}}}, {$replaceWith: '$user'}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessReplaceRootUnobserved) {
    setPipeline("[{$set: {x: 1}}, {$replaceWith: {a: '$x'}}, {$group: {_id: 1}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "x"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessDeadChainBlockedByNonSingleDocStage) {
    setPipeline("[{$set: {bar: 1}}, {$match: {bar: 5}}, {$set: {x: '$bar'}}, {$group: {_id: 1}}]");
    runTest([&] { assertDeadFieldsEq({{stages[2].get(), "x"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessFinalScopePreservation) {
    // foo survives to the pipeline output, so it is alive even though no stage reads it.
    setPipeline("[{$set: {foo: 1}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessNestedPath) {
    setPipeline("[{$set: {'a.b': 1}}, {$group: {_id: '$x'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "a.b"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessUnsetReported) {
    setPipeline("[{$unset: 'foo'}, {$project: {bar: 1}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessExclusionProjectionReported) {
    setPipeline("[{$project: {foo: 0}}, {$project: {bar: 1}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessUnwindNotReported) {
    setPipeline("[{$unwind: '$arr'}, {$group: {_id: 1}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessGroupIdRenameNotReported) {
    // $group emits the _id rename via kAllExcept, but $group is not a single-document
    // transformation so we do not report its _id as dead even when it's unused.
    setPipeline("[{$group: {_id: '$foo'}}, {$project: {bar: 1}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessReturnsAllDeadAtOnce) {
    // Two independent dead fields in different stages.
    setPipeline("[{$set: {foo: 1}}, {$set: {bar: 2}}, {$group: {_id: '$baz'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "foo"}, {stages[1].get(), "bar"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessSubpipelineNotAnalyzedAtTopLevel) {
    // 'deadInner' is written and then dropped by $group inside the sub-pipeline, but the
    // top-level analysis does not recurse into it.
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "a",
        foreignField: "b",
        as: "docs",
        let: {},
        pipeline: [
            {$set: {deadInner: 1}},
            {$group: {_id: "$other"}}
        ]
    }}])");
    runTest([&] {
        assertDeadFieldsEq({});

        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        auto dead = subGraph->getDeadFields();
        ASSERT_EQ(dead.size(), 1u);
        ASSERT_EQ(dead[0].path.fullPath(), "deadInner");
    });
}

TEST_F(PipelineDependencyGraphTest, AlivenessSubpipelineAliveFieldIsNotReported) {
    // 'extra' survives to the sub-pipeline's final scope, so it is alive in the sub-graph too.
    setPipeline(R"([{$lookup: {
        from: "coll_b",
        localField: "a",
        foreignField: "b",
        as: "docs",
        let: {},
        pipeline: [{$set: {extra: 1}}]
    }}])");
    runTest([&] {
        assertDeadFieldsEq({});
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        ASSERT_EQ(subGraph->getDeadFields().size(), 0u);
    });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameFromBaseCollectionFieldAliveIsNotDead) {
    // Rename whose source is a base-collection field. The target is referenced downstream, so
    // nothing is dead.
    setPipeline("[{$set: {bar: '$foo'}}, {$group: {_id: '$bar'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameFromBaseCollectionFieldUnreadIsDead) {
    // Rename whose source is a base-collection field but the target is never referenced.
    setPipeline("[{$set: {bar: '$foo'}}, {$group: {_id: '$baz'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "bar"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameFromExplicitlyMissingFieldIsNotDead) {
    // After the inclusion projection, every field other than 'x' is known to be missing, so
    // '$z' resolves to the explicitly-missing field. The rename target is referenced downstream and
    // must stay alive.
    setPipeline("[{$project: {x: 1}}, {$set: {y: '$z'}}, {$group: {_id: '$y'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameFromExplicitlyMissingFieldIsDead) {
    // Same as above, but the rename target is unread, so 'y' is reported as dead.
    setPipeline("[{$project: {x: 1}}, {$set: {y: '$z'}}, {$group: {_id: '$x'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[1].get(), "y"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessExpressionWithDepsTargetAlive) {
    // The expression at the rename target references two upstream fields; the target itself is
    // referenced by $group, so nothing is dead.
    setPipeline(
        "[{$set: {a: 1, b: 2}}, {$set: {c: {$add: ['$a', '$b']}}}, "
        "{$group: {_id: '$c'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessExpressionWithDepsTargetDead) {
    // 'a' stays alive via $group; 'b' dies with the dead 'c'.
    setPipeline(
        "[{$set: {a: 1, b: 2}}, {$set: {c: {$add: ['$a', '$b']}}}, "
        "{$group: {_id: '$a'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "b"}, {stages[1].get(), "c"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessExpressionDepsKeepBaseFieldsAlive) {
    pathArrayness->addPath("base", {}, false);
    setPipeline(
        "[{$set: {a: 1}}, {$set: {c: {$add: ['$a', '$base']}}}, "
        "{$group: {_id: '$c'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameOfRenameTargetAliveKeepsChain) {
    // 'b' renames 'a' and then 'c' renames 'b'; 'c' is referenced downstream so the whole chain is
    // alive.
    pathArrayness->addPath("a", {}, false);
    setPipeline("[{$set: {b: '$a'}}, {$set: {c: '$b'}}, {$group: {_id: '$c'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessRenameOfRenameOnlyMiddleAlive) {
    // 'b' renames 'a' and 'c' renames 'b'; only 'b' is referenced downstream, so 'c' is dead but
    // 'b' is alive.
    pathArrayness->addPath("a", {}, false);
    setPipeline("[{$set: {b: '$a'}}, {$set: {c: '$b'}}, {$group: {_id: '$b'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[1].get(), "c"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessThreeLevelNestedPathDead) {
    setPipeline("[{$set: {'a.b.c': 1}}, {$group: {_id: '$x'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "a.b.c"}}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessThreeLevelNestedPathAlive) {
    setPipeline("[{$set: {'a.b.c': 1}}, {$group: {_id: '$a.b.c'}}]");
    runTest([&] { assertDeadFieldsEq({}); });
}

TEST_F(PipelineDependencyGraphTest, AlivenessThreeLevelNestedPathSiblingDead) {
    // 'a.b.c' is referenced, but 'a.b.d' isn't, so the latter is dead.
    setPipeline("[{$set: {'a.b.c': 1, 'a.b.d': 2}}, {$group: {_id: '$a.b.c'}}]");
    runTest([&] { assertDeadFieldsEq({{stages[0].get(), "a.b.d"}}); });
}

void assertOrigin(const FieldOrigin& origin,
                  FieldOriginKind expectedKind,
                  const DocumentSource* expectedSource,
                  const char* expectedName) {
    ASSERT_EQ(origin.kind, expectedKind);
    ASSERT_EQ(origin.modifyingStage.get(), expectedSource);
    if (expectedName) {
        ASSERT_NE(origin.inputField, boost::none);
        ASSERT_EQ(*origin.inputField, std::string(expectedName));
    } else {
        ASSERT_EQ(origin.inputField, boost::none);
    }
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginBaseDocumentPassthrough) {
    setPipeline("[{$match: {x: 1}}]");
    runTest([&] {
        assertOrigin(
            graph->resolveFieldOrigin(nullptr, "a"), FieldOriginKind::kBaseDocument, nullptr, "a");
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginInclusionKeptBaseField) {
    setPipeline("[{$project: {x: 1}}]");
    runTest([&] {
        assertOrigin(
            graph->resolveFieldOrigin(nullptr, "x"), FieldOriginKind::kBaseDocument, nullptr, "x");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "x.x"),
                     FieldOriginKind::kBaseDocument,
                     nullptr,
                     "x.x");
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginSimpleRename) {
    setPipeline("[{$set: {a: '$b'}}]");
    runTest([&] {
        assertOrigin(
            graph->resolveFieldOrigin(nullptr, "a"), FieldOriginKind::kAlias, stages[0].get(), "b");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.x"),
                     FieldOriginKind::kAlias,
                     stages[0].get(),
                     "b.x");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.x.y"),
                     FieldOriginKind::kAlias,
                     stages[0].get(),
                     "b.x.y");
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginDottedRenameWithArrayFreePrefix) {
    pathArrayness->addPath("b", {}, true);
    setPipeline("[{$set: {a: '$b.c'}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kAlias,
                     stages[0].get(),
                     "b.c");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.x"),
                     FieldOriginKind::kAlias,
                     stages[0].get(),
                     "b.c.x");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.x.y"),
                     FieldOriginKind::kAlias,
                     stages[0].get(),
                     "b.c.x.y");
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginDottedRenameWithPossibleArrayPrefix) {
    setPipeline("[{$set: {a: '$b.c'}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.x"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.x.y"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginRenameReachedThroughArrayPrefixIsOther) {
    setPipeline("[{$set: {a: '$b'}}, {$set: {'a.c': '$d'}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.c"),
                     FieldOriginKind::kOther,
                     stages[1].get(),
                     nullptr);
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.c.x"),
                     FieldOriginKind::kOther,
                     stages[1].get(),
                     nullptr);
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.c.x.y"),
                     FieldOriginKind::kOther,
                     stages[1].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginAliasChainResolvesOneHopAtATime) {
    setPipeline("[{$set: {b: '$a'}}, {$set: {c: '$b'}}]");
    runTest([&] {
        auto origin = graph->resolveFieldOrigin(nullptr, "c");
        assertOrigin(origin, FieldOriginKind::kAlias, stages[1].get(), "b");

        origin = graph->resolveFieldOrigin(origin.modifyingStage.get(), *origin.inputField);
        assertOrigin(origin, FieldOriginKind::kAlias, stages[0].get(), "a");

        origin = graph->resolveFieldOrigin(origin.modifyingStage.get(), *origin.inputField);
        assertOrigin(origin, FieldOriginKind::kBaseDocument, nullptr, "a");
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginComputedField) {
    setPipeline("[{$set: {a: {$add: ['$x', 1]}}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginAliasOfComputedFieldIsStillAlias) {
    setPipeline("[{$set: {a: {$add: ['$x', 1]}}}, {$set: {b: '$a'}}]");
    runTest([&] {
        assertOrigin(
            graph->resolveFieldOrigin(nullptr, "b"), FieldOriginKind::kAlias, stages[1].get(), "a");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "b.x"),
                     FieldOriginKind::kAlias,
                     stages[1].get(),
                     "a.x");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a.x"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginDroppedByInclusionProjectionIsOther) {
    setPipeline("[{$project: {b: 1}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginRemovedByExclusionProjectionIsOther) {
    setPipeline("[{$project: {a: 0}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginReplaceRootIsOther) {
    setPipeline("[{$replaceRoot: {newRoot: {a: 1}}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginSubpipelineCrossing) {
    setOptimizedPipeline(
        "[{$lookup: {from: 'coll_b', localField: 'x', foreignField: 'y', as: 'e'}}, "
        " {$unwind: '$e'}]");
    runTest([&] {
        // A path under the embedding crosses into the sub-pipeline with the prefix stripped.
        assertOrigin(graph->resolveFieldOrigin(nullptr, "e.y"),
                     FieldOriginKind::kSubpipeline,
                     stages[0].get(),
                     "y");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "e.y.x"),
                     FieldOriginKind::kSubpipeline,
                     stages[0].get(),
                     "y.x");
        assertOrigin(graph->resolveFieldOrigin(nullptr, "e.y.x.z"),
                     FieldOriginKind::kSubpipeline,
                     stages[0].get(),
                     "y.x.z");
        // Referencing the whole embedded document is not a single collection field.
        assertOrigin(graph->resolveFieldOrigin(nullptr, "e"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginUnwindArrayIndexIsNotSubpipeline) {
    setOptimizedPipeline(
        "[{$lookup: {from: 'coll_b', localField: 'x', foreignField: 'y', as: 'e'}}, "
        " {$unwind: {path: '$e', includeArrayIndex: 'idx'}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "idx.y"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
        assertOrigin(graph->resolveFieldOrigin(nullptr, "e.y"),
                     FieldOriginKind::kSubpipeline,
                     stages[0].get(),
                     "y");
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginUnwindIndexOverwritesAsIsOther) {
    setOptimizedPipeline(
        "[{$lookup: {from: 'coll_b', localField: 'x', foreignField: 'y', as: 'e'}}, "
        " {$unwind: {path: '$e', includeArrayIndex: 'e'}}]");
    runTest([&] {
        // includeArrayIndex overlapping with the unwind path is not handled.
        assertOrigin(graph->resolveFieldOrigin(nullptr, "e.y"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginUnwindIndexNestedUnderAsIsOther) {
    setOptimizedPipeline(
        "[{$lookup: {from: 'coll_b', localField: 'x', foreignField: 'y', as: 'e'}}, "
        " {$unwind: {path: '$e', includeArrayIndex: 'e.idx'}}]");
    runTest([&] {
        // includeArrayIndex overlapping with the unwind path is not handled.
        assertOrigin(graph->resolveFieldOrigin(nullptr, "e.y"),
                     FieldOriginKind::kOther,
                     stages[0].get(),
                     nullptr);
    });
}

TEST_F(PipelineDependencyGraphTest, ResolveFieldOriginAliasThenSubpipeline) {
    setOptimizedPipeline(
        "[{$lookup: {from: 'coll_b', localField: 'x', foreignField: 'y', as: 'e'}}, "
        " {$unwind: '$e'}, "
        " {$set: {f: '$e.y'}}]");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "f"),
                     FieldOriginKind::kAlias,
                     stages[1].get(),
                     "e.y");
        assertOrigin(graph->resolveFieldOrigin(stages[1].get(), "e.y"),
                     FieldOriginKind::kSubpipeline,
                     stages[0].get(),
                     "y");
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasProject) {
    setPipeline("[{$project: {a: '$b'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), FieldPath("a"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.x"), FieldPath("a.x"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.x.y"), FieldPath("a.x.y"));
        // A collection field that is not aliased has no visible alias.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "c"), boost::none);
        // The alias name itself is not a collection field.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "a"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasSet) {
    setPipeline("[{$set: {a: '$b'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), FieldPath("a"));
        // A collection field that is not aliased has no visible alias.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "c"), boost::none);
        // The alias name itself is not a collection field.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "a"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasDottedSourceMaybeArrayPrefix) {
    setPipeline("[{$set: {a: '$b.c'}}]");
    runTest([&] {
        // Cannot resolve anything here, since 'b' might be array, therefore 'a' is not necessarily
        // a value-preserving alias.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.c"), boost::none);
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.c.x"), boost::none);
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasDottedSourceArrayFreePrefix) {
    pathArrayness->addPath("b", {}, true);
    setPipeline("[{$set: {a: '$b.c'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.c"), FieldPath("a"));
        // A sub-path of the aliased collection path resolves through the prefix alias.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.c.x"), FieldPath("a.x"));
        // 'b' is only a prefix of the aliased path, not itself aliased, so it has no visible alias.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasVisiblePrefixMaybeArray) {
    // 'b' is provably not an array, so the rename source is clean. But the visible alias 'a.q'
    // sits under 'a', which might be an array, so reading 'a.q' would require array traversal and
    // 'a.q' is not a value-preserving alias.
    pathArrayness->addPath("b", {}, true);
    setPipeline("[{$set: {'a.q': '$b'}}]");
    runTest([&] { ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none); });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasVisiblePrefixArrayFree) {
    // Both 'b' (rename source) and 'a' (visible prefix) are provably not arrays, so the nested
    // alias 'a.q' is a value-preserving alias of 'b'.
    pathArrayness->addPath("b", {}, true);
    pathArrayness->addPath("a", {}, true);
    setPipeline("[{$set: {'a.q': '$b'}}]");
    runTest([&] { ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), FieldPath("a.q")); });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasNestedTieBreakMaybeArrayPrefix) {
    // Same pipeline as GetBaseDocumentFieldAliasNestedTieBreak, but without arrayness info the
    // visible prefixes 'z' and 'y' might be arrays, so neither nested alias is reachable.
    setPipeline("[{$set: {'z.a': '$x', 'y.b.c': '$x'}}]");
    runTest([&] { ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "x"), boost::none); });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasOverwrittenIsNotVisibleAtEnd) {
    setPipeline("[{$project: {a: '$b'}}, {$set: {a: 1}}]");
    runTest([&] {
        // At the end of the pipeline the alias is overwritten by the computed field.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none);
        // But it is still visible at the input of the shadowing stage.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(stages[1].get(), "b"), FieldPath("a"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasShadowedIsNotVisibleAtEnd) {
    setPipeline("[{$project: {a: '$b'}}, {$set: {'a.x': 1}}]");
    runTest([&] {
        // At the end of the pipeline the alias is shadowed by the computed field.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none);
        // But it is still visible at the input of the shadowing stage.
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(stages[1].get(), "b"), FieldPath("a"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasEmptyPipeline) {
    setPipeline("[]");
    runTest([&] { ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none); });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasTieBreaksLexicographically) {
    // Three top-level aliases of 'x'; all have one component, so the lexicographically-first wins.
    setPipeline("[{$set: {d: '$x', c: '$x', e: '$x'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "x"), FieldPath("c"));
        ASSERT_EQ(graph->getAllBaseDocumentFieldAliases_forTest(nullptr, "x"),
                  OrderedPathSet({"c", "d", "e"}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasPrefersFewerComponents) {
    // A top-level alias 'z' (1 component) is preferred over the nested alias 'a.c' (2).
    pathArrayness->addPath("a", {}, true);
    setPipeline("[{$set: {'a.c': '$x', z: '$x'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "x"), FieldPath("z"));
        ASSERT_EQ(graph->getAllBaseDocumentFieldAliases_forTest(nullptr, "x"),
                  OrderedPathSet({"a.c", "z"}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasPrefersFewerComponentsTwoThree) {
    pathArrayness->addPath("a.b", {}, true);
    pathArrayness->addPath("z", {}, true);
    setPipeline("[{$set: {'a.b.c': '$x', 'z.w': '$x'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "x"), FieldPath("z.w"));
        ASSERT_EQ(graph->getAllBaseDocumentFieldAliases_forTest(nullptr, "x"),
                  OrderedPathSet({"a.b.c", "z.w"}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasNestedTieBreak) {
    // Only nested aliases exist: the shallower 'z.a' (2 components) beats 'y.b.c' (3).
    // The visible prefixes must be provably non-array for the nested aliases to be reachable.
    pathArrayness->addPath("z", {}, true);
    pathArrayness->addPath("y", {}, true);
    pathArrayness->addPath("y.b", {}, true);
    setPipeline("[{$set: {'z.a': '$x', 'y.b.c': '$x'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "x"), FieldPath("z.a"));
        ASSERT_EQ(graph->getAllBaseDocumentFieldAliases_forTest(nullptr, "x"),
                  OrderedPathSet({"y.b.c", "z.a"}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasPrefixThroughNestedField) {
    // The visible prefix 'p' must be provably non-array for the nested alias 'p.q' to be reachable.
    pathArrayness->addPath("p", {}, true);
    setPipeline("[{$set: {'p.q': '$b'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), FieldPath("p.q"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.x"), FieldPath("p.q.x"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasPrefersShorterCandidateOverPrefix) {
    // 'p' aliases 'b.x' exactly (1 component); 'a' aliases 'b', reaching 'b.x' as 'a.x' (2).
    // The shorter candidate 'p' wins. 'b' must be non-array so the dotted source 'b.x' resolves.
    pathArrayness->addPath("b", {}, true);
    setPipeline("[{$set: {a: '$b', p: '$b.x'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.x"), FieldPath("p"));
        ASSERT_EQ(graph->getAllBaseDocumentFieldAliases_forTest(nullptr, "b.x"),
                  OrderedPathSet({"a.x", "p"}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasChainedProjectsRenameSurvives) {
    setPipeline(
        "[{$project: {a: 1, b: 'string', renamed: '$c'}}, "
        " {$project: {b: '$a', renamed: 1}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "a"), FieldPath("b"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "c"), FieldPath("renamed"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none);
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "renamed"), boost::none);
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "otherField"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasInclusionProjectWithComputedField) {
    setPipeline("[{$project: {x: '$a', y: {$add: ['$b', 1]}, z: '$c'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "a"), FieldPath("x"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "c"), FieldPath("z"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasExclusionProjectPreservesRename) {
    setPipeline("[{$set: {renamed: '$c'}}, {$project: {c: 0}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "c"), FieldPath("renamed"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "renamed"), boost::none);
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "otherField"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasExclusionThenRenameOfPassthrough) {
    setPipeline("[{$project: {a: 0}}, {$set: {c: '$b'}}]");
    runTest([&] {
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b"), FieldPath("c"));
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "a"), boost::none);
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "c"), boost::none);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasSubPipelineProjectionRename) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {x: 1}}, {$project: {"obj.obj.b": "$b"}}]
        }},
        {$unwind: "$docs"}
    ])");

    auto secondary = std::make_shared<PathArrayness>();
    secondary->addPath(FieldPath("obj"), {}, true);
    secondary->addPath(FieldPath("obj.obj"), {}, true);
    auto subExpCtx = stages[0]->getSubpipelineExpCtx();
    pipeline->getContext()->setPathArraynessForNss(subExpCtx->getNamespaceString(), secondary);
    graph->recompute_forTest();

    runTest([&] {
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        auto subGraphEntry = stages[0]->getSubPipeline()->front();
        ASSERT_FALSE(subGraph->canPathBeArray(subGraphEntry.get(), "obj"));
        ASSERT_FALSE(subGraph->canPathBeArray(subGraphEntry.get(), "obj.obj"));
        ASSERT_FALSE(subGraph->canPathBeArray(nullptr, "obj"));
        ASSERT_FALSE(subGraph->canPathBeArray(nullptr, "obj.obj"));
        ASSERT_EQ(subGraph->getBaseDocumentFieldAlias(nullptr, "b"), FieldPath("obj.obj.b"));
    });
}

/**
 * Verify that the type APIs carry the arrayness inferences available without type inference, but
 * nothing more, when the feature flag is disabled.
 */
TEST_F(PipelineDependencyGraphTest, GetTypeWhenTypeInferenceFeatureFlagIsOff) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", false};
    setPipeline(R"([
        {$set: {a: 1, b: "$c"}},
        {$match: {c: {$not: {$type: 'array'}}}}
    ])");

    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "~array");
        ASSERT_EQ(graph->getPathType(nullptr, "a").toDebugString(), "~array");

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "b"));
        ASSERT_EQ(graph->getType_forTest(nullptr, "b").toDebugString(), "any");
        ASSERT_EQ(graph->getPathType(nullptr, "b").toDebugString(), "any");

        ASSERT_TRUE(graph->canPathBeArray(nullptr, "c"));
        ASSERT_EQ(graph->getType_forTest(nullptr, "c").toDebugString(), "any");
        ASSERT_EQ(graph->getPathType(nullptr, "c").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeAfterUnionWith) {
    setPipeline(R"([
        {$match: {x: {$not: {$type: 'array'}}}},
        {$unionWith: {
            coll: "coll_c",
            pipeline: [{$match: {x: {$not: {$type: 'array'}}}}]
        }}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(stages[0].get(), "x").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(stages[1].get(), "x").toDebugString(), "~array");
        auto* subGraph = graph->getSubpipelineGraph(stages[1].get());
        ASSERT_TRUE(subGraph);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "x").toDebugString(), "~array");
        // In theory, we could union the types from both branches, but this is currently not
        // supported.
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "any");
    });
}


TEST_F(PipelineDependencyGraphTest, GetTypeAfterLookupOnUnrelatedField) {
    // Similar to the above in the sense that we are dealing with a subpipeline. However in this
    // case, the subpipeline only affects 'docs.*', so we can keep the narrowed type on 'x'.
    setPipeline(R"([
        {$match: {x: {$not: {$type: 'array'}}}},
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {x: {$not: {$type: 'array'}}}}]
        }}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "~array");
        // For now, don't propagate type information from the subpipeline to the top-level pipeline.
        ASSERT_EQ(graph->getType_forTest(nullptr, "docs.x").toDebugString(), "any");
        auto* subGraph = graph->getSubpipelineGraph(stages[1].get());
        ASSERT_TRUE(subGraph);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "x").toDebugString(), "~array");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipeline) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: "number"}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }},
        {$unwind: "$docs"}
    ])");

    runTest([&] {
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        const auto expectedType = subGraph->getType_forTest(nullptr, "b_ssn");
        ASSERT_EQ(expectedType.toDebugString(), "number");

        const auto type = graph->getType_forTest(nullptr, "docs.b_ssn");
        ASSERT_EQ(type.toDebugString(), expectedType.toDebugString());
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipelineWithDottedAsPath) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs.x",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: "number"}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }},
        {$unwind: "$docs.x"}
    ])");

    runTest([&] {
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        const auto subGraphType = subGraph->getType_forTest(nullptr, "b_ssn");
        ASSERT_EQ(subGraphType.toDebugString(), "number");

        const auto type = graph->getType_forTest(nullptr, "docs.x.b_ssn");
        ASSERT_EQ(type.toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipelineWithoutUnwind) {
    // Without $unwind, we just get an array and arrays are opaque.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: "number"}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }}
    ])");

    runTest([&] {
        const auto type = graph->getType_forTest(nullptr, "docs.b_ssn");
        ASSERT_EQ(type.toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipelineWithOuterMatch) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: ["number", "string"]}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }},
        {$unwind: {path: "$docs", includeArrayIndex: "docsIndex"}},
        {$match: {"docs.b_ssn": {$type: "number"}}}
    ])");

    ASSERT_EQ(stages.size(), 2U);
    runTest([&] {
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "b_ssn").toDebugString(), "number|string");

        const auto type = graph->getType_forTest(nullptr, "docs.b_ssn");
        ASSERT_EQ(type.toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipelineWithPreservedEmptyResult) {
    // With preserveNullAndEmptyArrays, we can have a missing field here (normally we just don't
    // produce anything past the $unwind). 'docs.b_ssn' may not be 'number'.
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: "number"}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }},
        {$unwind: {path: "$docs", preserveNullAndEmptyArrays: true}}
    ])");

    runTest([&] {
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "b_ssn").toDebugString(), "number");

        const auto type = graph->getType_forTest(nullptr, "docs.b_ssn");
        ASSERT_EQ(type.toDebugString(), "missing|number");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipelineWithIndexOverwrite) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: "number"}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }},
        {$unwind: {path: "$docs", includeArrayIndex: "docs"}}
    ])");

    runTest([&] {
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "b_ssn").toDebugString(), "number");

        const auto type = graph->getType_forTest(nullptr, "docs.b_ssn");
        ASSERT_EQ(type.toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipelineIndexUnderUnwindPath) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: "number"}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }},
        {$unwind: {path: "$docs", includeArrayIndex: "docs.idx"}}
    ])");

    runTest([&] {
        const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "b_ssn").toDebugString(), "number");

        const auto type = graph->getType_forTest(nullptr, "docs.b_ssn");
        // includeArrayIndex overlapping with the unwind path is not handled.
        ASSERT_EQ(type.toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFromSubPipelineUnknownSubField) {
    setOptimizedPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {$and: [
                {b_ssn: {$type: "number"}},
                {b_ssn: {$not: {$type: "array"}}}
            ]}}]
        }},
        {$unwind: "$docs"}
    ])");

    runTest([&] {
        const auto type = graph->getType_forTest(nullptr, "docs.unknown");
        ASSERT_EQ(type.toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicate) {
    setPipeline(R"([
        {$match: {x: {$type: 'double'}}},
        {$match: {x: {$not: {$type: 'array'}}}}
    ])");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(stages[0].get(), "x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicateOnDottedPath) {
    setPipeline(R"([
        {$match: {'x': {$not: {$type: 'array'}}}},
        {$match: {'x.y': {$not: {$type: 'array'}}}}
    ])");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(stages[0].get(), "x"));
        ASSERT_TRUE(graph->canPathBeArray(stages[0].get(), "x.y"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicateAfterRename) {
    setPipeline(R"([
        {$set: {x: '$y'}},
        {$match: {x: {$not: {$type: 'array'}}}}
    ])");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicateBeforeRename) {
    setPipeline(R"([
        {$match: {y: {$not: {$type: 'array'}}}},
        {$set: {x: '$y'}}
    ])");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "y"));
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "y"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicateBeforeTransitiveRename) {
    setPipeline(R"([
        {$set: {y: '$z'}},
        {$match: {y: {$not: {$type: 'array'}}}},
        {$set: {x: '$y'}}
    ])");
    runTest([&] {
        ASSERT_TRUE(graph->canPathBeArray(stages[1].get(), "y"));
        ASSERT_FALSE(graph->canPathBeArray(stages[2].get(), "y"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicateBeforeDottedRename) {
    setPipeline(R"([
        {$match: {y: {$not: {$type: 'array'}}}},
        {$match: {'y.z': {$not: {$type: 'array'}}}},
        {$set: {x: '$y.z'}}
    ])");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[2].get(), "y.z"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicateBeforeDottedModification) {
    setPipeline(R"([
        {$match: {y: {$not: {$type: 'array'}}}},
        {$set: {'y.z': 7}}
    ])");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "y"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "y"));
        auto yz = graph->getConstant(nullptr, "y.z");
        ASSERT_TRUE(yz.has_value());
        ASSERT_VALUE_EQ(*yz, Value(7));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayNotArrayTypePredicateBeforeDottedInclusion) {
    setPipeline(R"([
        {$match: {y: {$not: {$type: 'array'}}}},
        {$project: {'y.z': 1}}
    ])");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(stages[1].get(), "y"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "y"));
    });
}

TEST_F(PipelineDependencyGraphTest, NotArrayTypePredicatePreservesSiblingOfLookupDottedAs) {
    setPipeline(R"([
        {$match: {a: {$not: {$type: 'array'}}}},
        {$lookup: {from: "coll_b", as: "a.b", pipeline: []}}
    ])");
    runTest([&] {
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.c"), nullptr);
        ASSERT_EQUALS(graph->getPrevModifyingStage(nullptr, "a.b"), stages[1]);
    });
}

TEST_F(PipelineDependencyGraphTest, GetBaseDocumentFieldAliasDottedSourceNotArrayTypePredicate) {
    setPipeline(R"([
        {$match: {b: {$not: {$type: 'array'}}}},
        {$set: {a: '$b.c'}}
    ])");
    runTest([&] {
        assertOrigin(graph->resolveFieldOrigin(nullptr, "a"),
                     FieldOriginKind::kAlias,
                     stages[1].get(),
                     "b.c");
        ASSERT_EQ(graph->getBaseDocumentFieldAlias(nullptr, "b.c"), FieldPath("a"));
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayIgnoresTypeWhenFeatureFlagDisabled) {
    // Test the behaviour when type inference is disabled.
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", false};
    setPipeline("[{$match: {x: {$not: {$type: 'array'}}}}]");
    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "x")); });
}

TEST_F(PipelineDependencyGraphTest, PipelineTypeInferenceKnobAppliesToSubpipelines) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    unittest::ServerParameterGuard knobGuard{"internalEnablePipelineTypeInference", false};
    setPipeline(R"([
        {$lookup: {
            from: "coll_b",
            as: "docs",
            pipeline: [{$match: {x: {$not: {$type: 'array'}}}}]
        }}
    ])");
    runTest([&] {
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_TRUE(subGraph);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "x").toDebugString(), "any");
        ASSERT_TRUE(subGraph->canPathBeArray(nullptr, "x"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOnlyUsesPathArraynessWhenTypeInferenceDisabled) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    unittest::ServerParameterGuard schemaKnob{"internalEnableSchemaTypeInference", false};
    unittest::ServerParameterGuard pipelineKnob{"internalEnablePipelineTypeInference", false};
    pathArrayness->addPath("y", {}, true);
    setSchemaTypeFromMatch("{x: {$_internalSchemaType: 'string'}}");
    setPipeline("[{$match: {x: {$not: {$type: 'array'}}}}]");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "any");
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "x"));
        // PathArrayness is still encoded in the type.
        ASSERT_EQ(graph->getType_forTest(nullptr, "y").toDebugString(), "~array");
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "y"));
    });
    ASSERT_FALSE(expCtx->hasUsedSchemaTypeInfo());
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayWithTypePredicateMatchingArrayElements) {
    setPipeline("[{$match: {x: {$type: 'double'}}}]");
    runTest([&] { ASSERT_TRUE(graph->canPathBeArray(nullptr, "x")); });
}

TEST_F(PipelineDependencyGraphTest, GetTypeSkipsPredicatesOnUnrelatedPaths) {
    setPipeline(R"([
        {$match: {'x.y': {$exists: true}, z: {$exists: true}}},
        {$match: {z: {$exists: false}}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(),
                  "{y: ~missing, ...}|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "~missing");
        ASSERT_EQ(graph->getType_forTest(nullptr, "z").toDebugString(), "never");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeSkipsExprPredicatesOnUnrelatedPaths) {
    setPipeline(R"([
        {$match: {$expr: {$and: [{$eq: ['$x.y', 1]}, {$eq: ['$z', 1]}]}}},
        {$match: {$expr: {$eq: ['$z', 'str']}}}
    ])");
    runTest([&] {
        // There is a contradiction on 'z', which we shouldn't detect if we're only interested in
        // the type of 'x'.
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "{y: number(S), ...}");
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
        ASSERT_EQ(graph->getType_forTest(nullptr, "z").toDebugString(), "never");
    });
}

TEST_F(PipelineDependencyGraphTest, CanPathBeArrayAfterRenameConsidersSubpathPredicates) {
    setPipeline(R"([
        {$match: {x: {$not: {$type: 'array'}}, 'x.y': {$not: {$type: 'array'}}}},
        {$set: {w: '$x'}}
    ])");
    runTest([&] {
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "w"));
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "w.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeSkipsMatchOnUnrelatedDeclaredField) {
    setPipeline(R"([
        {$project: {x: '$b', y: '$c'}},
        {$match: {x: {$not: {$type: 'array'}}}},
        {$match: {y: {$type: 'number'}}},
        {$match: {$expr: {$eq: ['$$ROOT', {x: 1}]}}},
        {$match: {z: {$type: 'string'}}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "x"),
                  (Stages{stages[1].get(), stages[3].get()}));
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "y"),
                  (Stages{stages[2].get(), stages[3].get()}));
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "z"),
                  (Stages{stages[3].get(), stages[4].get()}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfDottedPathConsidersMatchesOnPrefix) {
    setPipeline(R"([
        {$set: {x: '$b', y: '$c'}},
        {$match: {x: {$not: {$type: 'array'}}}},
        {$match: {y: {$type: 'number'}}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "x.a"),
                  (Stages{stages[1].get()}));
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "y.a.b"),
                  (Stages{stages[2].get()}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeConsidersMatchesOnPathAndItsPrefixes) {
    setPipeline(R"([
        {$set: {'x.y.z': '$a'}},
        {$match: {'x.y.z': {$type: 'number'}}},
        {$match: {'x.y': {$type: 'object'}}},
        {$match: {x: {$type: 'object'}}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "x.y.z"),
                  (Stages{stages[1].get(), stages[2].get(), stages[3].get()}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeSkipsMatchesOnSubpathsAndSiblings) {
    setPipeline(R"([
        {$set: {'x.y': '$a', 'x.z': '$b'}},
        {$match: {'x.y': {$type: 'number'}}},
        {$match: {'x.z': {$type: 'number'}}},
        {$match: {x: {$type: 'object'}}}
    ])");
    runTest([&] {
        // In reality, all three $match stages can help us narrow down the type of 'x'.
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "x"),
                  (Stages{stages[3].get()}));
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "x.y"),
                  (Stages{stages[1].get(), stages[3].get()}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeConsidersMatchesOnIndexedPaths) {
    setPipeline(R"([
        {$set: {'x.y': '$a', w: '$b'}},
        {$match: {'x.0.y': {$type: 'number'}}},
        {$match: {'x.0': {$type: 'number'}}},
        {$match: {'w.0': {$type: 'number'}}}
    ])");
    runTest([&] {
        // A $match on a path with an array index depends on the prefix before the index, i.e. 'x'.
        for (auto&& path : {"x", "x.y", "x.0", "x.0.y"}) {
            ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, path),
                      (Stages{stages[1].get(), stages[2].get()}))
                << path;
        }
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeDoesNotSkipMatchesOnOtherBaseDocumentFields) {
    setPipeline(R"([
        {$match: {x: {$not: {$type: 'array'}}}},
        {$match: {y: {$type: 'number'}}}
    ])");
    runTest([&] {
        // TODO(SERVER-135643): Base document fields are not represented in the graph as Field
        // nodes, so we currently can't tell which stages depend on which base document fields.
        ASSERT_EQ(graph->getPossiblyNarrowingStages_forTest(nullptr, "x"),
                  (Stages{stages[0].get(), stages[1].get()}));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeUsesKnownMissingMetadata) {
    setPipeline("[{$project: {a: 1}}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "b").toDebugString(), "missing");
}

TEST_F(PipelineDependencyGraphTest, GetTypeKeepsUnknownRootField) {
    setPipeline("[{$replaceWith: '$a'}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "b").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, GetTypeUsesRemovedFieldMetadata) {
    setPipeline("[{$unset: 'a'}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "missing");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "missing");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, GetTypeUsesConstantMetadata) {
    setPipeline("[{$set: {a: 'str'}}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "string(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "missing");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfNestedConstantField) {
    setPipeline("[{$set: {a: {$literal: {b: {c: 'str'}}}}}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "{b: {c: string(S)}}");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "{c: string(S)}");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.c").toDebugString(), "string(S)");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSubpathThroughConstantArray) {
    setPipeline("[{$set: {a: {$literal: [{b: 42}]}}}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "array(S)");
}

TEST_F(PipelineDependencyGraphTest, GetTypeFlowsThroughRename) {
    setPipeline(R"([
        {$match: {$and: [{x: {$type: 'number'}}, {x: {$not: {$type: 'array'}}}]}},
        {$set: {a: '$x'}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(stages[1].get(), "a").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeFlowsThroughTransitiveRenameAndMatch) {
    setPipeline(R"([
        {$match: {x: {$type: 'number'}}},
        {$set: {a: '$x'}},
        {$match: {a: {$not: {$type: 'array'}}}},
        {$set: {b: '$a'}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "number");
        ASSERT_EQ(graph->getType_forTest(nullptr, "b").toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSubpathFlowsThroughRename) {
    setPipeline(R"([
        {$match: {x: {$not: {$type: 'array'}}, 'x.y': {$not: {$type: 'array'}}}},
        {$set: {a: '$x'}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.y").toDebugString(), "~array");
        ASSERT_FALSE(graph->canPathBeArray(nullptr, "a.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeAfterInclusionProjectionWithMissingPrefix) {
    setPipeline(R"([
        {$set: {p: 1}},
        {$project: {'p.a': 1}},
        {$match: {p: {$exists: false}}}
    ])");
    // The $project removes the 'p' from the document, but declares 'p' with 'a' embedded field in
    // the graph. Therefore, the types here are missing and the 'p' is not existent.
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(stages.back().get(), "p").toDebugString(), "missing");
        ASSERT_EQ(graph->getType_forTest(stages.back().get(), "p.a").toDebugString(), "missing");
        ASSERT_EQ(graph->getType_forTest(nullptr, "p").toDebugString(), "missing");
        ASSERT_EQ(graph->getType_forTest(nullptr, "p.a").toDebugString(), "missing");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeAfterInclusionRenameWithMissingPrefix) {
    setPipeline(R"([
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$set: {p: 1}},
        {$project: {'p.a': '$x'}},
        {$match: {p: {$exists: false}}}
    ])");
    // The $project here will always create an object over the scalar 'p', and 'p' cannot be
    // missing, unlike with inclusion.
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(stages.back().get(), "p").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(stages.back().get(), "p.a").toDebugString(), "number");
        ASSERT_EQ(graph->getType_forTest(nullptr, "p").toDebugString(), "never");
        ASSERT_EQ(graph->getType_forTest(nullptr, "p.a").toDebugString(), "never");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeIgnoresRenameTypeUnderPossiblyArrayPrefix) {
    setPipeline(R"([
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$project: {'p.a': '$x'}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(stages[1].get(), "x").toDebugString(), "number");
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "missing");
        ASSERT_EQ(graph->getType_forTest(nullptr, "p").toDebugString(), "object(S)|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "p.a").toDebugString(), "number|array(S)");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeIgnoresRenameTypeUnderNonArrayPrefix) {
    setPipeline(R"([
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$project: {'p.a': '$x'}},
        {$match: {p: {$not: {$_internalSchemaType: 'array'}}}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "p").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "p.a").toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeRenameUnderObjectPrefix) {
    setPipeline(R"([
        {$match: {p: {$_internalSchemaType: 'object'}}},
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$project: {'p.a': '$x'}}
    ])");
    runTest([&] { ASSERT_EQ(graph->getType_forTest(nullptr, "p.a").toDebugString(), "number"); });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfDottedPathThroughPossibleArray) {
    setPipeline(R"([{$match: {x: {$type: 'number'}}}])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "number|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "missing|array(S)");
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "x.y"));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSubpathUnderScalarPrefix) {
    setPipeline(R"([
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$project: {'x.y': 0}}
    ])");
    // The exclusion $project does nothing, since there is no 'x.y' path to remove.
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "number");
        ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "missing");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfInvalidFieldPathIsAny) {
    setPipeline(R"([{$match: {x: {$type: 'number'}}}])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x.").toDebugString(), "any");
        ASSERT_TRUE(graph->canPathBeArray(nullptr, "x."));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfGroupKeyRenameOfMissingField) {
    setPipeline(R"([
        {$match: {x: {$exists: false}}},
        {$group: {_id: '$x'}}
    ])");
    // $group turns a missing key into null, so types do not flow through it.
    runTest([&] { ASSERT_EQ(graph->getType_forTest(nullptr, "_id").toDebugString(), "any"); });
}

TEST_F(PipelineDependencyGraphTest, GetTypeRenameOfNever) {
    setPipeline(R"([
        {$match: {x: {$_internalSchemaType: 'string'}}},
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$set: {'a.b.c': '$x', 'y': '$x'}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "never");
        ASSERT_EQ(graph->getType_forTest(nullptr, "y").toDebugString(), "never");
        // 'a.b.c' cannot be missing here.
        // The arrayness of 'a' is inferred without the predicates on 'x', so 'a' may be an array.
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.c").toDebugString(), "array(S)");
    });
}

TEST_F(PipelineDependencyGraphTest, TypeOfSuffixPathAfterRename) {
    setPipeline(R"([
        {$match: {$and: [
            {x: {$not: {$type: 'array'}}},
            {'x.y': {$not: {$type: 'array'}}},
            {'x.y': {$type: 'number'}}
        ]}},
        {$set: {'a.b': '$x'}}
    ])");
    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "{y: number, ...}");
        // 'a' can be an array or an object with field 'b'.
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
        // The rename target 'a.b' can be an array(S), since the prefix 'a' could have been!
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(),
                  "{y: number, ...}|array(S)");
        // Tricky: getType_forTest uses ExpressionFieldPath semantics, so indeed, $a.b.y will
        // produce only these types.
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.y").toDebugString(), "number|array(S)");
        // getPathType must return 'any' here, since we don't
        // know how the caller will want to traverse the array that would be 'a.b'. A $match
        // expression would see the elements inside the array which could be of any type (since
        // arrays are opaque), e.g. for input {a: {b: [{y: 1}, {y: "string"}]}}, "$a.b" cannot
        // produce "string", but a $match on that path will match on the string too!
        ASSERT_EQ(graph->getPathType(nullptr, "a.b.y").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeIntersectsBaseFieldWithArrayness) {
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("x" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    setPipeline("[{$match: {x: {$type: 'number'}}}]");
    runTest([&] {
        auto type = graph->getType_forTest(nullptr, "x");
        ASSERT_EQ(type.toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeCombinesSchemaAndPathArrayness) {
    // Setup: x.y non-array from path arrayness, but string|array(S) from schema.
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("x.y" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    setSchemaTypeFromMatch("{x: {$_internalSchemaType: 'object'}, 'x.y': {$type: 'string'}}");
    setPipeline("[]");

    const auto type = graph->getType_forTest(nullptr, "x.y");
    ASSERT_EQ(type.toDebugString(), "string");
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
    ASSERT_FALSE(expCtx->nonArrayPathsForNss(expCtx->getNamespaceString()).empty());
}

TEST_F(PipelineDependencyGraphTest, GetTypeDoesNotUsePathArraynessWhenNotNeeded) {
    // Debug verification reads index metadata even when schema information is sufficient.
    auto verifyGuard = suppressTypeAndArraynessConsistencyVerification();
    // Setup: x is non-array from schema, so the PathArrayness is not needed.
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("x" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    setSchemaTypeFromMatch("{x: {$not: {$type: 'array'}}}");
    setPipeline("[]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "~array");
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
    ASSERT_TRUE(expCtx->nonArrayPathsForNss(expCtx->getNamespaceString()).empty());
}

TEST_F(PipelineDependencyGraphTest, GetTypeIntersectsMatchesAndSchema) {
    // Setup: x is 'missing|string' from schema.
    // And x is also matched as string|array(S) from $match in pipeline.
    setSchemaTypeFromMatch("{$or: [{x: {$_internalSchemaType: 'string'}}, {x: {$exists: false}}]}");
    setPipeline("[{$match: {x: {$type: 'string'}}}]");

    ASSERT_EQ(graph->getType_forTest(stages.at(0).get(), "x").toDebugString(), "missing|string");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "string");
    ASSERT_TRUE(expCtx->nonArrayPathsForNss(expCtx->getNamespaceString()).empty());
}

TEST_F(PipelineDependencyGraphTest, GetTypeAfterProjectedBase) {
    setSchemaTypeFromMatch(
        R"({
            x: {$not: {$type: 'array'}},
            'x.y': {$not: {$type: 'array'}},
            'x.y.z': {$type: 'number'}
        })");
    setPipeline("[{$project: {'x.y': 1}}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "{z: number|array(S), ...}");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSubpathAfterProjectedBase) {
    setSchemaTypeFromMatch(
        R"({
            x: {$not: {$type: 'array'}},
            'x.y': {$not: {$type: 'array'}},
            'x.y.z': {$type: 'number'}
        })");
    setPipeline("[{$project: {'x.y': 1}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y.z").toDebugString(), "number|array(S)");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSiblingOfSetPathUsesSchema) {
    setSchemaTypeFromMatch(
        R"({
            x: {$not: {$type: 'array'}},
            'x.foo': {$type: 'number'}
        })");
    setPipeline("[{$set: {'x.y': 'str'}}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x.foo").toDebugString(), "number|array(S)");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSiblingOfSetPathUsesPathArrayness) {
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("x.foo" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    setPipeline("[{$set: {'x.y': 'str'}}]");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x.foo").toDebugString(), "~array");
}

TEST_F(PipelineDependencyGraphTest, GetTypeIntersectsSchemaAndMatch) {
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("x.y" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    setSchemaTypeFromMatch(
        "{x: {$_internalSchemaType: 'object'}, $or: [{'x.y': {$type: 'string'}}, {'x.y': {$exists: "
        "false}}]}");
    setPipeline("[{$match: {'x.y': {$type: 'string'}}}]");

    ASSERT_EQ(graph->getType_forTest(stages.at(0).get(), "x.y").toDebugString(), "missing|string");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "string");
    ASSERT_FALSE(expCtx->nonArrayPathsForNss(expCtx->getNamespaceString()).empty());
}

TEST_F(PipelineDependencyGraphTest, SubPipelineUsesSecondaryCollSchemaType) {
    setSchemaType(Type::object({{"x", Type(BSONType::numberInt, Extent::kAll)}}, Open::kYes));
    setPipeline(R"([{$lookup: {from: "coll_b", as: "docs", pipeline: []}}])");

    const auto secondaryNss = stages[0]->getSubpipelineExpCtx()->getNamespaceString();
    expCtx->setSchemaTypeInfoForNss(
        secondaryNss,
        std::make_shared<SchemaTypeInfo>(
            Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kYes)));
    graph->recompute_forTest();

    runTest([&] {
        auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
        ASSERT_NOT_EQUALS(subGraph, nullptr);
        ASSERT_EQ(subGraph->getType_forTest(nullptr, "x").toDebugString(), "string");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfUnmatchedSuffixUsesPathArrayness) {
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("x.y" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    setPipeline("[]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "~array");
    ASSERT_FALSE(expCtx->nonArrayPathsForNss(expCtx->getNamespaceString()).empty());
}

TEST_F(PipelineDependencyGraphTest, GetTypeUsesArraynessOfIntermediateComponents) {
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("x.y.z" << 1), MultikeyPaths{MultikeyComponents{2U}}, true /* isFullRebuild */);
    setSchemaTypeFromMatch(
        "{x: {$_internalSchemaType: 'object'}, 'x.y.z': {$_internalSchemaType: 'number'}}");
    setPipeline("[]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y.z").toDebugString(), "number");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaFieldUnderMatchedNonArrayPrefix) {
    setSchemaTypeFromMatch("{'x.y': {$_internalSchemaType: 'number'}}");
    ASSERT_EQ(schemaTypeInfo->getRootType().toDebugString(), "{x: {y: number, ...}|array(S), ...}");
    setPipeline("[{$set: {'x.z': 1}}, {$match: {x: {$not: {$type: 'array'}}}}]");

    ASSERT_EQ(graph->getType_forTest(stages.back().get(), "x").toDebugString(),
              "object(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(stages.back().get(), "x.y").toDebugString(), "any");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "object(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaFieldUnderObjectPrefix) {
    setSchemaTypeFromMatch("{'x.y': {$_internalSchemaType: 'number'}}");
    ASSERT_EQ(schemaTypeInfo->getRootType().toDebugString(), "{x: {y: number, ...}|array(S), ...}");
    setPipeline("[{$set: {'x.z': 1}}, {$match: {x: {$_internalSchemaType: 'object'}}}]");

    ASSERT_EQ(graph->getType_forTest(stages.back().get(), "x").toDebugString(),
              "object(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(stages.back().get(), "x.y").toDebugString(), "any");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "object(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaFieldUnderMixedPrefix) {
    setSchemaTypeFromMatch(R"({
        x: {$not: {$_internalSchemaType: 'array'}},
        $or: [{x: {$_internalSchemaType: 'string'}}, {'x.y': {$_internalSchemaType: 'number'}}]
    })");
    setPipeline("[{$project: {'x.y': 1}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "missing|number");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaFieldUnderMixedNumberPrefix) {
    setSchemaTypeFromMatch(R"({
        x: {$not: {$_internalSchemaType: 'array'}},
        $or: [{x: {$_internalSchemaType: 'number'}}, {'x.y': {$_internalSchemaType: 'number'}}]
    })");
    setPipeline("[{$project: {'x.y': 1}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "missing|number");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaFieldUnderMixedThenMissingPrefix) {
    setSchemaTypeFromMatch(R"({
        x: {$not: {$_internalSchemaType: 'array'}},
        $or: [{x: {$_internalSchemaType: 'number'}}, {'x.y': {$_internalSchemaType: 'number'}}]
    })");
    setPipeline("[{$project: {'x.y': 1}}, {$match: {x: {$exists: false}}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "missing");
}

TEST_F(PipelineDependencyGraphTest, InclusionWithAnyPrefix) {
    setPipeline("[{$project: {'a.b': 1}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "missing|object(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "any");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, InclusionWithScalarPrefix) {
    setSchemaTypeFromMatch("{a: {$not: {$_internalSchemaType: ['object', 'array']}}}");
    setPipeline("[{$project: {'a.b': 1}}]");

    ASSERT_EQ(graph->getType_forTest(stages[0].get(), "a").toDebugString(), "~(object|array)");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "missing");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "missing");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "missing");
}

TEST_F(PipelineDependencyGraphTest, InclusionWithArrayPrefix) {
    // Use a $match since the 'array' type from a schema reads back as 'any' due to the conservative
    // semantics of getPathType.
    setPipeline(
        "[{$match: {a: {$_internalSchemaType: 'array'}}}, "
        " {$project: {'a.b': 1}}]");

    ASSERT_EQ(graph->getType_forTest(stages[1].get(), "a").toDebugString(), "array");
    ASSERT_EQ(graph->getType_forTest(stages[1].get(), "a.b").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(stages[1].get(), "a.c").toDebugString(), "array(S)");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "array(S)");
}

TEST_F(PipelineDependencyGraphTest, ExclusionWithAnyPrefix) {
    setPipeline("[{$project: {'a.b': 0}}]");

    // Some objects and arrays are filtered out, but that still means 'a' can be object or array.
    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "~(object(S)|array(S))");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "missing|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, ExclusionWithScalarPrefix) {
    setSchemaTypeFromMatch("{a: {$not: {$_internalSchemaType: ['object', 'array']}}}");
    setPipeline("[{$project: {'a.b': 0}}]");

    ASSERT_EQ(graph->getType_forTest(stages[0].get(), "a").toDebugString(), "~(object|array)");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "~(object|array)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "missing");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "missing");
}

TEST_F(PipelineDependencyGraphTest, ExclusionWithArrayPrefix) {
    // Use a $match since the 'array' type from a schema reads back as 'any' due to the conservative
    // semantics of getPathType.
    setPipeline(
        "[{$match: {a: {$_internalSchemaType: 'array'}}},"
        " {$project: {'a.b': 0}}]");

    ASSERT_EQ(graph->getType_forTest(stages[1].get(), "a").toDebugString(), "array");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "array(S)");
}

TEST_F(PipelineDependencyGraphTest, ComputedProjectionWithAnyPrefix) {
    setPipeline("[{$project: {'a.b': 's'}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "string(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, ComputedProjectionWithScalarPrefix) {
    setSchemaTypeFromMatch("{a: {$not: {$_internalSchemaType: ['object', 'array']}}}");
    setPipeline("[{$project: {'a.b': 's'}}]");

    ASSERT_EQ(graph->getType_forTest(stages[0].get(), "a").toDebugString(), "~(object|array)");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "string(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, ComputedProjectionWithArrayPrefix) {
    // Use a $match since the 'array' type from a schema reads back as 'any' due to the conservative
    // semantics of getPathType.
    setPipeline(
        "[{$match: {a: {$_internalSchemaType: 'array'}}},"
        " {$project: {'a.b': 's'}}]");

    ASSERT_EQ(graph->getType_forTest(stages[1].get(), "a").toDebugString(), "array");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "array(S)");
}

TEST_F(PipelineDependencyGraphTest, SetWithAnyPrefix) {
    setPipeline("[{$set: {'a.b': 's'}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "string(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, SetWithScalarPrefix) {
    setSchemaTypeFromMatch("{a: {$not: {$_internalSchemaType: ['object', 'array']}}}");
    setPipeline("[{$set: {'a.b': 's'}}]");

    ASSERT_EQ(graph->getType_forTest(stages[0].get(), "a").toDebugString(), "~(object|array)");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "string(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "missing");
}

TEST_F(PipelineDependencyGraphTest, SetWithArrayPrefix) {
    // Use a $match since the 'array' type from a schema reads back as 'any' due to the conservative
    // semantics of getPathType.
    setPipeline(
        "[{$match: {a: {$_internalSchemaType: 'array'}}},"
        " {$set: {'a.b': 's'}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "array(S)");
}

TEST_F(PipelineDependencyGraphTest, InclusionThenComputationWithSharedPrefix) {
    setSchemaTypeFromMatch("{a: {$not: {$_internalSchemaType: ['object', 'array']}}}");
    setPipeline("[{$project: {'a.b': 1, 'a.c': 's'}}]");

    ASSERT_EQ(graph->getType_forTest(stages[0].get(), "a").toDebugString(), "~(object|array)");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "missing");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "string(S)");
}

TEST_F(PipelineDependencyGraphTest, ComputationThenInclusionWithSharedPrefix) {
    setSchemaTypeFromMatch("{a: {$not: {$_internalSchemaType: ['object', 'array']}}}");
    setPipeline("[{$project: {'a.b': 's', 'a.c': 1}}]");

    ASSERT_EQ(graph->getType_forTest(stages[0].get(), "a").toDebugString(), "~(object|array)");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "string(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "missing");
}

TEST_F(PipelineDependencyGraphTest, SequentialProjectionsWithOverlappingPrefixes) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        'a.b': {$_internalSchemaType: 'object'},
        'a.c': {$_internalSchemaType: 'object'},
        'a.b.c': {$_internalSchemaType: 'number'},
        'a.b.d': {$_internalSchemaType: 'bool'},
        'a.c.d': {$_internalSchemaType: 'string'}
    })");
    setPipeline(R"([
        {$project: {'a.b.c': 1, 'a.b.d': 1, 'a.c.d': 1}},
        {$project: {'a.b.c': 0}},
        {$project: {'a.b.d': 1, 'a.b.c': 's', 'a.c.d': 1}}
    ])");

    const auto assertTypesAtStage =
        [&](size_t stage, const std::vector<std::pair<std::string, std::string>>& expectedTypes) {
            const auto* source = stage == stages.size() ? nullptr : stages[stage].get();
            for (const auto& [path, expectedType] : expectedTypes) {
                ASSERT_EQ(graph->getType_forTest(source, path).toDebugString(), expectedType);
            }
        };

    // Types at the start of the pipeline.
    assertTypesAtStage(0,
                       {
                           {"a", "{b: {c: number, d: bool, ...}, c: {d: string, ...}, ...}"},
                           {"a.b", "{c: number, d: bool, ...}"},
                           {"a.b.c", "number"},
                           {"a.b.d", "bool"},
                           {"a.c", "{d: string, ...}"},
                           {"a.c.d", "string"},
                       });
    // {$project: {'a.b.c': 1, 'a.b.d': 1, 'a.c.d': 1}},
    assertTypesAtStage(1,
                       {
                           {"a", "object(S)"},
                           {"a.b", "object(S)"},
                           {"a.b.c", "number"},
                           {"a.b.d", "bool"},
                           {"a.c", "object(S)"},
                           {"a.c.d", "string"},
                       });
    // {$project: {'a.b.c': 0}}
    assertTypesAtStage(2,
                       {
                           {"a", "object(S)"},
                           {"a.b", "object(S)"},
                           {"a.b.c", "missing"},
                           {"a.b.d", "bool"},
                           {"a.c", "object(S)"},
                           {"a.c.d", "string"},
                       });
    // {$project: {'a.b.d': 1, 'a.b.c': 's', 'a.c.d': 1}}
    assertTypesAtStage(3,
                       {
                           {"a", "object(S)"},
                           {"a.b", "object(S)"},
                           {"a.b.c", "string(S)"},
                           {"a.b.d", "bool"},
                           {"a.c", "object(S)"},
                           {"a.c.d", "string"},
                       });
}

TEST_F(PipelineDependencyGraphTest, LookupWithUnwindIndexReplacesArrayPrefix) {
    setSchemaTypeFromMatch("{a: {$_internalSchemaType: 'array'}}");
    setOptimizedPipeline(R"([
        {$lookup: {from: "coll_b", as: "a.docs", pipeline: []}},
        {$unwind: {path: "$a.docs", includeArrayIndex: "a.idx"}}
    ])");

    ASSERT_EQ(stages.size(), 1U);
    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
}

TEST_F(PipelineDependencyGraphTest, UnwindWithNestedIndexDiscardsInputType) {
    setSchemaTypeFromMatch("{a: {$_internalSchemaType: 'array'}}");
    setPipeline(R"([
        {$unwind: {path: "$a", includeArrayIndex: "a.idx"}}
    ])");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, UnwindDiscardsInputType) {
    setSchemaTypeFromMatch("{a: {$_internalSchemaType: 'array'}}");
    setPipeline(R"([
        {$unwind: {path: "$a"}}
    ])");

    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, GetTypeHasDebugLogging) {
    unittest::MinimumLoggedSeverityGuard loggingGuard{logv2::LogComponent::kQuery,
                                                      logv2::LogSeverity::Debug(5)};
    setSchemaTypeFromMatch(R"({$or: [{x: {$type: 'number'}}, {x: {$exists: false}}]})");
    ASSERT_EQ(schemaTypeInfo->getRootType().toDebugString(), "{x: missing|number|array(S), ...}");
    setPipeline("[{$project: {'x': 1}}, {$match: {x: {$type: 'number'}}}]");
    unittest::LogCaptureGuard logCapture;

    ASSERT_TRUE(graph->canPathBeArray(nullptr, "x"));
    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "number|array(S)");
    ASSERT_EQ(graph->getPathType(nullptr, "x").toDebugString(), "any");

    // Check that all of the logging statements ran.
    ASSERT_TRUE(logCapture.countBSONContainingSubset(BSON("id" << 13907001)));
    ASSERT_TRUE(logCapture.countBSONContainingSubset(BSON("id" << 13907002)));
    ASSERT_TRUE(logCapture.countBSONContainingSubset(BSON("id" << 13907003)));
    ASSERT_TRUE(logCapture.countBSONContainingSubset(BSON("id" << 13907004)));
    ASSERT_TRUE(logCapture.countBSONContainingSubset(BSON("id" << 13907005)));
    ASSERT_TRUE(logCapture.countBSONContainingSubset(BSON("id" << 13907006)));
    ASSERT_TRUE(logCapture.countBSONContainingSubset(BSON("id" << 14053701)));
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfUnknownSubfieldOfProjectedThenDottedSetField) {
    setPipeline(R"([
        {$project: {a: '$b'}},
        {$set: {'a.d': 1}},
        {$match: {'a.c': {$exists: true}}}
    ])");

    ASSERT_EQ(graph->getType_forTest(stages[2].get(), "a").toDebugString(), "object(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(stages[2].get(), "a.d").toDebugString(), "int(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(stages[2].get(), "a.c").toDebugString(), "any");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.d").toDebugString(), "int(S)|array(S)");
    ASSERT_EQ(graph->getType_forTest(nullptr, "a.c").toDebugString(), "~missing");
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfNonArraySubpathAfterSingleRename) {
    pathArrayness->addPath("b.x", {}, true);
    setPipeline("[{$set: {a: '$b'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "b.x").toDebugString(), "~array");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.x").toDebugString(), "~array");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfNonArraySubpathAfterTransitiveWholeFieldRename) {
    pathArrayness->addPath("b.x", {}, true);
    setPipeline(R"([
        {$set: {a: '$b'}},
        {$set: {c: '$a'}}
    ])");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.x").toDebugString(), "~array");
        ASSERT_EQ(graph->getType_forTest(nullptr, "c.x").toDebugString(), "~array");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfNonArraySubpathAfterTransitiveDottedSourceRename) {
    pathArrayness->addPath("b.x.y", {}, true);
    setPipeline(R"([
        {$set: {a: '$b'}},
        {$set: {c: '$a.x'}}
    ])");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.x.y").toDebugString(), "~array");
        ASSERT_EQ(graph->getType_forTest(nullptr, "c.y").toDebugString(), "~array");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfNonArraySubpathAfterDottedSourceRename) {
    pathArrayness->addPath("b.x.y", {}, true);
    setPipeline("[{$set: {a: '$b.x'}}]");

    runTest([&] {
        ASSERT_FALSE(graph->getType_forTest(nullptr, "b.x.y").hasType(BSONType::array));
        ASSERT_FALSE(graph->getType_forTest(nullptr, "a.y").hasType(BSONType::array));
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaSubpathAfterSingleRename) {
    setSchemaTypeFromMatch(R"({
        b: {$_internalSchemaType: 'object'},
        'b.x': {$_internalSchemaType: 'int'}
    })");
    setPipeline("[{$set: {a: '$b'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "b.x").toDebugString(), "int");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.x").toDebugString(), "int");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaSubpathAfterTransitiveDottedSourceRename) {
    setSchemaTypeFromMatch(R"({
        b: {$_internalSchemaType: 'object'},
        'b.x': {$_internalSchemaType: 'object'},
        'b.x.y': {$_internalSchemaType: 'string'}
    })");
    setPipeline(R"([
        {$set: {a: '$b'}},
        {$set: {c: '$a.x'}}
    ])");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.x.y").toDebugString(), "string");
        ASSERT_EQ(graph->getType_forTest(nullptr, "c.y").toDebugString(), "string");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaSubpathAfterDottedSourceRename) {
    setSchemaTypeFromMatch(R"({
        b: {$_internalSchemaType: 'object'},
        'b.x': {$_internalSchemaType: 'object'},
        'b.x.y': {$_internalSchemaType: 'bool'}
    })");
    setPipeline("[{$set: {a: '$b.x'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "{y: bool, ...}");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.y").toDebugString(), "bool");
    });
}

TEST_F(PipelineDependencyGraphTest, CollectionAliasThroughArrayPrefixCanBeArray) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        'a.b': {$_internalSchemaType: 'object'},
        'a.b.c': {$_internalSchemaType: 'int'}
    })");
    setPipeline(R"([
        {$set: {p: [{}]}},
        {$set: {'p.x': '$a'}},
        {$set: {y: '$p.x.b'}}
    ])");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "p.x.b.c").toDebugString(), "int|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "y.c").toDebugString(), "int|array(S)");
    });
}

TEST_F(PipelineDependencyGraphTest, SetRenameWithScalarPrefixAndObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$not: {$_internalSchemaType: ['object', 'array']}},
        c: {$_internalSchemaType: 'object'},
        'c.d': {$_internalSchemaType: 'number'}
    })");
    setPipeline("[{$set: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "{d: number, ...}");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, SetRenameWithScalarPrefixAndArrayOrObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$not: {$_internalSchemaType: ['object', 'array']}},
        $or: [
            {c: {$_internalSchemaType: 'object'}, 'c.d': {$_internalSchemaType: 'number'}},
            {c: {$_internalSchemaType: 'array'}}
        ]
    })");
    setPipeline("[{$set: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, SetRenameWithArrayPrefixAndObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'array'},
        c: {$_internalSchemaType: 'object'},
        'c.d': {$_internalSchemaType: 'number'}
    })");
    setPipeline("[{$set: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(),
                  "{d: number, ...}|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "number|array(S)");
    });
}

TEST_F(PipelineDependencyGraphTest, SetRenameWithArrayPrefixAndArrayOrObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'array'},
        $or: [
            {c: {$_internalSchemaType: 'object'}, 'c.d': {$_internalSchemaType: 'number'}},
            {c: {$_internalSchemaType: 'array'}}
        ]
    })");
    setPipeline("[{$set: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, SetRenameWithObjectPrefixAndObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        c: {$_internalSchemaType: 'object'},
        'c.d': {$_internalSchemaType: 'number'}
    })");
    setPipeline("[{$set: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "{d: number, ...}");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest, SetRenameWithObjectPrefixAndArrayOrObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        $or: [
            {c: {$_internalSchemaType: 'object'}, 'c.d': {$_internalSchemaType: 'number'}},
            {c: {$_internalSchemaType: 'array'}}
        ]
    })");
    setPipeline("[{$set: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, ComputedProjectionRenameWithScalarPrefixAndObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$not: {$_internalSchemaType: ['object', 'array']}},
        c: {$_internalSchemaType: 'object'},
        'c.d': {$_internalSchemaType: 'number'}
    })");
    setPipeline("[{$project: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "{d: number, ...}");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest,
       ComputedProjectionRenameWithScalarPrefixAndArrayOrObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$not: {$_internalSchemaType: ['object', 'array']}},
        $or: [
            {c: {$_internalSchemaType: 'object'}, 'c.d': {$_internalSchemaType: 'number'}},
            {c: {$_internalSchemaType: 'array'}}
        ]
    })");
    setPipeline("[{$project: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, ComputedProjectionRenameWithArrayPrefixAndObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'array'},
        c: {$_internalSchemaType: 'object'},
        'c.d': {$_internalSchemaType: 'number'}
    })");
    setPipeline("[{$project: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(),
                  "{d: number, ...}|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "number|array(S)");
    });
}

TEST_F(PipelineDependencyGraphTest,
       ComputedProjectionRenameWithArrayPrefixAndArrayOrObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'array'},
        $or: [
            {c: {$_internalSchemaType: 'object'}, 'c.d': {$_internalSchemaType: 'number'}},
            {c: {$_internalSchemaType: 'array'}}
        ]
    })");
    setPipeline("[{$project: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)|array(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, ComputedProjectionRenameWithObjectPrefixAndObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        c: {$_internalSchemaType: 'object'},
        'c.d': {$_internalSchemaType: 'number'}
    })");
    setPipeline("[{$project: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "{d: number, ...}");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "number");
    });
}

TEST_F(PipelineDependencyGraphTest,
       ComputedProjectionRenameWithObjectPrefixAndArrayOrObjectSourcePrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        $or: [
            {c: {$_internalSchemaType: 'object'}, 'c.d': {$_internalSchemaType: 'number'}},
            {c: {$_internalSchemaType: 'array'}}
        ]
    })");
    setPipeline("[{$project: {'a.b': '$c'}}]");

    runTest([&] {
        ASSERT_EQ(graph->getType_forTest(nullptr, "a").toDebugString(), "object(S)");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b").toDebugString(), "any");
        ASSERT_EQ(graph->getType_forTest(nullptr, "a.b.d").toDebugString(), "any");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaArraySubpathAfterRename) {
    setSchemaTypeFromMatch(R"({
        b: {$_internalSchemaType: 'object'},
        'b.x': {$_internalSchemaType: 'array'}
    })");
    setPipeline("[{$set: {a: '$b'}}]");

    runTest([&] { ASSERT_EQ(graph->getType_forTest(nullptr, "a.x").toDebugString(), "array"); });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaSubpathAfterDottedRenameThroughArrayPrefix) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        'a.b': {$_internalSchemaType: 'object'},
        'a.b.c': {$_internalSchemaType: 'int'}
    })");
    setPipeline(R"([
        {$set: {'p.x': '$a'}},
        {$set: {y: '$p.x.b'}}
    ])");

    runTest([&] {
        // p might be an array, so our y which traverses p could produce an array too.
        ASSERT_EQ(graph->getType_forTest(nullptr, "y.c").toDebugString(), "int|array(S)");
    });
}

TEST_F(PipelineDependencyGraphTest, GetTypeOfSchemaSubpathAfterCompoundGroupKeyAndDottedRename) {
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        'a.b': {$_internalSchemaType: 'object'},
        'a.b.c': {$_internalSchemaType: 'int'}
    })");
    setPipeline(R"([
        {$group: {_id: {x: '$a'}}},
        {$set: {y: '$_id.x.b'}}
    ])");

    runTest([&] {
        // $group constructs an object in _id, so we don't have an array case here.
        // The type of the field in the grouped object is preserved.
        ASSERT_EQ(graph->getType_forTest(nullptr, "y.c").toDebugString(), "int");
    });
}

TEST_F(PipelineDependencyGraphTest,
       GetTypeOfSchemaSubpathAfterCompoundGroupKeyWithNullOrMissingAlias) {
    setSchemaTypeFromMatch(R"({
        $or: [
            {
                a: {$_internalSchemaType: 'object'},
                'a.b': {$_internalSchemaType: 'object'},
                'a.b.c': {$_internalSchemaType: 'int'}
            },
            {a: {$_internalSchemaType: 'null'}},
            {a: {$exists: false}}
        ]
    })");
    ASSERT_EQ(schemaTypeInfo->getRootType().toDebugString(),
              "{a: missing|null|{b: {c: int, ...}, ...}, ...}");
    setPipeline(R"([
        {$group: {_id: {x: '$a'}}},
        {$set: {y: '$_id.x.b'}}
    ])");

    runTest([&] {
        // Since '_id.x' is the group key, and group has behavior around missing|null that we don't
        // handle, we have broad type, just excluding arrays.
        ASSERT_EQ(graph->getType_forTest(nullptr, "_id.x").toDebugString(), "~array");
        // But we can still look through the fields thanks to the collection alias we track.
        ASSERT_EQ(graph->getType_forTest(nullptr, "_id.x.b.c").toDebugString(), "missing|int");
        ASSERT_EQ(graph->getType_forTest(nullptr, "y.c").toDebugString(), "missing|int");
    });
}

TEST_F(PipelineDependencyGraphTest, GetPathTypeOfPathUnderArrayIsAny) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    setPipeline("[{$match: {a: {$type: 'array'}}}]");

    ASSERT_EQ(graph->getPathType(nullptr, "a").toDebugString(), "any");
    ASSERT_EQ(graph->getPathType(nullptr, "a.b").toDebugString(), "any");
    ASSERT_EQ(graph->getPathType(nullptr, "a.0").toDebugString(), "any");
}

TEST_F(PipelineDependencyGraphTest, GetPathTypeOmitsObjectShape) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    setSchemaTypeFromMatch(R"({
        a: {$_internalSchemaType: 'object'},
        'a.b': {$_internalSchemaType: 'number'}
    })");
    setPipeline("[]");

    ASSERT_EQ(graph->getPathType(nullptr, "a"), Type(BSONType::object, Extent::kSubset));
    ASSERT_EQ(graph->getPathType(nullptr, "a.b").toDebugString(), "number");
}

TEST_F(PipelineDependencyGraphTest, GetPathTypeOmitsObjectShapeOfRename) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    setPipeline(R"([
        {$match: {x: {$_internalSchemaType: 'object'}, 'x.y': {$_internalSchemaType: 'number'}}},
        {$set: {p: '$x'}}
    ])");

    ASSERT_EQ(graph->getPathType(nullptr, "p"), Type(BSONType::object, Extent::kSubset));
    ASSERT_EQ(graph->getPathType(nullptr, "p.y").toDebugString(), "number");
}

TEST_F(PipelineDependencyGraphTest, GetPathTypeOfDottedPathUnderObjectOrScalarPrefix) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    setPipeline(R"([
        {$match: {p: {$_internalSchemaType: 'object'}}},
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$project: {'p.a': '$x'}}
    ])");

    ASSERT_EQ(graph->getPathType(nullptr, "p.a").toDebugString(), "number");
}

TEST_F(PipelineDependencyGraphTest, GetPathTypeOfContradictionIsNever) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    setPipeline(R"([
        {$match: {a: {$_internalSchemaType: 'string'}}},
        {$match: {a: {$_internalSchemaType: 'object'}}}
    ])");

    ASSERT_EQ(graph->getPathType(nullptr, "a").toDebugString(), "never");
    ASSERT_EQ(graph->getPathType(nullptr, "a.b").toDebugString(), "never");
}

TEST_F(PipelineDependencyGraphTest, GetPathTypeAtStageInput) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    setPipeline(R"([
        {$match: {a: {$_internalSchemaType: 'string'}}},
        {$set: {a: {b: '$a'}}}
    ])");

    ASSERT_EQ(graph->getPathType(stages[0].get(), "a").toDebugString(), "any");
    ASSERT_EQ(graph->getPathType(stages[1].get(), "a").toDebugString(), "string");
    ASSERT_EQ(graph->getPathType(stages[1].get(), "a.b").toDebugString(), "missing");
}

/// Returns the values 'path' resolves to in 'doc' under different traversal semantics:
///   - matcher/ElementPath with different array behaviors (used in $match)
///   - ExpressionFieldPath (used in $expr and $project)
///   - Document::getNestedField() (used by $unwind)
std::vector<Value> evaluatePathUnderAllSemantics(ExpressionContext* expCtx,
                                                 const BSONObj& doc,
                                                 const std::string& path) {
    std::vector<Value> values;
    for (auto leafArrayBehavior : {ElementPath::LeafArrayBehavior::kTraverse,
                                   ElementPath::LeafArrayBehavior::kNoTraversal}) {
        for (auto nonLeafArrayBehavior : {ElementPath::NonLeafArrayBehavior::kTraverse,
                                          ElementPath::NonLeafArrayBehavior::kNoTraversal,
                                          ElementPath::NonLeafArrayBehavior::kMatchSubpath}) {
            ElementPath elementPath(path, leafArrayBehavior, nonLeafArrayBehavior);
            BSONElementIterator it(&elementPath, doc);
            while (it.more()) {
                values.emplace_back(it.next().element());
            }
        }
    }
    if (auto fieldPath = fieldPathWithValidationStatus(path); fieldPath.isOK()) {
        auto expr =
            ExpressionFieldPath::createPathFromString(expCtx, path, expCtx->variablesParseState);
        values.push_back(expr->evaluate(Document(doc), &expCtx->variables, {}));
        values.push_back(Document(doc).getNestedField(fieldPath.getValue()));
    }
    return values;
}

/// Checks getPathType against the values each path evaluates to on a corpus of documents.
class GetPathTypeCorpusTest : public PipelineDependencyGraphTest {
protected:
    static inline const std::vector<BSONObj> kCorpus = {
        fromjson("{}"),
        fromjson("{a: 1}"),
        fromjson("{a: null}"),
        fromjson("{a: 's'}"),
        fromjson("{a: {}}"),
        fromjson("{a: {b: 1}}"),
        fromjson("{a: {b: null}}"),
        fromjson("{a: {b: [1, 2]}}"),
        fromjson("{a: {b: {c: 1}}}"),
        fromjson("{a: {b: [{c: 1}, {c: [2]}]}}"),
        fromjson("{a: {'0': 1}}"),
        fromjson("{a: {'0': {b: 1}}}"),
        fromjson("{a: [1, 2]}"),
        fromjson("{a: []}"),
        fromjson("{a: [{b: 1}, {b: 's'}]}"),
        fromjson("{a: [{b: [1]}, 2]}"),
        fromjson("{a: [[{b: 1}]]}"),
        fromjson("{a: [{'0': 1}]}"),
        fromjson("{'': 1}"),
        fromjson("{'': {a: 1}}"),
        fromjson("{a: {'': 1}}"),
    };
    static inline const std::vector<std::string> kPaths = {
        "a", "a.b", "a.b.c", "a.b.0", "a.0", "a.0.b", "a.1", "b", "a..b", "", ".a", "a."};
    static inline const std::vector<std::string> kPipelines = {
        "[]",
        "[{$match: {a: {$type: 'object'}}}]",
        "[{$match: {a: {$type: 'array'}}}]",
        "[{$match: {a: {$not: {$type: 'array'}}}}]",
        "[{$match: {a: {$type: 'number'}}}]",
        "[{$match: {'a.b': {$type: 'number'}}}]",
        "[{$match: {'a.b': {$exists: true}}}]",
        "[{$match: {'a.b': {$exists: false}}}]",
        "[{$match: {'a.b': {$not: {$type: 'array'}}}}]",
        "[{$match: {'a.b': null}}]",
        "[{$match: {'a.0': {$exists: true}}}]",
        "[{$match: {'a.0': 1}}]",
        "[{$match: {'a.b.c': {$type: 'number'}}}]",
    };


    /// Returns true if 'doc' satisfies 'schemaType' and every $match stage of the pipeline.
    bool reachesEndOfPipeline(const Type& schemaType, const BSONObj& doc) const {
        return schemaType.hasValue(Value(doc)) &&
            std::all_of(stages.begin(), stages.end(), [&](const auto& stage) {
                   auto* match = dynamic_cast<DocumentSourceMatch*>(stage.get());
                   return exec::matcher::matchesBSON(match->getMatchExpression(), doc);
               });
    }

    /// Asserts that under 'schemaType', the type of each path covers every value it evaluates to.
    void assertPathTypesCoverCorpus(const Type& schemaType) {
        expCtx = new ExpressionContextForTest();
        setSchemaType(schemaType);
        for (const auto& pipelineJson : kPipelines) {
            setPipeline(pipelineJson);
            for (const auto& doc : kCorpus) {
                if (!reachesEndOfPipeline(schemaType, doc)) {
                    continue;
                }
                for (const auto& path : kPaths) {
                    const Type type = graph->getPathType(nullptr, path);
                    for (const auto& value :
                         evaluatePathUnderAllSemantics(expCtx.get(), doc, path)) {
                        ASSERT_TRUE(type.hasValue(value))
                            << "path: " << path << ", type: " << type.toDebugString()
                            << ", value: " << value.toString() << ", doc: " << doc
                            << ", pipeline: " << pipelineJson
                            << ", schema: " << schemaType.toDebugString();
                    }
                }
            }
        }
    }

    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
};

TEST_F(GetPathTypeCorpusTest, CoversAllTraversalSemanticsWithoutSchema) {
    assertPathTypesCoverCorpus(Type::anyObject());
}

TEST_F(GetPathTypeCorpusTest, CoversAllTraversalSemanticsUnderEachDocumentSchema) {
    for (const auto& doc : kCorpus) {
        assertPathTypesCoverCorpus(Type::fromValue(Value(doc)));
    }
}

TEST_F(GetPathTypeCorpusTest, CoversAllTraversalSemanticsUnderCorpusSchema) {
    Type corpusType = Type::never();
    for (const auto& doc : kCorpus) {
        corpusType = unionOf(std::move(corpusType), Type::fromValue(Value(doc)));
    }
    assertPathTypesCoverCorpus(corpusType);
}

TEST_F(PipelineDependencyGraphTest, EffectiveNarrowingIgnoresShapeOnlyChanges) {
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    const auto schemaPathType = Type::object({{"y", Type::any()}}, Open::kYes);
    setSchemaType(Type::object({{"x", schemaPathType}}, Open::kYes));
    setPipeline("[{$match: {'x.y': {$_internalSchemaType: 'string'}}}]");

    const auto type = graph->getType_forTest(nullptr, "x");
    ASSERT_EQ(type.getTypeSet_forTest(), schemaPathType.getTypeSet_forTest())
        << type.toDebugString();
    ASSERT_TRUE(type.hasValue(Value(BSON("y" << "s"))));
    ASSERT_FALSE(type.hasValue(Value(BSON("y" << 1))));

    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 0);
}

TEST_F(PipelineDependencyGraphTest, EffectiveNarrowingIgnoresUnchangedPath) {
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    setPipeline("[{$match: {y: {$type: 'number'}}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x.y").toDebugString(), "any");

    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 0);
}

TEST_F(PipelineDependencyGraphTest, InitialMetricsAreRetained) {
    metrics->typeNarrowingTimeMicros = 1;
    setPipeline("[]");

    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 0);
}

TEST_F(PipelineDependencyGraphTest, MultipleMatchesShareOneTimedBlock) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    setSchemaTypeFromMatch("{x: {$not: {$_internalSchemaType: 'array'}}}");
    setPipeline(
        "[{$match: {x: {$_internalSchemaType: 'number'}}}, {$match: {x: {$exists: true}}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "number");

    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 0);
}

TEST_F(PipelineDependencyGraphTest, TypeInferenceTimeAccumulatesAcrossQueries) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    setSchemaTypeFromMatch("{x: {$not: {$_internalSchemaType: 'array'}}}");
    setPipeline("[{$match: {x: {$_internalSchemaType: 'number'}}}]");

    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "number");
    ASSERT_EQ(graph->getType_forTest(nullptr, "x").toDebugString(), "number");

    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 2);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 2);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 2);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 0);
}

TEST_F(PipelineDependencyGraphTest, TypeInferenceTimeCountsInternalUse) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    setPipeline(R"([
        {$match: {x: {$not: {$type: 'array'}}}},
        {$set: {'x.y': 1}}
    ])");

    // Dotted assignment needs prefix arrayness during graph construction.
    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 1);
}

TEST_F(PipelineDependencyGraphTest, MetadataNonArrayDoesNotRecordNarrowing) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    pathArrayness->addPath("x", {}, true);
    setPipeline("[{$match: {x: {$not: {$type: 'array'}}}}]");

    ASSERT_FALSE(graph->canPathBeArray(nullptr, "x"));

    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 0);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 0);
}

TEST_F(PipelineDependencyGraphTest, NeverRootTypeDoesNotRecordNarrowing) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", true};
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    setPipeline(R"([
        {$match: {x: {$_internalSchemaType: 'string'}}},
        {$match: {x: {$_internalSchemaType: 'number'}}},
        {$set: {y: '$x'}}
    ])");
    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 1);

    ASSERT_TRUE(graph->getType_forTest(nullptr, "y").isNever());

    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 1);
}

TEST_F(PipelineDependencyGraphTest, DisabledInferenceDoesNotRecordTime) {
    unittest::ServerParameterGuard flagGuard{"featureFlagQueryTypeInference", false};
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    setPipeline("[{$match: {x: {$not: {$type: 'array'}}}}]");

    ASSERT_TRUE(graph->canPathBeArray(nullptr, "x"));
    ASSERT_EQ(metrics->typeNarrowingTimeMicros, 0);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 0);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 0);
}

TEST_F(PipelineDependencyGraphTest, SubpipelineInferenceUsesSharedMetrics) {
    TickSourceMock<Microseconds> tickSource;
    tickSource.setAdvanceOnRead(Microseconds{1});
    metrics = std::make_shared<Metrics>(tickSource);
    setPipeline(R"([
        {$lookup: {from: 'coll_b', as: 'docs', pipeline: [
            {$match: {x: {$_internalSchemaType: 'number'}}}
        ]}}
    ])");
    const auto* subGraph = graph->getSubpipelineGraph(stages[0].get());
    ASSERT_NOT_EQUALS(subGraph, nullptr);
    ASSERT_EQ(&subGraph->getMetrics(), metrics.get());

    ASSERT_EQ(subGraph->getType_forTest(nullptr, "x").toDebugString(), "number");

    ASSERT_EQ(graph->getMetrics().typeNarrowingTimeMicros, 1);
    ASSERT_EQ(metrics->numTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveTypeNarrowingRequests, 1);
    ASSERT_EQ(metrics->numEffectiveNonArrayTypeNarrowingRequests, 1);
}

TEST_F(PipelineDependencyGraphTest, ConstantTypeFollowsReplacedStage) {
    setPipeline("[{$set: {a: 1}}]");
    ASSERT_EQ(graph->getPathType(nullptr, "a").toDebugString(), "int(S)");

    auto& container = pipeline->getSources();
    graph->resize(container.begin());
    container.front() = pipeline_factory::makePipeline({fromjson("{$set: {a: 'x'}}")},
                                                       expCtx,
                                                       pipeline_factory::kOptionsMinimal)
                            ->getSources()
                            .front();
    graph->resize(container.end());
    ASSERT_EQ(graph->getPathType(nullptr, "a").toDebugString(), "string(S)");
}

class TypeInferenceBudgetTest : public PipelineDependencyGraphTest {
protected:
    static constexpr int kBudget = 1'000'000;

    QueryKnobGuardForTest setBudget(int budget) {
        return {expCtx->getOperationContext(), "internalPipelineTypeInferenceBudget", budget};
    }

    void setRenamePipeline(size_t renameCount) {
        std::vector<BSONObj> rawPipeline{BSON("$match" << kPredicate)};
        for (size_t i = 0; i < renameCount; ++i) {
            rawPipeline.emplace_back(BSON("$set" << BSON("y" + std::to_string(i) << "$x")));
        }
        setPipeline(
            pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal));
    }

    int64_t renamePipelineCost(size_t renameCount) const {
        return (1 + 2 * static_cast<int64_t>(renameCount)) * kPredicate.objsize();
    }

    const BSONObj kPredicate = fromjson("{x: {$_internalSchemaType: 'number'}}");
};

TEST_F(TypeInferenceBudgetTest, LimitsInference) {
    auto guard = setBudget(1);
    setRenamePipeline(1);

    ASSERT_EQ(graph->getType_forTest(nullptr, "y0").toDebugString(), "any");
    ASSERT_LT(graph->getTypeInferenceBudget_forTest()->getRemaining(), 0);
}

TEST_F(TypeInferenceBudgetTest, KeepsArraynessFromMetadataWhenExhausted) {
    auto guard = setBudget(1);
    setPipeline("[{$set: {a: 1}}, {$match: {x: 1}}]");

    ASSERT_EQ(graph->getPathType(nullptr, "a").toDebugString(), "any");
    ASSERT_FALSE(graph->canPathBeArray(nullptr, "a"));
}

TEST_F(TypeInferenceBudgetTest, ChargesStepsByGraphSize) {
    auto guard = setBudget(kBudget);
    setRenamePipeline(1);

    ASSERT_EQ(graph->getTypeInferenceBudget_forTest()->getUsage().graphSize, kPredicate.objsize());
    ASSERT_EQ(graph->getTypeInferenceBudget_forTest()->getRemaining(),
              kBudget - renamePipelineCost(1));
    ASSERT_EQ(graph->getType_forTest(nullptr, "y0").toDebugString(), "number");
}

TEST_F(TypeInferenceBudgetTest, KeepsAnswersAfterBuild) {
    auto guard = setBudget(kBudget);
    setRenamePipeline(1);
    const auto remaining = graph->getTypeInferenceBudget_forTest()->getRemaining();

    ASSERT_EQ(graph->getPathType(nullptr, "x").toDebugString(), "number");
    ASSERT_EQ(graph->getPathType(nullptr, "x").toDebugString(), "number");
    ASSERT_EQ(graph->getTypeInferenceBudget_forTest()->getRemaining(), remaining);
}

TEST_F(TypeInferenceBudgetTest, CountsConstantsInGraphSize) {
    auto guard = setBudget(kBudget);
    setPipeline("[{$set: {a: {$literal: {p: 1, q: 2}}}}, {$set: {b: '$a'}}]");

    const auto& budget = *graph->getTypeInferenceBudget_forTest();
    ASSERT_GT(budget.getUsage().graphSize, 0);
    ASSERT_EQ(budget.getRemaining(), kBudget - budget.getUsage().graphSize);
}

TEST_F(TypeInferenceBudgetTest, RefundsRemovedStages) {
    auto guard = setBudget(kBudget);
    setRenamePipeline(10);
    const auto remaining = graph->getTypeInferenceBudget_forTest()->getRemaining();

    graph->resize(std::next(pipeline->getSources().begin(), 6));
    ASSERT_EQ(graph->getTypeInferenceBudget_forTest()->getRemaining(),
              kBudget - renamePipelineCost(5));

    graph->resize(pipeline->getSources().end());
    ASSERT_EQ(graph->getTypeInferenceBudget_forTest()->getRemaining(), remaining);
}

TEST_F(TypeInferenceBudgetTest, SharesBudgetWithSubpipelines) {
    auto guard = setBudget(kBudget);
    setPipeline(R"([
        {$lookup: {from: 'coll_b', as: 'docs', pipeline: [
            {$match: {x: {$_internalSchemaType: 'number'}}}
        ]}}
    ])");

    ASSERT_EQ(graph->getTypeInferenceBudget_forTest()->getUsage().graphSize, kPredicate.objsize());
    graph->resize(pipeline->getSources().begin());
    ASSERT_EQ(graph->getTypeInferenceBudget_forTest()->getUsage().graphSize, 0);
}

TEST_F(TypeInferenceBudgetTest, DisabledBudgetKeepsInference) {
    auto guard = setBudget(0);
    setRenamePipeline(1);

    ASSERT_EQ(graph->getTypeInferenceBudget_forTest(), nullptr);
    ASSERT_EQ(graph->getType_forTest(nullptr, "y0").toDebugString(), "number");
}

}  // namespace
}  // namespace mongo::pipeline::dependency_graph
