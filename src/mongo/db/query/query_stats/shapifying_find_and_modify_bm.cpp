// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/variables.h"
#include "mongo/db/query/collation/collator_factory_mock.h"
#include "mongo/db/query/compiler/parsers/matcher/expression_parser.h"
#include "mongo/db/query/query_bm_constants.h"
#include "mongo/db/query/query_fcv_environment_for_test.h"
#include "mongo/db/query/query_shape/find_and_modify_cmd_shape.h"
#include "mongo/db/query/query_stats/find_and_modify_key.h"
#include "mongo/db/query/write_ops/delete_request_gen.h"
#include "mongo/db/query/write_ops/delete_util.h"
#include "mongo/db/query/write_ops/parsed_find_and_modify.h"
#include "mongo/db/update/update_util.h"
#include "mongo/rpc/metadata/client_metadata.h"
#include "mongo/util/duration.h"

#include <memory>

#include <benchmark/benchmark.h>

namespace mongo {
namespace {

// Different types of shapifying findAndModify benchmarks.
// We have separate benchmarks: one for computing the key and one for computing the hash. The hash
// itself has two variants: the 'SHA256Hash' benchmarks run the FindAndModifyCmdShape override,
// which hashes the stored representative components directly, and the 'SerializeAndSHA256Hash'
// benchmarks run the base Shape implementation (serialize the shape to BSON, then hash), which is
// what findAndModify used before the override; they are kept to quantify what the override saves.
// We compute the hash all the time on the hot path, while $queryStats is sampling only.
enum class ShapifyFindAndModifyTestType : int {
    kGenerateKey = 0,
    kSHA256Hash,
    kSerializeAndSHA256Hash,
};

enum class FindAndModifyBranch : int { kUpdate = 0, kRemove };

void runBenchmark(query_benchmark_constants::QueryComplexity queryComplexity,
                  bool withAllOptionalFields,
                  FindAndModifyBranch branch,
                  ShapifyFindAndModifyTestType testType,
                  benchmark::State& state) {
    QueryFCVEnvironmentForTest::setUp();

    auto serviceCtx = ServiceContext::make();
    auto client = serviceCtx->getService()->makeClient("query_test");

    auto opCtx = client->makeOperationContext();
    ClientMetadata::setFromMetadata(
        opCtx->getClient(), query_benchmark_constants::kMockClientMetadataElem, false);
    // The plain service context has no collator factory; register the mock so the commands with a
    // 'collation' spec can parse.
    CollatorFactoryInterface::set(serviceCtx.get(), std::make_unique<CollatorFactoryMock>());

    BSONObjBuilder cmd;
    cmd.append("findAndModify", "coll");
    cmd.append("query", query_benchmark_constants::queryComplexityToJSON(queryComplexity));
    if (branch == FindAndModifyBranch::kUpdate) {
        cmd.append("update",
                   withAllOptionalFields ? BSON("$set" << BSON("grades.$[g].score" << 1))
                                         : BSON("$set" << BSON("y" << 1)));
        cmd.appendBool("new", true);
    } else {
        cmd.appendBool("remove", true);
    }
    if (withAllOptionalFields) {
        cmd.append("sort", BSON("b" << 1));
        cmd.append("fields", BSON("e" << 1));
        cmd.append("let", BSON("z" << 1));
        cmd.append("collation", BSON("locale" << "fr"));
        if (branch == FindAndModifyBranch::kUpdate) {
            cmd.append("arrayFilters", BSON_ARRAY(BSON("g.kind" << "ok")));
        }
    }
    cmd.append("$db", "test");

    auto request = write_ops::FindAndModifyCommandRequest::parseOwned(cmd.obj());

    auto runtimeConstants = request.getLegacyRuntimeConstants()
        ? request.getLegacyRuntimeConstants()
        : boost::optional<LegacyRuntimeConstants>{Variables::generateRuntimeConstants(opCtx.get())};
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(request.getNamespace())
                      .letParameters(request.getLet())
                      .runtimeConstants(std::move(runtimeConstants))
                      .build();

    // Parse the branch and build the shape once for the hash benchmarks. The per-iteration work is
    // the hash computation itself, which is what runs per command in production. The write requests
    // must outlive the parsed state, which borrows them.
    UpdateRequest updateRequest;
    DeleteRequest deleteRequest;
    boost::optional<ParsedFindAndModify> parsed;
    std::unique_ptr<query_shape::FindAndModifyCmdShape> shape;
    if (branch == FindAndModifyBranch::kUpdate) {
        updateRequest.setNamespaceString(request.getNamespace());
        update::makeUpdateRequest(opCtx.get(), request, boost::none /*explain*/, &updateRequest);
        parsed.emplace(uassertStatusOK(
            parsed_find_and_modify_command::parse(expCtx,
                                                  &request,
                                                  &updateRequest,
                                                  makeExtensionsCallback<ExtensionsCallbackReal>(
                                                      opCtx.get(), &updateRequest.getNsString()))));
        shape = std::make_unique<query_shape::FindAndModifyCmdShape>(
            request, *parsed->getParsedUpdate(), expCtx);
    } else {
        deleteRequest.setNsString(request.getNamespace());
        delete_util::makeDeleteRequest(opCtx.get(), request, false, &deleteRequest);
        parsed.emplace(uassertStatusOK(parsed_find_and_modify_command::parse(
            expCtx,
            &request,
            &deleteRequest,
            makeExtensionsCallback<ExtensionsCallbackReal>(opCtx.get(), &request.getNamespace()))));
        shape = std::make_unique<query_shape::FindAndModifyCmdShape>(
            request, *parsed->getParsedDelete(), expCtx);
    }

    for (auto keepRunning : state) {
        switch (testType) {
            case ShapifyFindAndModifyTestType::kGenerateKey: {
                // Like the update and delete benchmarks, build the shape per iteration: the key
                // takes ownership of it.
                std::unique_ptr<query_shape::Shape> iterShape;
                if (branch == FindAndModifyBranch::kUpdate) {
                    iterShape = std::make_unique<query_shape::FindAndModifyCmdShape>(
                        request, *parsed->getParsedUpdate(), expCtx);
                } else {
                    iterShape = std::make_unique<query_shape::FindAndModifyCmdShape>(
                        request, *parsed->getParsedDelete(), expCtx);
                }
                query_stats::FindAndModifyKey key(expCtx,
                                                  request,
                                                  std::move(iterShape),
                                                  query_benchmark_constants::kCollectionType);
                benchmark::DoNotOptimize(absl::HashOf(key));
                break;
            }
            case ShapifyFindAndModifyTestType::kSHA256Hash:
                benchmark::DoNotOptimize(
                    shape->sha256Hash(opCtx.get(), SerializationContext::stateDefault()));
                break;
            case ShapifyFindAndModifyTestType::kSerializeAndSHA256Hash:
                benchmark::DoNotOptimize(
                    shape->Shape::sha256Hash(opCtx.get(), SerializationContext::stateDefault()));
                break;
            default:
                MONGO_UNREACHABLE_TASSERT(14028901);
        }
    }
}

// Benchmark functions for the update branch.
void BM_FindAndModifyUpdate_ShapifyAndGenerateKey(benchmark::State& state) {
    runBenchmark(static_cast<query_benchmark_constants::QueryComplexity>(state.range(0)),
                 false /*withAllOptionalFields*/,
                 FindAndModifyBranch::kUpdate,
                 ShapifyFindAndModifyTestType::kGenerateKey,
                 state);
}

void BM_FindAndModifyUpdate_ShapifyAndSHA256Hash(benchmark::State& state) {
    runBenchmark(static_cast<query_benchmark_constants::QueryComplexity>(state.range(0)),
                 false /*withAllOptionalFields*/,
                 FindAndModifyBranch::kUpdate,
                 ShapifyFindAndModifyTestType::kSHA256Hash,
                 state);
}

void BM_FindAndModifyUpdate_SerializeAndSHA256Hash(benchmark::State& state) {
    runBenchmark(static_cast<query_benchmark_constants::QueryComplexity>(state.range(0)),
                 false /*withAllOptionalFields*/,
                 FindAndModifyBranch::kUpdate,
                 ShapifyFindAndModifyTestType::kSerializeAndSHA256Hash,
                 state);
}

// Benchmark functions for the remove branch.
void BM_FindAndModifyRemove_ShapifyAndGenerateKey(benchmark::State& state) {
    runBenchmark(static_cast<query_benchmark_constants::QueryComplexity>(state.range(0)),
                 false /*withAllOptionalFields*/,
                 FindAndModifyBranch::kRemove,
                 ShapifyFindAndModifyTestType::kGenerateKey,
                 state);
}

void BM_FindAndModifyRemove_ShapifyAndSHA256Hash(benchmark::State& state) {
    runBenchmark(static_cast<query_benchmark_constants::QueryComplexity>(state.range(0)),
                 false /*withAllOptionalFields*/,
                 FindAndModifyBranch::kRemove,
                 ShapifyFindAndModifyTestType::kSHA256Hash,
                 state);
}

void BM_FindAndModifyRemove_SerializeAndSHA256Hash(benchmark::State& state) {
    runBenchmark(static_cast<query_benchmark_constants::QueryComplexity>(state.range(0)),
                 false /*withAllOptionalFields*/,
                 FindAndModifyBranch::kRemove,
                 ShapifyFindAndModifyTestType::kSerializeAndSHA256Hash,
                 state);
}

// Benchmark functions with every optional field set (sort, fields, let, collation, and
// arrayFilters for the update branch), to exercise the full hash encoding.
void BM_FindAndModifyUpdate_AllOptionalFields_ShapifyAndGenerateKey(benchmark::State& state) {
    runBenchmark(query_benchmark_constants::QueryComplexity::kMildlyComplex,
                 true /*withAllOptionalFields*/,
                 FindAndModifyBranch::kUpdate,
                 ShapifyFindAndModifyTestType::kGenerateKey,
                 state);
}

void BM_FindAndModifyUpdate_AllOptionalFields_ShapifyAndSHA256Hash(benchmark::State& state) {
    runBenchmark(query_benchmark_constants::QueryComplexity::kMildlyComplex,
                 true /*withAllOptionalFields*/,
                 FindAndModifyBranch::kUpdate,
                 ShapifyFindAndModifyTestType::kSHA256Hash,
                 state);
}

void BM_FindAndModifyUpdate_AllOptionalFields_SerializeAndSHA256Hash(benchmark::State& state) {
    runBenchmark(query_benchmark_constants::QueryComplexity::kMildlyComplex,
                 true /*withAllOptionalFields*/,
                 FindAndModifyBranch::kUpdate,
                 ShapifyFindAndModifyTestType::kSerializeAndSHA256Hash,
                 state);
}

void BM_FindAndModifyRemove_AllOptionalFields_ShapifyAndGenerateKey(benchmark::State& state) {
    runBenchmark(query_benchmark_constants::QueryComplexity::kMildlyComplex,
                 true /*withAllOptionalFields*/,
                 FindAndModifyBranch::kRemove,
                 ShapifyFindAndModifyTestType::kGenerateKey,
                 state);
}

void BM_FindAndModifyRemove_AllOptionalFields_ShapifyAndSHA256Hash(benchmark::State& state) {
    runBenchmark(query_benchmark_constants::QueryComplexity::kMildlyComplex,
                 true /*withAllOptionalFields*/,
                 FindAndModifyBranch::kRemove,
                 ShapifyFindAndModifyTestType::kSHA256Hash,
                 state);
}

void BM_FindAndModifyRemove_AllOptionalFields_SerializeAndSHA256Hash(benchmark::State& state) {
    runBenchmark(query_benchmark_constants::QueryComplexity::kMildlyComplex,
                 true /*withAllOptionalFields*/,
                 FindAndModifyBranch::kRemove,
                 ShapifyFindAndModifyTestType::kSerializeAndSHA256Hash,
                 state);
}

#define QUERY_COMPLEXITY_ARGS()                                                                \
    ArgNames({"queryComplexity"})                                                              \
        ->Args({static_cast<int>(query_benchmark_constants::QueryComplexity::kIDHack)})        \
        ->Args({static_cast<int>(query_benchmark_constants::QueryComplexity::kMildlyComplex)}) \
        ->Args({static_cast<int>(query_benchmark_constants::QueryComplexity::kMkComplex)})     \
        ->Args({static_cast<int>(query_benchmark_constants::QueryComplexity::kVeryComplex)})   \
        ->Threads(1)

BENCHMARK(BM_FindAndModifyUpdate_ShapifyAndGenerateKey)->QUERY_COMPLEXITY_ARGS();
BENCHMARK(BM_FindAndModifyUpdate_ShapifyAndSHA256Hash)->QUERY_COMPLEXITY_ARGS();
BENCHMARK(BM_FindAndModifyUpdate_SerializeAndSHA256Hash)->QUERY_COMPLEXITY_ARGS();
BENCHMARK(BM_FindAndModifyRemove_ShapifyAndGenerateKey)->QUERY_COMPLEXITY_ARGS();
BENCHMARK(BM_FindAndModifyRemove_ShapifyAndSHA256Hash)->QUERY_COMPLEXITY_ARGS();
BENCHMARK(BM_FindAndModifyRemove_SerializeAndSHA256Hash)->QUERY_COMPLEXITY_ARGS();

BENCHMARK(BM_FindAndModifyUpdate_AllOptionalFields_ShapifyAndGenerateKey)->Threads(1);
BENCHMARK(BM_FindAndModifyUpdate_AllOptionalFields_ShapifyAndSHA256Hash)->Threads(1);
BENCHMARK(BM_FindAndModifyUpdate_AllOptionalFields_SerializeAndSHA256Hash)->Threads(1);
BENCHMARK(BM_FindAndModifyRemove_AllOptionalFields_ShapifyAndGenerateKey)->Threads(1);
BENCHMARK(BM_FindAndModifyRemove_AllOptionalFields_ShapifyAndSHA256Hash)->Threads(1);
BENCHMARK(BM_FindAndModifyRemove_AllOptionalFields_SerializeAndSHA256Hash)->Threads(1);

}  // namespace
}  // namespace mongo
