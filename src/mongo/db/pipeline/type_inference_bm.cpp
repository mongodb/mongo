// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/pipeline_optimization_bm_fixture.h"
#include "mongo/db/query/compiler/dependency_analysis/pipeline_dependency_graph.h"
#include "mongo/db/query/compiler/type_system/expression_typing.h"
#include "mongo/db/query/compiler/type_system/matcher_typing.h"
#include "mongo/db/query/compiler/type_system/type.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/util/assert_util.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>
#include <fmt/format.h>

namespace mongo {
namespace {

namespace ts = pipeline::type_system;
using DependencyGraph = pipeline::dependency_graph::DependencyGraph;

struct BoundaryCase {
    BSONObj predicate;
    ts::Type input;
};

// The total number of represented fields includes the common prefix components. For example,
// `makeBoundaryCase(6, 3, 20, 2)` generates an output predicate shaped like:
// {$or: [
//   {$and: [{"x.p.aaaaaaaaaaaaa000": {$type: "string"}}, ...]},
//   {$and: [{"x.p.aaaaaaaaaaaaa000": {$type: "number"}}, ...]}
// ]}
BoundaryCase makeBoundaryCase(
    size_t fields, size_t depth, size_t pathBytes, size_t branches, size_t repeats = 1) {
    const size_t leaves = fields - (depth - 1);
    const size_t leafBytes = pathBytes - 2 * (depth - 1);
    std::string prefix;
    for (size_t i = 1; i < depth; ++i) {
        prefix += i == 1 ? "x." : "p.";
    }

    std::vector<std::string> names;
    ts::Type input = ts::Type::anyObject();
    for (size_t i = 0; i < leaves; ++i) {
        auto suffix = fmt::format("{:03}", i);
        names.push_back(std::string(leafBytes - suffix.size(), 'a') + suffix);
        input.setField(names.back(), ts::Type::anyScalar());
    }
    for (size_t i = depth - 1; i > 0; --i) {
        auto parent = ts::Type::anyObject();
        parent.setField(i == 1 ? "x" : "p", std::move(input));
        input = std::move(parent);
    }

    BSONArrayBuilder alternatives;
    for (size_t branch = 0; branch < branches; ++branch) {
        BSONArrayBuilder predicates;
        for (size_t repeat = 0; repeat < repeats; ++repeat) {
            for (const auto& name : names) {
                predicates.append(
                    BSON((prefix + name) << BSON("$type" << (branch % 2 ? "number" : "string"))));
            }
        }
        alternatives.append(BSON("$and" << predicates.arr()));
    }
    return {BSON("$or" << alternatives.arr()), std::move(input)};
}

class TypeInferenceBMFixture : public PipelineOptimizationBMFixture {
protected:
    void runSharedBranch(benchmark::State& state) {
        auto testCase =
            makeBoundaryCase(state.range(0), state.range(1), state.range(2), state.range(3));
        auto match = DocumentSourceMatch::create(testCase.predicate, expCtx);
        for (auto keepRunning : state) {
            benchmark::DoNotOptimize(
                ts::narrowType(testCase.input, match->getMatchExpression(), true));
        }
    }
};

// Measure a single path operation, excluding construction of the path and input type.
BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_SinglePath)(benchmark::State& state) {
    const auto depth = static_cast<size_t>(state.range(0));
    const auto width = static_cast<size_t>(state.range(1));
    const auto componentBytes = static_cast<size_t>(state.range(2));
    const auto componentPrefix = std::string(componentBytes - 4, 'a');
    const auto target = componentPrefix + "0000";
    std::string path;
    for (size_t i = 0; i < depth; ++i) {
        if (i) {
            path += '.';
        }
        path += target;
    }

    ts::Type input = ts::Type::anyScalar();
    for (size_t i = 0; i < depth; ++i) {
        auto parent = ts::Type::anyObject();
        for (size_t j = 1; j < width; ++j) {
            parent.setField(componentPrefix + fmt::format("{:04}", j), ts::Type::null());
        }
        parent.setField(target, std::move(input));
        input = std::move(parent);
    }
    const FieldPath fieldPath(path);
    const ElementPath elementPath(path, ElementPath::LeafArrayBehavior::kTraverse);
    const ts::Type constraint(BSONType::numberInt, ts::Extent::kAll);
    for (auto keepRunning : state) {
        if (state.range(3) == 0) {
            benchmark::DoNotOptimize(ts::expression::traversePath(
                input, fieldPath, ts::expression::PathSemantics::kFieldPath));
        } else {
            benchmark::DoNotOptimize(ts::matcher::narrowPath(input, elementPath, constraint, true));
        }
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_SinglePath)
    ->ArgNames({"depth", "fieldsPerObject", "componentBytes", "operation"})
    ->ArgsProduct({{1, 2, 4, 8, 16, 32, 64}, {1}, {16}, {0, 1}})
    ->ArgsProduct({{4}, {1}, {4, 16, 64, 128, 512}, {0, 1}})
    ->ArgsProduct({{4}, {4, 16, 64, 256}, {16}, {0, 1}})
    ->Unit(benchmark::kMicrosecond);

// Each child constrains the same path, keeping shape and path depth fixed.
BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_LogicalSamePath)(benchmark::State& state) {
    BSONArrayBuilder children;
    for (int64_t i = 0; i < state.range(0); ++i) {
        children.append(BSON("x.y.z" << BSON("$type" << "number")));
    }
    const auto predicate = BSON((state.range(1) == 0 ? "$and" : "$or") << children.arr());
    auto match = DocumentSourceMatch::create(predicate, expCtx);
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(
            ts::narrowType(ts::Type::anyObject(), match->getMatchExpression(), true));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_LogicalSamePath)
    ->ArgNames({"children", "operator"})
    ->ArgsProduct({{1, 2, 4, 8, 16, 32, 64, 128}, {0, 1}})
    ->Unit(benchmark::kMicrosecond);

// Each branch narrows the same shared wide input, forcing copy-on-write and shape merges.
BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_SharedBranchBoundary)(benchmark::State& state) {
    runSharedBranch(state);
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_SharedBranchBoundary)
    ->ArgNames({"fields", "depth", "pathBytes", "branches"})
    ->ArgsProduct({{31, 32, 33}, {7, 8, 9}, {127, 128, 129}, {7, 8, 9}})
    ->Unit(benchmark::kMicrosecond);

BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_SharedBranchScale)(benchmark::State& state) {
    runSharedBranch(state);
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_SharedBranchScale)
    ->ArgNames({"fields", "depth", "pathBytes", "branches"})
    // Arguments are: represented fields (including common prefixes), path depth in components,
    // path length in bytes, and number of alternative branches.
    // Keep three parameters fixed while varying the fourth.
    ->Args({16, 8, 128, 8})
    ->Args({32, 8, 128, 8})
    ->Args({64, 8, 128, 8})
    ->Args({128, 8, 128, 8})
    ->Args({32, 2, 128, 8})
    ->Args({32, 4, 128, 8})
    ->Args({32, 12, 128, 8})
    ->Args({32, 16, 128, 8})
    ->Args({32, 24, 128, 8})
    ->Args({32, 8, 32, 8})
    ->Args({32, 8, 64, 8})
    ->Args({32, 8, 256, 8})
    ->Args({32, 8, 512, 8})
    ->Args({32, 8, 128, 1})
    ->Args({32, 8, 128, 2})
    ->Args({32, 8, 128, 4})
    ->Args({32, 8, 128, 16})
    // Sample around a provisional 1 ms per-inference reference, including combined growth.
    ->Args({40, 8, 128, 8})
    ->Args({48, 8, 128, 8})
    ->Args({32, 8, 128, 10})
    ->Args({32, 8, 128, 12})
    ->Args({40, 8, 128, 12})
    ->Args({48, 8, 128, 12})
    // Complete the fields-by-branches grid for an interpolated 1 ms contour.
    ->Args({36, 8, 128, 8})
    ->Args({36, 8, 128, 10})
    ->Args({36, 8, 128, 12})
    ->Args({40, 8, 128, 10})
    ->Args({44, 8, 128, 8})
    ->Args({44, 8, 128, 10})
    ->Args({44, 8, 128, 12})
    ->Args({48, 8, 128, 10})
    // Broaden the plotted fields-by-branches region.
    ->Args({16, 8, 128, 2})
    ->Args({16, 8, 128, 4})
    ->Args({16, 8, 128, 12})
    ->Args({16, 8, 128, 16})
    ->Args({24, 8, 128, 2})
    ->Args({24, 8, 128, 4})
    ->Args({24, 8, 128, 8})
    ->Args({24, 8, 128, 12})
    ->Args({24, 8, 128, 16})
    ->Args({40, 8, 128, 2})
    ->Args({40, 8, 128, 4})
    ->Args({40, 8, 128, 16})
    ->Args({48, 8, 128, 2})
    ->Args({48, 8, 128, 4})
    ->Args({48, 8, 128, 16})
    ->Args({64, 8, 128, 2})
    ->Args({64, 8, 128, 4})
    ->Args({64, 8, 128, 12})
    ->Args({64, 8, 128, 16})
    ->Args({16, 8, 128, 1})
    ->Args({16, 8, 128, 10})
    ->Args({24, 8, 128, 1})
    ->Args({24, 8, 128, 10})
    ->Args({36, 8, 128, 1})
    ->Args({36, 8, 128, 2})
    ->Args({36, 8, 128, 4})
    ->Args({36, 8, 128, 16})
    ->Args({40, 8, 128, 1})
    ->Args({44, 8, 128, 1})
    ->Args({44, 8, 128, 2})
    ->Args({44, 8, 128, 4})
    ->Args({44, 8, 128, 16})
    ->Args({48, 8, 128, 1})
    ->Args({64, 8, 128, 1})
    ->Args({64, 8, 128, 10})
    ->Unit(benchmark::kMicrosecond);

// Validator inference has no path filter and grows the shape from an unconstrained document.
BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_ValidatorInference)(benchmark::State& state) {
    auto testCase = makeBoundaryCase(state.range(0), 8, 128, state.range(1));
    auto match = DocumentSourceMatch::create(testCase.predicate, expCtx);
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(
            ts::narrowType(ts::Type::anyObject(), match->getMatchExpression(), true));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_ValidatorInference)
    ->ArgNames({"fields", "branches"})
    ->ArgsProduct({{8, 16, 32, 64}, {1, 8}})
    ->Unit(benchmark::kMicrosecond);

BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_RepeatedPredicates)(benchmark::State& state) {
    auto testCase = makeBoundaryCase(32, 8, 128, state.range(0), state.range(1));
    auto match = DocumentSourceMatch::create(testCase.predicate, expCtx);
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(ts::narrowType(testCase.input, match->getMatchExpression(), true));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_RepeatedPredicates)
    ->ArgNames({"branches", "repeats"})
    ->ArgsProduct({{1, 8}, {1, 8, 32}})
    ->Unit(benchmark::kMicrosecond);

BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_NestedBranches)(benchmark::State& state) {
    auto testCase = makeBoundaryCase(32, 8, 128, 1);
    BSONObj predicate = testCase.predicate;
    for (int64_t i = 0; i < state.range(0); ++i) {
        predicate = BSON("$or" << BSON_ARRAY(predicate << testCase.predicate));
    }
    auto match = DocumentSourceMatch::create(predicate, expCtx);
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(ts::narrowType(testCase.input, match->getMatchExpression(), true));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_NestedBranches)
    ->ArgNames({"depth"})
    ->Arg(1)
    ->Arg(4)
    ->Arg(8)
    ->Unit(benchmark::kMicrosecond);

// Measure the cost of filtering unrelated predicates inside $expr.
BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_ExprUnrelatedPredicates)(benchmark::State& state) {
    BSONArrayBuilder predicates;
    for (int64_t i = 0; i < state.range(0); ++i) {
        predicates.append(BSON("$eq" << BSON_ARRAY(fmt::format("$unrelated{}", i) << 1)));
    }
    auto match =
        DocumentSourceMatch::create(BSON("$expr" << BSON("$and" << predicates.arr())), expCtx);
    const FieldRef filterPath("x");
    const PathView filterPathView(filterPath);
    const ts::PathFilter filter{filterPathView, true};
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(
            ts::narrowType(ts::Type::anyObject(), match->getMatchExpression(), true, filter));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_ExprUnrelatedPredicates)
    ->ArgNames({"predicates"})
    ->Arg(32)
    ->Arg(128)
    ->Arg(512)
    ->Unit(benchmark::kMicrosecond);

// Converting a constant recursively represents its object fields, even when only its BSON type
// is subsequently needed.
BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_TypeFromObjectConstant)(benchmark::State& state) {
    BSONObjBuilder fields;
    for (int64_t i = 0; i < state.range(0); ++i) {
        fields.append(fmt::format("field{:04}", i), 1);
    }
    BSONObj object = fields.obj();
    for (int64_t i = 1; i < state.range(1); ++i) {
        object = BSON("nested" << object);
    }
    const Value value{Document(object)};
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(ts::Type::fromValue(value));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_TypeFromObjectConstant)
    ->ArgNames({"fields", "depth"})
    ->ArgsProduct({{32, 128, 512}, {1, 8}})
    ->Unit(benchmark::kMicrosecond);

BENCHMARK_DEFINE_F(TypeInferenceBMFixture, BM_ExpressionObjectComparison)(benchmark::State& state) {
    BSONObjBuilder fields;
    for (int64_t i = 0; i < state.range(0); ++i) {
        fields.append(fmt::format("field{:04}", i), 1);
    }
    auto expression = Expression::parseExpression(
        expCtx.get(),
        BSON("$eq" << BSON_ARRAY("$x" << BSON("$const" << fields.obj()))),
        expCtx->variablesParseState);
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(ts::narrowType(ts::Type::anyObject(), expression.get(), true));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceBMFixture, BM_ExpressionObjectComparison)
    ->ArgNames({"fields"})
    ->Arg(32)
    ->Arg(128)
    ->Arg(512)
    ->Unit(benchmark::kMicrosecond);

class TypeInferenceGraphBMFixture : public PipelineOptimizationBMFixture {
public:
    void SetUp(benchmark::State& state) override {
        PipelineOptimizationBMFixture::SetUp(state);
        _originalTypeInference =
            feature_flags::gFeatureFlagQueryTypeInference.getForServerParameter();
        feature_flags::gFeatureFlagQueryTypeInference.setForServerParameter(state.range(1));
    }

    void TearDown(benchmark::State& state) override {
        feature_flags::gFeatureFlagQueryTypeInference.setForServerParameter(_originalTypeInference);
        PipelineOptimizationBMFixture::TearDown(state);
    }

protected:
    /// Builds the graph with a type inference budget. Zero means unlimited budget.
    void runBudgetedBuild(benchmark::State& state, const std::vector<BSONObj>& stages, int budget) {
        QueryKnobGuardForTest budgetGuard{
            expCtx->getOperationContext(), "internalPipelineTypeInferenceBudget", budget};
        auto pipeline =
            pipeline_factory::makePipeline(stages, expCtx, pipeline_factory::kOptionsMinimal);
        int64_t used = 0;
        for (auto keepRunning : state) {
            DependencyGraph graph(pipeline->getSources(),
                                  pipeline->getContext()->getNamespaceString(),
                                  pipeline::dependency_graph::CollectionMetadataAccessor{*expCtx});
            if (const auto* typeInferenceBudget = graph.getTypeInferenceBudget_forTest()) {
                used = budget - typeInferenceBudget->getRemaining();
            }
            benchmark::DoNotOptimize(graph);
        }
        state.counters["budgetUsed"] = used;
    }

private:
    bool _originalTypeInference{};
};

// Time one public path-type lookup on a prebuilt graph, including getDocumentType().
BENCHMARK_DEFINE_F(TypeInferenceGraphBMFixture, BM_GetPathType)(benchmark::State& state) {
    std::string path = "x";
    for (int64_t i = 1; i < state.range(0); ++i) {
        path += ".p";
    }

    BSONArrayBuilder children;
    for (int64_t i = 0; i < state.range(2); ++i) {
        children.append(BSON(path << BSON("$type" << "number")));
    }
    const auto predicate = BSON((state.range(4) == 0 ? "$and" : "$or") << children.arr());
    std::vector<BSONObj> stages;
    for (int64_t i = 0; i < state.range(3); ++i) {
        stages.push_back(BSON("$match" << predicate));
    }
    auto pipeline =
        pipeline_factory::makePipeline(stages, expCtx, pipeline_factory::kOptionsMinimal);
    DependencyGraph graph(pipeline->getSources(), pipeline->getContext()->getNamespaceString());
    invariant(graph.getPossiblyNarrowingStages_forTest(nullptr, path).size() == stages.size());
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(graph.getPathType(nullptr, path));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceGraphBMFixture, BM_GetPathType)
    ->ArgNames({"depth", "typeInference", "children", "stages", "operator"})
    ->ArgsProduct({{1, 2, 8, 16, 32}, {0, 1}, {8}, {1}, {0, 1}})
    ->ArgsProduct({{4, 64}, {0}, {8}, {1}, {0, 1}})
    ->ArgsProduct({{4}, {1}, {1, 2, 4, 8, 16, 32, 64}, {1}, {0, 1}})
    ->ArgsProduct({{4}, {1}, {1}, {2, 4, 8, 16, 32, 64}, {0}})
    ->Unit(benchmark::kMicrosecond);

// Compare the graph lookup with individual operations on the same path and input type.
BENCHMARK_DEFINE_F(TypeInferenceGraphBMFixture,
                   BM_GetPathTypeComponentLength)(benchmark::State& state) {
    const auto component = std::string(static_cast<size_t>(state.range(0)) - 4, 'a') + "0000";
    const auto path = fmt::format("{0}.{0}.{0}.{0}", component);
    auto input = ts::Type::anyScalar();
    for (size_t i = 0; i < 4; ++i) {
        auto parent = ts::Type::anyObject();
        parent.setField(component, std::move(input));
        input = std::move(parent);
    }

    auto pipeline =
        pipeline_factory::makePipeline({BSON("$match" << BSON(path << BSON("$type" << "int")))},
                                       expCtx,
                                       pipeline_factory::kOptionsMinimal);
    const auto topLevelType = input.getField(component);
    pipeline::dependency_graph::CollectionMetadataAccessor metadata(
        pipeline::dependency_graph::defaultCanPathBeArray,
        [topLevelType](std::string_view, const NamespaceString&) { return topLevelType; });
    DependencyGraph graph(
        pipeline->getSources(), pipeline->getContext()->getNamespaceString(), std::move(metadata));
    const FieldPath fieldPath(path);
    const FieldRef fieldRef(path);
    const ElementPath elementPath(path, ElementPath::LeafArrayBehavior::kTraverse);
    const ts::Type constraint(BSONType::numberInt, ts::Extent::kAll);
    auto narrowed = ts::matcher::narrowPath(input, elementPath, constraint, true);
    invariant(graph.getPathType(nullptr, path) ==
              ts::Type(ts::getPathType(narrowed, fieldRef).getTypeSet_forTest()));
    for (auto keepRunning : state) {
        switch (state.range(2)) {
            case 0:
                benchmark::DoNotOptimize(graph.getPathType(nullptr, path));
                break;
            case 1:
                benchmark::DoNotOptimize(
                    ts::matcher::narrowPath(input, elementPath, constraint, true));
                break;
            case 2:
                benchmark::DoNotOptimize(ts::getPathType(input, fieldRef));
                break;
            case 3:
                benchmark::DoNotOptimize(ts::expression::traversePath(
                    input, fieldPath, ts::expression::PathSemantics::kFieldPath));
                break;
        }
    }
}
BENCHMARK_REGISTER_F(TypeInferenceGraphBMFixture, BM_GetPathTypeComponentLength)
    ->ArgNames({"componentBytes", "typeInference", "operation"})
    ->ArgsProduct({{4, 16, 64, 128, 512}, {1}, {0, 1, 2, 3}})
    ->Unit(benchmark::kMicrosecond);

// Repeated renames trigger full type inference over the same branching match.
BENCHMARK_DEFINE_F(TypeInferenceGraphBMFixture, BM_RepeatedWideInference)(benchmark::State& state) {
    auto testCase = makeBoundaryCase(32, 8, 128, 8);
    std::vector<BSONObj> stages{BSON("$match" << testCase.predicate)};
    for (int64_t i = 0; i < state.range(0); ++i) {
        stages.push_back(BSON("$set" << BSON(fmt::format("y{}", i) << "$x")));
    }
    auto pipeline =
        pipeline_factory::makePipeline(stages, expCtx, pipeline_factory::kOptionsMinimal);
    for (auto keepRunning : state) {
        benchmark::DoNotOptimize(
            DependencyGraph(pipeline->getSources(), pipeline->getContext()->getNamespaceString()));
    }
}
BENCHMARK_REGISTER_F(TypeInferenceGraphBMFixture, BM_RepeatedWideInference)
    ->ArgNames({"renames", "typeInference"})
    ->ArgsProduct({{1, 8, 32, 100}, {0, 1}})
    ->Unit(benchmark::kMicrosecond);

BSONObj makeObjectConstant(int64_t fields) {
    BSONObjBuilder builder;
    for (int64_t i = 0; i < fields; ++i) {
        builder.append(fmt::format("field{}", i), i);
    }
    return BSON("$literal" << builder.obj());
}

void appendRenames(std::vector<BSONObj>& stages, std::string_view path, int64_t renames) {
    for (int64_t i = 0; i < renames; ++i) {
        stages.push_back(BSON("$set" << BSON(fmt::format("y{}", i) << fmt::format("${}", path))));
    }
}

// Each rename converts the constant to a type again, which the budget charges by its bytes.
BENCHMARK_DEFINE_F(TypeInferenceGraphBMFixture, BM_RenamedConstant)(benchmark::State& state) {
    std::vector<BSONObj> stages{BSON("$set" << BSON("x" << makeObjectConstant(state.range(0))))};
    appendRenames(stages, "x", state.range(2));
    runBudgetedBuild(state, stages, state.range(3));
}

// Each rename narrows by the $expr, converting its constant to a type again.
BENCHMARK_DEFINE_F(TypeInferenceGraphBMFixture, BM_ConstantInExpr)(benchmark::State& state) {
    std::vector<BSONObj> stages{BSON(
        "$match" << BSON(
            "$expr" << BSON("$eq" << BSON_ARRAY("$x" << makeObjectConstant(state.range(0))))))};
    appendRenames(stages, "x", state.range(2));
    runBudgetedBuild(state, stages, state.range(3));
}

// Arguments are: constant fields, type inference, renames, and budget, where zero means unlimited.
void constantArgs(benchmark::internal::Benchmark* b) {
    b->ArgNames({"fields", "typeInference", "renames", "budget"})
        ->ArgsProduct({{10'000, 100'000}, {1}, {1, 100}, {0, 10'000'000, 100'000'000}})
        ->Iterations(1)
        ->Unit(benchmark::kMillisecond);
}
BENCHMARK_REGISTER_F(TypeInferenceGraphBMFixture, BM_RenamedConstant)->Apply(constantArgs);
BENCHMARK_REGISTER_F(TypeInferenceGraphBMFixture, BM_ConstantInExpr)->Apply(constantArgs);

}  // namespace
}  // namespace mongo
