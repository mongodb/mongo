// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/expression_context.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/logical_time.h"
#include "mongo/db/memory_tracking/memory_usage_tracker.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/accumulator_percentile.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/pipeline/process_interface/stub_mongo_process_interface.h"
#include "mongo/db/query/compiler/metadata/schema_type_info.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/transport/mock_session.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/string_map.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <array>
#include <barrier>
#include <thread>
#include <utility>
#include <vector>


namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

using ExpressionContextTest = ServiceContextTest;

TEST_F(ExpressionContextTest, MqlJsEngineGapFeatureFlagIsSafeForConcurrentFirstAccess) {
    constexpr size_t kThreads = 8;
    constexpr size_t kContexts = 1024;

    auto opCtx = makeOperationContext();
    for (const bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag{"featureFlagMqlJsEngineGap", enabled};
        const bool expected =
            feature_flags::gFeatureFlagMqlJsEngineGap.isEnabledUseLatestFCVWhenUninitialized(
                kNoVersionContext, serverGlobalParams.featureCompatibility.acquireFCVSnapshot());

        std::vector<boost::intrusive_ptr<ExpressionContext>> contexts;
        for (size_t i = 0; i < kContexts; ++i) {
            auto expCtx =
                ExpressionContextBuilder{}
                    .opCtx(opCtx.get())
                    .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                    .build();
            // Use the detached-context setup already supported for profile filters. Only the
            // feature-flag accessor is exercised here, independently of expression evaluation.
            expCtx->setIsProfileFilter(true);
            expCtx->setOperationContext(nullptr);
            contexts.push_back(std::move(expCtx));
        }

        std::array<std::array<bool, kContexts>, kThreads> results{};
        std::barrier start(kThreads);
        std::vector<std::thread> threads;
        for (size_t thread = 0; thread < kThreads; ++thread) {
            threads.emplace_back([&, thread] {
                start.arrive_and_wait();
                for (size_t i = 0; i < kContexts; ++i) {
                    results[thread][i] = contexts[i]->isFeatureFlagMqlJsEngineGapEnabled();
                }
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
        for (const auto& threadResults : results) {
            for (const bool result : threadResults) {
                ASSERT_EQ(result, expected);
            }
        }
    }
}

TEST_F(ExpressionContextTest, MqlJsEngineGapFeatureFlagIsCached) {
    unittest::ServerParameterGuard disabled{"featureFlagMqlJsEngineGap", false};
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .build();
    expCtx->setIsProfileFilter(true);
    expCtx->setOperationContext(nullptr);

    ASSERT_FALSE(expCtx->isFeatureFlagMqlJsEngineGapEnabled());
    {
        unittest::ServerParameterGuard enabled{"featureFlagMqlJsEngineGap", true};
        ASSERT_FALSE(expCtx->isFeatureFlagMqlJsEngineGapEnabled());
    }
}

TEST_F(ExpressionContextTest, PercentileParseOnDetachedExpCtxToleratesNullOpCtx) {
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .build();
    expCtx->setIsProfileFilter(true);
    expCtx->setOperationContext(nullptr);
    VariablesParseState vps = expCtx->variablesParseState;

    {
        unittest::ServerParameterGuard flagDisabled{"featureFlagAccuratePercentiles", false};
        auto percentileObj =
            fromjson("{$percentile: {input: '$x', p: [0.5], method: 'approximate'}}");
        auto result = AccumulatorPercentile::parsePercentileAndMethod(
            expCtx.get(), percentileObj.firstElement(), vps);
        ASSERT_EQUALS(PercentileMethodEnum::kApproximate, result.second);

        auto medianObj = fromjson("{$median: {input: '$x', method: 'approximate'}}");
        auto medianResult = AccumulatorMedian::parsePercentileAndMethod(
            expCtx.get(), medianObj.firstElement(), vps);
        ASSERT_EQUALS(PercentileMethodEnum::kApproximate, medianResult.second);
    }

    {
        // With the flag enabled, the kNoVersionContext fallback must still consult the flag
        // (through the global FCV snapshot) and admit non-approximate methods.
        unittest::ServerParameterGuard flagEnabled{"featureFlagAccuratePercentiles", true};
        auto discreteObj = fromjson("{$percentile: {input: '$x', p: [0.5], method: 'discrete'}}");
        auto discreteResult = AccumulatorPercentile::parsePercentileAndMethod(
            expCtx.get(), discreteObj.firstElement(), vps);
        ASSERT_EQUALS(PercentileMethodEnum::kDiscrete, discreteResult.second);
    }
}

TEST_F(ExpressionContextTest, AdoptsOpCtxInstalledIFRContext) {
    // When no IFRContext is threaded in and the opCtx already has one installed, the
    // ExpressionContext must adopt that same instance (by identity), so a flag disabled on the
    // operation's context is observed here and by the egress metadata hook.
    auto opCtx = makeOperationContext();
    auto installed = IncrementalFeatureRolloutContext::forTest({});
    IncrementalFeatureRolloutContext::set(opCtx.get(), installed);

    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
                      .build();

    ASSERT_EQ(expCtx->getIfrContext().get(), installed.get());
}

TEST_F(ExpressionContextTest, BindsToOpCtxPerOperationIFRContext) {
    // When none is threaded in, the ctor sources the context from get(opCtx), binding this
    // ExpressionContext to the single per-operation IFRContext. A flag disabled on that context
    // (e.g. by an IFR retry) is therefore observed here and by the egress metadata hook.
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
                      .build();

    ASSERT(expCtx->getIfrContext());
    ASSERT_EQ(expCtx->getIfrContext().get(),
              IncrementalFeatureRolloutContext::get(opCtx.get()).get());
}

TEST_F(ExpressionContextTest, CanPathBeArrayForNssDefaultsToTrueWithNoMetadata) {
    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    ASSERT_TRUE(expCtx->canPathBeArrayForNss(FieldPath("a"), nss));
    // Namespaces with no registered metadata at all are also conservatively treated as arrays.
    ASSERT_TRUE(expCtx->canPathBeArrayForNss(
        FieldPath("a"), NamespaceString::createNamespaceString_forTest("test"sv, "other"sv)));
}

TEST_F(ExpressionContextTest, CanPathBeArrayForNssUsesSchemaTypeInfoWhenPathArraynessAbsent) {
    using namespace pipeline::type_system;

    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    auto schemaTypeInfo = std::make_shared<SchemaTypeInfo>(
        Type::object({{"a", Type(BSONType::string, Extent::kAll)}}, Open::kYes));
    expCtx->setSchemaTypeInfoForNss(nss, schemaTypeInfo);

    // The validator-derived type guarantees 'a' is a string, so it cannot be an array.
    ASSERT_FALSE(expCtx->canPathBeArrayForNss(FieldPath("a"), nss));
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
    // Only the validator proved this, so the PathArraynessChecker must not monitor the path.
    ASSERT_FALSE(expCtx->getNonArrayPathsForNss().contains(nss));

    // An unnamed field defaults to open/any, so it could still be an array.
    ASSERT_TRUE(expCtx->canPathBeArrayForNss(FieldPath("b"), nss));
}

TEST_F(ExpressionContextTest, CanPathBeArrayForNssRecordsPathArraynessConsumptionSeparately) {
    using namespace pipeline::type_system;

    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    auto pathArrayness = std::make_shared<PathArrayness>();
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("a" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    expCtx->setPathArraynessForNss(nss, pathArrayness);

    // 'a' is proven non-array by the index, so the schema must not be credited for it.
    ASSERT_FALSE(expCtx->canPathBeArrayForNss(FieldPath("a"), nss));
    ASSERT_FALSE(expCtx->hasUsedSchemaTypeInfo());
    const auto& nonArrayPaths = expCtx->nonArrayPathsForNss(nss);
    ASSERT(std::any_of(nonArrayPaths.begin(), nonArrayPaths.end(), [](const FieldPath& path) {
        return path.fullPath() == "a";
    }));
}

TEST_F(ExpressionContextTest, CanPathBeArrayForNssReturnsTrueWhenSchemaTypeInfoAllowsArray) {
    using namespace pipeline::type_system;

    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    // No PathArrayness registered for 'nss', so only SchemaTypeInfo can rule out an array.
    auto schemaTypeInfo = std::make_shared<SchemaTypeInfo>(
        Type::object({{"a", Type(BSONType::array, Extent::kAll)}}, Open::kYes));
    expCtx->setSchemaTypeInfoForNss(nss, schemaTypeInfo);

    // The validator-derived type says 'a' can be an array, so the combined result must too.
    ASSERT_TRUE(expCtx->canPathBeArrayForNss(FieldPath("a"), nss));
    // A conservative "can be an array" answer drives no rewrite, so the schema is not marked used
    // and the query does not become schema-dependent.
    ASSERT_FALSE(expCtx->hasUsedSchemaTypeInfo());
}

TEST_F(ExpressionContextTest, CanPathBeArrayForNssFallsBackToSchemaWhenPathArraynessCannotProveIt) {
    using namespace pipeline::type_system;

    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    // The index covers 'b', so PathArrayness knows nothing about 'a' and cannot rule out an array.
    auto pathArrayness = std::make_shared<PathArrayness>();
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("b" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    expCtx->setPathArraynessForNss(nss, pathArrayness);
    expCtx->setSchemaTypeInfoForNss(
        nss,
        std::make_shared<SchemaTypeInfo>(
            Type::object({{"a", Type(BSONType::string, Extent::kAll)}}, Open::kYes)));

    ASSERT_FALSE(expCtx->canPathBeArrayForNss(FieldPath("a"), nss));
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
    // Only the validator proved this, so the PathArraynessChecker must not monitor the path.
    const auto& nonArrayPaths = expCtx->nonArrayPathsForNss(nss);
    ASSERT(std::none_of(nonArrayPaths.begin(), nonArrayPaths.end(), [](const FieldPath& path) {
        return path.fullPath() == "a";
    }));
}

TEST_F(ExpressionContextTest, CopiedContextInheritsSchemaTypeInfoAndSharesUsage) {
    using namespace pipeline::type_system;

    unittest::ServerParameterGuard typeInferenceFlag{"featureFlagQueryTypeInference", true};

    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();
    expCtx->setSchemaTypeInfoForNss(
        nss,
        std::make_shared<SchemaTypeInfo>(
            Type::object({{"a", Type(BSONType::string, Extent::kAll)}}, Open::kYes)));

    // Sub-pipeline contexts ($lookup, $unionWith) must see the same validator-derived metadata.
    auto copy = makeCopyFromExpressionContext(expCtx, nss);
    ASSERT_TRUE(copy->hasSchemaTypeInfoForNss(nss));
    ASSERT_FALSE(copy->canPathBeArrayForNss(FieldPath("a"), nss));

    // Consumption on the copy must be visible to the parent, which owns plan invalidation.
    ASSERT_TRUE(copy->hasUsedSchemaTypeInfo());
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
}

TEST_F(ExpressionContextTest, MergeSchemaTypeInfoUsageFromPropagatesAcrossUnrelatedContexts) {
    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();
    auto joinExpCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    // Independently built contexts do not share the flag, so the join context's consumption is
    // only visible after an explicit merge.
    joinExpCtx->markSchemaTypeInfoUsed();
    ASSERT_FALSE(expCtx->hasUsedSchemaTypeInfo());

    expCtx->mergeSchemaTypeInfoUsageFrom(*joinExpCtx);
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
}

TEST_F(ExpressionContextTest, MergeSchemaTypeInfoUsageFromNeverClearsExistingUsage) {
    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();
    auto joinExpCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    expCtx->markSchemaTypeInfoUsed();
    expCtx->mergeSchemaTypeInfoUsageFrom(*joinExpCtx);
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
}

TEST_F(ExpressionContextTest, ExpressionContextSummonsMissingTimeValues) {
    auto opCtx = makeOperationContext();
    auto t1 = VectorClockMutable::get(opCtx->getServiceContext())->tickClusterTime(1);
    t1.addTicks(100);
    VectorClockMutable::get(opCtx->getServiceContext())->tickClusterTimeTo(t1);
    {
        const auto expCtx =
            ExpressionContextBuilder{}
                .opCtx(opCtx.get())
                .ns(NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
                .runtimeConstants(LegacyRuntimeConstants{Date_t::now(), {}})
                .build();
        // LegacyRuntimeConstants is passed to the constructor of ExpressionContext and should make
        // $$NOW and $$CLUSTER_TIME available to be referenced.
        ASSERT_DOES_NOT_THROW(static_cast<void>(expCtx->variables.getValue(Variables::kNowId)));
        ASSERT_DOES_NOT_THROW(
            static_cast<void>(expCtx->variables.getValue(Variables::kClusterTimeId)));
    }
    {
        auto expCtx =
            ExpressionContextBuilder{}
                .opCtx(opCtx.get())
                .ns(NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
                .runtimeConstants(LegacyRuntimeConstants{{}, Timestamp(1, 0)})
                .build();
        // LegacyRuntimeConstants is passed to the constructor of ExpressionContext and should
        // make
        // $$NOW and $$CLUSTER_TIME available to be referenced.
        ASSERT_DOES_NOT_THROW(static_cast<void>(expCtx->variables.getValue(Variables::kNowId)));
        ASSERT_DOES_NOT_THROW(
            static_cast<void>(expCtx->variables.getValue(Variables::kClusterTimeId)));
    }
}

TEST_F(ExpressionContextTest, ParametersCanContainExpressionsWhichAreFolded) {
    auto opCtx = makeOperationContext();
    const auto expCtx =
        ExpressionContextBuilder{}
            .opCtx(opCtx.get())
            .ns(NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
            .letParameters(BSON("atan2" << BSON("$atan2" << BSON_ARRAY(0 << 1))))
            .build();
    ASSERT_EQUALS(
        0.0,
        expCtx->variables.getValue(expCtx->variablesParseState.getVariable("atan2")).getDouble());
}

TEST_F(ExpressionContextTest, ParametersCanReferToAlreadyDefinedParameters) {
    auto opCtx = makeOperationContext();
    const auto expCtx =
        mongo::ExpressionContextBuilder{}
            .opCtx(opCtx.get())
            .ns(mongo::NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
            .letParameters(BSON("a" << 12 << "b"
                                    << "$$a"
                                    << "c"
                                    << "$$b"))
            .build();
    ASSERT_EQUALS(
        12.0, expCtx->variables.getValue(expCtx->variablesParseState.getVariable("c")).getDouble());
}

TEST_F(ExpressionContextTest, ParametersCanOverwriteInLeftToRightOrder) {
    auto opCtx = makeOperationContext();
    const auto expCtx =
        mongo::ExpressionContextBuilder{}
            .opCtx(opCtx.get())
            .ns(mongo::NamespaceString::createNamespaceString_forTest("test_sd", "namespace_sd"))
            .mayDbProfile(false)
            .letParameters(BSON("x" << 12 << "b" << 10 << "x" << 20))
            .build();
    ASSERT_EQUALS(
        20, expCtx->variables.getValue(expCtx->variablesParseState.getVariable("x")).getDouble());
}

TEST_F(ExpressionContextTest, ParametersCauseGracefulFailuresIfNonConstant) {
    auto opCtx = makeOperationContext();
    ASSERT_THROWS_CODE(
        static_cast<void>(
            mongo::ExpressionContextBuilder{}
                .opCtx(opCtx.get())
                .ns(mongo::NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
                .letParameters(BSON("a" << "$b"))
                .build()),
        mongo::DBException,
        4890500);
}

TEST_F(ExpressionContextTest, ParametersCauseGracefulFailuresIfUppercase) {
    auto opCtx = makeOperationContext();
    ASSERT_THROWS_CODE(
        static_cast<void>(
            mongo::ExpressionContextBuilder{}
                .opCtx(opCtx.get())
                .ns(mongo::NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
                .letParameters(BSON("A" << 12))
                .build()),
        mongo::DBException,
        ErrorCodes::FailedToParse);
}

TEST_F(ExpressionContextTest, DontInitializeUnreferencedVariables) {
    auto opCtx = makeOperationContext();
    std::vector<BSONObj> pipeline;
    pipeline.push_back(BSON("$match" << BSON("a" << 1)));
    AggregateCommandRequest acr(/*nss=*/{}, pipeline);
    auto expCtx = ExpressionContextBuilder{}.fromRequest(opCtx.get(), acr).build();
    pipeline_factory::makePipeline(pipeline, expCtx, pipeline_factory::kOptionsMinimal);
    expCtx->initializeReferencedSystemVariables();
    ASSERT_FALSE(expCtx->variables.hasValue(Variables::kNowId));
    ASSERT_FALSE(expCtx->variables.hasValue(Variables::kClusterTimeId));
    ASSERT_FALSE(expCtx->variables.hasValue(Variables::kUserRolesId));
}

TEST_F(ExpressionContextTest, ErrorsIfClusterTimeUsedInStandalone) {
    auto opCtx = makeOperationContext();
    repl::ReplicationCoordinator::set(opCtx->getServiceContext(),
                                      std::make_unique<repl::ReplicationCoordinatorMock>(
                                          opCtx->getServiceContext(), repl::ReplSettings()));
    std::vector<BSONObj> pipeline;
    pipeline.push_back(BSON("$project" << BSON("a" << "$$CLUSTER_TIME")));
    AggregateCommandRequest acr(/*nss=*/{}, pipeline);
    auto expCtx = ExpressionContextBuilder{}.fromRequest(opCtx.get(), acr).build();
    ASSERT_THROWS_CODE(
        pipeline_factory::makePipeline(pipeline, expCtx, pipeline_factory::kOptionsMinimal),
        AssertionException,
        10071200);
}

TEST_F(ExpressionContextTest, CanBuildWithoutView) {
    auto opCtx = makeOperationContext();

    auto expCtxWithoutView =
        mongo::ExpressionContextBuilder{}
            .opCtx(opCtx.get())
            .ns(NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv))
            .build();

    ASSERT_FALSE(expCtxWithoutView->getView().has_value());
}

TEST_F(ExpressionContextTest, CanBuildWithView) {
    auto opCtx = makeOperationContext();

    auto viewNss = NamespaceString::createNamespaceString_forTest("test"sv, "view"sv);
    auto collNss = NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv);
    std::vector<BSONObj> viewPipeline = {BSON("$project" << BSON("_id" << 0))};

    auto view =
        boost::make_optional(ResolvedNamespace::makeForView(viewNss, collNss, viewPipeline));
    auto expCtxWithView = mongo::ExpressionContextBuilder{}
                              .opCtx(opCtx.get())
                              .ns(collNss)
                              .view(std::move(view))
                              .build();

    // expCtx namespace isn't affected by the view namespace.
    ASSERT_EQUALS(expCtxWithView->getNamespaceString(),
                  NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv));

    ASSERT_TRUE(expCtxWithView->getView().has_value());
    ASSERT_EQUALS(expCtxWithView->getView()->getNamespace(), viewNss);

    auto expCtxViewPipe = expCtxWithView->getView()->getViewPipeline();
    const auto& expCtxViewPipeStages = expCtxViewPipe.getStages();
    ASSERT_EQUALS(expCtxViewPipeStages.size(), viewPipeline.size());
    ASSERT(expCtxViewPipeStages[0] != nullptr);
    ASSERT_BSONOBJ_EQ(expCtxViewPipeStages[0]->getOriginalBson().wrap(), viewPipeline[0]);
}

TEST_F(ExpressionContextTest, CopyWithDoesNotInitializeViewByDefault) {
    auto opCtx = makeOperationContext();

    auto viewNss = NamespaceString::createNamespaceString_forTest("test"sv, "view"sv);
    auto coll1Nss = NamespaceString::createNamespaceString_forTest("test"sv, "coll1"sv);
    std::vector<BSONObj> viewPipeline = {BSON("$project" << BSON("_id" << 0))};

    auto view =
        boost::make_optional(ResolvedNamespace::makeForView(viewNss, coll1Nss, viewPipeline));
    auto expCtxOriginal = mongo::ExpressionContextBuilder{}
                              .opCtx(opCtx.get())
                              .ns(coll1Nss)
                              .view(std::move(view))
                              .build();

    auto namespaceCopy = NamespaceString::createNamespaceString_forTest("test"sv, "coll2"sv);
    auto expCtxCopy = makeCopyFromExpressionContext(expCtxOriginal, namespaceCopy);

    // expCtxCopy doesn't have a view initialized.
    ASSERT_FALSE(expCtxCopy->getView().has_value());

    // expCtxOriginal isn't affected by the copy.
    ASSERT_TRUE(expCtxOriginal->getView().has_value());
    ASSERT_EQUALS(expCtxOriginal->getView()->getNamespace(), viewNss);

    auto expCtxOriginalViewPipe = expCtxOriginal->getView()->getViewPipeline();
    const auto& expCtxOriginalViewPipeStages = expCtxOriginalViewPipe.getStages();
    ASSERT_EQUALS(expCtxOriginalViewPipeStages.size(), viewPipeline.size());
    ASSERT(expCtxOriginalViewPipeStages[0] != nullptr);
    ASSERT_BSONOBJ_EQ(expCtxOriginalViewPipeStages[0]->getOriginalBson().wrap(), viewPipeline[0]);
}

TEST_F(ExpressionContextTest, CopyWithInitializesViewWhenSpecified) {
    auto opCtx = makeOperationContext();

    auto viewNss = NamespaceString::createNamespaceString_forTest("test"sv, "view"sv);
    auto coll1Nss = NamespaceString::createNamespaceString_forTest("test"sv, "coll1"sv);
    std::vector<BSONObj> viewPipeline = {BSON("$project" << BSON("_id" << 0))};

    auto view =
        boost::make_optional(ResolvedNamespace::makeForView(viewNss, coll1Nss, viewPipeline));
    auto expCtxOriginal = mongo::ExpressionContextBuilder{}
                              .opCtx(opCtx.get())
                              .ns(coll1Nss)
                              .view(std::move(view))
                              .build();

    auto namespaceCopy = NamespaceString::createNamespaceString_forTest("test"sv, "coll2"sv);
    auto viewForCopy =
        boost::make_optional(ResolvedNamespace::makeForView(viewNss, coll1Nss, viewPipeline));
    auto expCtxCopy = makeCopyFromExpressionContext(
        expCtxOriginal, namespaceCopy, boost::none, boost::none, std::move(viewForCopy));

    // expCtxCopy has a view.
    ASSERT_TRUE(expCtxCopy->getView().has_value());
    ASSERT_EQUALS(expCtxCopy->getView()->getNamespace(), viewNss);

    auto expCtxCopyViewPipe = expCtxCopy->getView()->getViewPipeline();
    const auto& expCtxCopyViewPipeStages = expCtxCopyViewPipe.getStages();
    ASSERT_EQUALS(expCtxCopyViewPipeStages.size(), viewPipeline.size());
    ASSERT(expCtxCopyViewPipeStages[0] != nullptr);
    ASSERT_BSONOBJ_EQ(expCtxCopyViewPipeStages[0]->getOriginalBson().wrap(), viewPipeline[0]);
}

struct AddCmdTestCase {
    OptionalBool needsMerge;
    OptionalBool needsSortedMerge;

    boost::intrusive_ptr<ExpressionContext> makeExpCtx(OperationContext* opCtx) const {
        AggregateCommandRequest request(NamespaceString{});
        if (needsMerge.has_value()) {
            request.setNeedsMerge(needsMerge);
        }
        if (needsSortedMerge.has_value()) {
            request.setNeedsSortedMerge(needsSortedMerge);
        }
        return ExpressionContextBuilder{}.fromRequest(opCtx, request).build();
    }
};

TEST_F(ExpressionContextTest, MergeType) {
    auto opCtxHolder = makeOperationContext();
    auto opCtx = opCtxHolder.get();
    {
        const auto expCtx =
            AddCmdTestCase{.needsMerge = true, .needsSortedMerge = true}.makeExpCtx(opCtx);
        ASSERT_TRUE(expCtx->getNeedsMerge());
        ASSERT_FALSE(expCtx->needsUnsortedMerge());
        ASSERT_TRUE(expCtx->needsSortedMerge());
    }
    {
        const auto expCtx =
            AddCmdTestCase{.needsMerge = true, .needsSortedMerge = false}.makeExpCtx(opCtx);
        ASSERT_TRUE(expCtx->getNeedsMerge());
        ASSERT_TRUE(expCtx->needsUnsortedMerge());
        ASSERT_FALSE(expCtx->needsSortedMerge());
    }
    {
        const auto expCtx = AddCmdTestCase{.needsMerge = true}.makeExpCtx(opCtx);
        ASSERT_TRUE(expCtx->getNeedsMerge());
        ASSERT_TRUE(expCtx->needsUnsortedMerge());
        ASSERT_FALSE(expCtx->needsSortedMerge());
    }
    {
        const auto expCtx = AddCmdTestCase{}.makeExpCtx(opCtx);
        ASSERT_FALSE(expCtx->getNeedsMerge());
        ASSERT_FALSE(expCtx->needsUnsortedMerge());
        ASSERT_FALSE(expCtx->needsSortedMerge());
    }
    {
        const auto expCtx =
            AddCmdTestCase{.needsMerge = false, .needsSortedMerge = false}.makeExpCtx(opCtx);
        ASSERT_FALSE(expCtx->getNeedsMerge());
        ASSERT_FALSE(expCtx->needsUnsortedMerge());
        ASSERT_FALSE(expCtx->needsSortedMerge());
    }
    {
        const auto expCtx = AddCmdTestCase{.needsSortedMerge = false}.makeExpCtx(opCtx);
        ASSERT_FALSE(expCtx->getNeedsMerge());
        ASSERT_FALSE(expCtx->needsUnsortedMerge());
        ASSERT_FALSE(expCtx->needsSortedMerge());
    }
}

// This should tassert to detect this malformed AggregateCommandRequest.
// The 'needsSortedMerge' bit implies 'needsMerge'.
using ExpressionContextTestDeathTest = ExpressionContextTest;
DEATH_TEST_F(ExpressionContextTestDeathTest, IllegalNeedsMergeCombo, "10372401") {
    auto opCtx = makeOperationContext();
    AddCmdTestCase{.needsMerge = false, .needsSortedMerge = true}.makeExpCtx(opCtx.get());
}

DEATH_TEST_F(ExpressionContextTestDeathTest, IllegalNeedsMergeComboNeedsMergeEmpty, "10372401") {
    auto opCtx = makeOperationContext();
    AddCmdTestCase{.needsSortedMerge = true}.makeExpCtx(opCtx.get());
}

TEST_F(ExpressionContextTest, IfrContextIsSharedWithSubPipeline) {
    auto opCtx = makeOperationContext();

    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .ifrContext(ifrContext)
                      .build();

    ASSERT_EQ(ifrContext.get(), expCtx->getIfrContext().get());

    auto subExpCtx = makeCopyForSubPipelineFromExpressionContext(
        expCtx, NamespaceString::createNamespaceString_forTest("test"sv, "subColl"sv));

    // Verify that 'expCtx' and 'subExpCtx' share the same IFRContext.
    ASSERT_EQ(ifrContext.get(), subExpCtx->getIfrContext().get());
    ASSERT_EQ(expCtx->getIfrContext().get(), subExpCtx->getIfrContext().get());
}

TEST_F(ExpressionContextTest, AllowPartialResultsIsNotInheritedBySubPipeline) {
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .allowPartialResults(true)
                      .build();

    auto subExpCtx = makeCopyForSubPipelineFromExpressionContext(
        expCtx, NamespaceString::createNamespaceString_forTest("test"sv, "subColl"sv));

    ASSERT_TRUE(expCtx->getAllowPartialResults());
    ASSERT_FALSE(subExpCtx->getAllowPartialResults());
}

// The expression fallback tracker rolls up into the per-query OperationMemoryUsageTracker (so the
// per-query limit is enforced) only when both memory-tracking feature flags are enabled.
TEST_F(ExpressionContextTest,
       ExpressionFallbackTrackerRollsUpOnlyWhenBothMemoryTrackingFlagsEnabled) {
    struct Case {
        bool queryTracking;
        bool expressionTracking;
        bool expectPerQueryLimitEnforced;
    };
    const Case cases[] = {
        {true, true, true},    // Both on: fallback is a child of the operation tracker.
        {true, false, false},  // Guarded specifically by the expression-tracking flag check.
        {false, true, false},
        {false, false, false},
    };

    for (const auto& c : cases) {
        unittest::ServerParameterGuard queryMemTracking{"featureFlagQueryMemoryTracking",
                                                        c.queryTracking};
        unittest::ServerParameterGuard exprMemTracking{"featureFlagExpressionMemoryTracking",
                                                       c.expressionTracking};
        // Generous per-expression cap, tiny per-query limit: only a rolled-up fallback can exceed
        // the per-query limit, since it is checked via the operation-tracker base chain.
        unittest::ServerParameterGuard exprCap{"internalQueryMaxSingleExpressionMemoryUsageBytes",
                                               10 * 1024 * 1024};
        unittest::ServerParameterGuard perQueryLimit{"internalQueryMaxMemoryUsageBytesPerOperation",
                                                     4};

        auto opCtx = makeOperationContext();
        auto expCtx = ExpressionContextBuilder{}
                          .opCtx(opCtx.get())
                          .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                          .build();

        auto& tracker = expCtx->getExpressionFallbackTracker();
        tracker.add(100);  // Exceeds the per-query limit but stays under the per-expression cap.
        ASSERT_EQ(!tracker.withinMemoryLimit(opCtx.get()), c.expectPerQueryLimitEnforced)
            << "queryTracking=" << c.queryTracking
            << " expressionTracking=" << c.expressionTracking;
        tracker.add(-100);  // Release so the tracker is left balanced.
    }
}

// When both memory-tracking flags are enabled and an OperationContext is available, the fallback
// tracker is bounded solely by the per-query limit.
TEST_F(ExpressionContextTest, ExpressionFallbackTrackerIgnoresPerExpressionCapWhenRolledUp) {
    unittest::ServerParameterGuard queryMemTracking{"featureFlagQueryMemoryTracking", true};
    unittest::ServerParameterGuard exprMemTracking{"featureFlagExpressionMemoryTracking", true};
    // Tiny per-expression cap, generous per-query limit: if the cap were still enforced on the
    // rolled-up path the tracker would report over-limit; it must not.
    unittest::ServerParameterGuard exprCap{"internalQueryMaxSingleExpressionMemoryUsageBytes", 4};
    unittest::ServerParameterGuard perQueryLimit{"internalQueryMaxMemoryUsageBytesPerOperation",
                                                 10 * 1024 * 1024};

    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .build();

    auto& tracker = expCtx->getExpressionFallbackTracker();
    tracker.add(100);  // Far exceeds the per-expression cap but stays under the per-query limit.
    ASSERT_TRUE(tracker.withinMemoryLimit(opCtx.get()));
    tracker.add(-100);  // Release so the tracker is left balanced.
}

// Changing the OperationContext must drop the cached fallback tracker, so it never retains a base
// pointer into a previous operation's (possibly destroyed) tracker.
TEST_F(ExpressionContextTest, ExpressionFallbackTrackerRebuiltWhenOperationContextChanges) {
    unittest::ServerParameterGuard queryMemTracking{"featureFlagQueryMemoryTracking", true};
    unittest::ServerParameterGuard exprMemTracking{"featureFlagExpressionMemoryTracking", true};
    unittest::ServerParameterGuard exprCap{"internalQueryMaxSingleExpressionMemoryUsageBytes", 4};
    unittest::ServerParameterGuard perQueryLimit{"internalQueryMaxMemoryUsageBytesPerOperation",
                                                 10 * 1024 * 1024};

    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .build();

    // With an OperationContext, the fallback rolls up to the operation tracker and is bounded by
    // the generous per-query limit, so it ignores the tiny per-expression cap.
    {
        auto& tracker = expCtx->getExpressionFallbackTracker();
        tracker.add(100);
        ASSERT_TRUE(tracker.withinMemoryLimit(opCtx.get()));
        tracker.add(-100);  // Release so the operation tracker is left balanced.
    }

    // Detaching the OperationContext drops the cached fallback; it is rebuilt as a standalone
    // tracker bounded by the per-expression cap. If the stale cached tracker were returned instead,
    // it would still be bounded by the generous per-query limit and stay within limit.
    expCtx->setOperationContext(nullptr);

    auto& rebuilt = expCtx->getExpressionFallbackTracker();
    rebuilt.add(100);
    ASSERT_FALSE(rebuilt.withinMemoryLimit(opCtx.get()));  // 100 > per-expression cap of 4.
    rebuilt.add(-100);
}

// A context that opts out of operation-wide memory tracking gets a standalone fallback tracker
// even when an OperationContext is available and both memory-tracking flags are enabled: the
// per-expression cap is still enforced, but nothing counts toward the per-operation limit.
TEST_F(ExpressionContextTest,
       ExpressionFallbackTrackerIsStandaloneWhenOperationMemoryTrackingExcluded) {
    unittest::ServerParameterGuard queryMemTracking{"featureFlagQueryMemoryTracking", true};
    unittest::ServerParameterGuard exprMemTracking{"featureFlagExpressionMemoryTracking", true};

    // Tiny per-operation limit, generous per-expression cap: an opted-out fallback must not
    // enforce the per-operation limit.
    {
        unittest::ServerParameterGuard exprCap{"internalQueryMaxSingleExpressionMemoryUsageBytes",
                                               10 * 1024 * 1024};
        unittest::ServerParameterGuard perOpLimit{"internalQueryMaxMemoryUsageBytesPerOperation",
                                                  4};

        auto opCtx = makeOperationContext();
        auto expCtx = ExpressionContextBuilder{}
                          .opCtx(opCtx.get())
                          .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                          .excludeOperationMemoryTracking(true)
                          .build();

        auto& tracker = expCtx->getExpressionFallbackTracker();
        tracker.add(100);  // Exceeds the per-operation limit; a rolled-up tracker would fail.
        ASSERT_TRUE(tracker.withinMemoryLimit(opCtx.get()));
        tracker.add(-100);
    }

    // Tiny per-expression cap, generous per-operation limit: the standalone per-expression cap
    // must still be enforced.
    {
        unittest::ServerParameterGuard exprCap{"internalQueryMaxSingleExpressionMemoryUsageBytes",
                                               4};
        unittest::ServerParameterGuard perOpLimit{"internalQueryMaxMemoryUsageBytesPerOperation",
                                                  10 * 1024 * 1024};

        auto opCtx = makeOperationContext();
        auto expCtx = ExpressionContextBuilder{}
                          .opCtx(opCtx.get())
                          .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                          .excludeOperationMemoryTracking(true)
                          .build();

        auto& tracker = expCtx->getExpressionFallbackTracker();
        tracker.add(100);  // 100 > per-expression cap of 4.
        ASSERT_FALSE(tracker.withinMemoryLimit(opCtx.get()));
        tracker.add(-100);
    }
}

TEST_F(ExpressionContextTest, ExcludeOperationMemoryTrackingIsPropagatedToCopies) {
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .excludeOperationMemoryTracking(true)
                      .build();

    auto copy = makeCopyFromExpressionContext(
        expCtx, NamespaceString::createNamespaceString_forTest("test"sv, "other"sv));
    ASSERT_TRUE(copy->getExcludeOperationMemoryTracking());
}

TEST_F(ExpressionContextTest, isReparsingRepresentativeQueryShapeIsPropagatedToCopies) {
    // Sub-pipeline contexts for $lookup, $unionWith and $graphLookup are all built from
    // makeCopyFromExpressionContext, so without this the flag would be lost at the first
    // sub-pipeline boundary of a re-parsed query shape.
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .isReparsingRepresentativeQueryShape(true)
                      .build();

    auto copy = makeCopyFromExpressionContext(
        expCtx, NamespaceString::createNamespaceString_forTest("test"sv, "other"sv));
    ASSERT_TRUE(copy->getIsReparsingRepresentativeQueryShape());
}

TEST_F(ExpressionContextTest, isReparsingRepresentativeQueryShapeDefaultsToFalse) {
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .build();
    ASSERT_FALSE(expCtx->getIsReparsingRepresentativeQueryShape());
}

TEST_F(ExpressionContextTest, SchemaTypeInfoUsageIsFalseByDefaultAndSharedWithCopies) {
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .build();

    ASSERT_FALSE(expCtx->hasUsedSchemaTypeInfo());
    auto copy = makeCopyFromExpressionContext(
        expCtx, NamespaceString::createNamespaceString_forTest("test"sv, "other"sv));
    copy->markSchemaTypeInfoUsed();
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
}

TEST_F(ExpressionContextTest, GetTypeFromSchemaForNssMarksOnlyUsefulSchemaTypeInfo) {
    using namespace pipeline::type_system;
    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();

    auto fieldType = Type::anyObject();
    auto schemaTypeInfo = std::make_shared<SchemaTypeInfo>(
        Type::object({{"x", fieldType}, {"y", Type::any()}}, Open::kYes));
    expCtx->setSchemaTypeInfoForNss(nss, schemaTypeInfo);

    // The schema does not tell us anything about the type of "y", "z" or "x.a", so we shouldn't
    // mark the type info as used.
    for (auto untypedPath : {"y", "z", "x.a"}) {
        ASSERT_EQ(expCtx->getTypeFromSchemaForNss(FieldRef(untypedPath), nss), Type::any());
        ASSERT_FALSE(expCtx->hasUsedSchemaTypeInfo());
        ASSERT_TRUE(expCtx->getNonArrayPathsForNss().empty());
    }

    // But 'x' is known and we should mark the info as used.
    ASSERT_EQ(expCtx->getTypeFromSchemaForNss(FieldRef("x"), nss), fieldType);
    ASSERT_TRUE(expCtx->hasUsedSchemaTypeInfo());
    ASSERT_TRUE(expCtx->getNonArrayPathsForNss().empty());
}

TEST_F(ExpressionContextTest, SchemaTypeInferenceKnobOffIgnoresSchemaButKeepsPathArrayness) {
    using namespace pipeline::type_system;
    unittest::ServerParameterGuard knob{"internalEnableSchemaTypeInference", false};
    auto opCtx = makeOperationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv);
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();
    auto pathArrayness = std::make_shared<PathArrayness>();
    pathArrayness->addPathsFromIndexKeyPattern(
        BSON("a" << 1), MultikeyPaths{{}}, true /* isFullRebuild */);
    expCtx->setPathArraynessForNss(nss, pathArrayness);
    expCtx->setSchemaTypeInfoForNss(
        nss,
        std::make_shared<SchemaTypeInfo>(
            Type::object({{"b", Type(BSONType::string, Extent::kAll)}}, Open::kYes)));

    ASSERT_EQ(expCtx->getTypeFromSchemaForNss(FieldRef("b"), nss), Type::any());
    ASSERT_TRUE(expCtx->canPathBeArrayForNss(FieldPath("b"), nss));
    ASSERT_FALSE(expCtx->canPathBeArrayForNss(FieldPath("a"), nss));
    ASSERT_FALSE(expCtx->hasUsedSchemaTypeInfo());
}

// An internal-only expression must still be rejected when an external client sends it, but must
// parse when the server re-parses a stored query shape that contains it. Otherwise reading
// $queryStats as an external client fails on any entry recorded for an internal client. See
// SERVER-130571.
class InternalOnlyExpressionParseTest : public ExpressionContextTest {
protected:
    static constexpr auto kInternalOnlyExpression =
        "{$_internalIndexKey: {doc: '$foo', spec: {key: {a: 1}, name: 'bar'}}}";

    // A client with a transport session and no internal tag is an external (user) client. Note that
    // the default unittest client has no session at all, which counts as internal.
    ServiceContext::UniqueClient makeExternalClient() {
        return getServiceContext()->getService()->makeClient(
            "external", transport::MockSession::create(/*tl=*/nullptr));
    }
};

TEST_F(InternalOnlyExpressionParseTest, RejectedForExternalClient) {
    auto client = makeExternalClient();
    auto opCtx = client->makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .build();

    ASSERT_THROWS_CODE(Expression::parseExpression(expCtx.get(),
                                                   fromjson(kInternalOnlyExpression),
                                                   expCtx->variablesParseState),
                       AssertionException,
                       5491300);
}

TEST_F(InternalOnlyExpressionParseTest, AllowedForExternalClientWhenParsingQueryShape) {
    auto client = makeExternalClient();
    auto opCtx = client->makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .isReparsingRepresentativeQueryShape(true)
                      .build();

    ASSERT(Expression::parseExpression(
        expCtx.get(), fromjson(kInternalOnlyExpression), expCtx->variablesParseState));
}

TEST_F(
    ExpressionContextTest,
    ExpressionFallbackTrackerStandaloneWhenExpressionFallbackExcludedFromOperationMemoryTracking) {
    unittest::ServerParameterGuard queryMemTracking{"featureFlagQueryMemoryTracking", true};
    unittest::ServerParameterGuard exprMemTracking{"featureFlagExpressionMemoryTracking", true};
    // Tiny per-expression cap, generous per-query limit. If the fallback rolled up to the operation
    // tracker it would be bounded by the generous per-query limit and stay within limit; a
    // standalone fallback is bounded by the tiny per-expression cap and exceeds it.
    unittest::ServerParameterGuard exprCap{"internalQueryMaxSingleExpressionMemoryUsageBytes", 4};
    unittest::ServerParameterGuard perQueryLimit{"internalQueryMaxMemoryUsageBytesPerOperation",
                                                 10 * 1024 * 1024};

    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .excludeExpressionFallbackFromOperationMemoryTracking(true)
                      .build();

    auto& tracker = expCtx->getExpressionFallbackTracker();
    tracker.add(100);  // Exceeds the per-expression cap; only a rolled-up tracker would be within.
    ASSERT_FALSE(tracker.withinMemoryLimit(opCtx.get()));
    tracker.add(-100);
}

TEST_F(ExpressionContextTest, StageMemoryTrackerUnaffectedByExpressionFallbackExclusion) {
    unittest::ServerParameterGuard queryMemTracking{"featureFlagQueryMemoryTracking", true};
    unittest::ServerParameterGuard exprMemTracking{"featureFlagExpressionMemoryTracking", true};
    // Tiny per-query limit; the stage tracker's own cap is left at its generous default. If the
    // stage tracker rolls up (as it must), it is bounded by the tiny per-query limit and exceeds
    // it.
    unittest::ServerParameterGuard perQueryLimit{"internalQueryMaxMemoryUsageBytesPerOperation", 4};

    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}
                      .opCtx(opCtx.get())
                      .ns(NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv))
                      .excludeExpressionFallbackFromOperationMemoryTracking(true)
                      .build();

    auto stageTracker =
        OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx);
    stageTracker.add(100);  // Exceeds the per-query limit via the operation-tracker base chain.
    ASSERT_FALSE(stageTracker.withinMemoryLimit(opCtx.get()));
    stageTracker.add(-100);
}

// (Generic FCV reference): test-only
FCVGatedFeatureFlag makeLatestGatedFlag() {
    return FCVGatedFeatureFlag{true /* enabled */,
                               multiversion::toString(multiversion::GenericFCV::kLatest)};
}

// Sets the node's global FCV for the duration of the test, restoring whatever it was (including
// uninitialized) on scope exit. Pass boost::none for "uninitialized", the state a node is in
// before it has read its FCV document — e.g. while initial sync clones a validator.
class ScopedGlobalFCV {
public:
    using FCV = multiversion::FeatureCompatibilityVersion;

    explicit ScopedGlobalFCV(boost::optional<FCV> fcv) {
        const auto snapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
        _original = snapshot.isVersionInitialized() ? boost::make_optional(snapshot.getVersion())
                                                    : boost::none;
        _set(fcv);
    }

    ~ScopedGlobalFCV() {
        _set(_original);
    }

private:
    static void _set(boost::optional<FCV> fcv) {
        if (fcv) {
            serverGlobalParams.mutableFCV.setVersion(*fcv);
        } else {
            serverGlobalParams.mutableFCV.reset();
        }
    }

    boost::optional<FCV> _original;
};

TEST_F(ExpressionContextTest, FeatureFlagInParserFallsBackToLastLTSWhenNoFCVIsAvailable) {
    auto flag = makeLatestGatedFlag();
    auto opCtx = makeOperationContext();
    const auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv);

    // Note the context must be built *inside* each scope: ExpressionContextBuilder::opCtx() pins
    // the node's global FCV as an Operation FCV at build time, so a context built beforehand
    // would carry the old FCV and never reach the uninitialized path at all.
    auto buildExpCtx = [&] {
        return ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();
    };

    {
        ScopedGlobalFCV uninitialized{boost::none};
        auto expCtx = buildExpCtx();
        ASSERT_FALSE(expCtx->getVersionContext().hasOperationFCV());
        ASSERT_FALSE(expCtx->isFeatureFlagEnabledInParser(flag));
    }
    {
        // (Generic FCV reference): test-only
        ScopedGlobalFCV latest{multiversion::GenericFCV::kLatest};
        auto expCtx = buildExpCtx();
        ASSERT_TRUE(expCtx->isFeatureFlagEnabledInParser(flag));
    }
    {
        // (Generic FCV reference): test-only
        ScopedGlobalFCV lastLTS{multiversion::GenericFCV::kLastLTS};
        auto expCtx = buildExpCtx();
        ASSERT_FALSE(expCtx->isFeatureFlagEnabledInParser(flag));
    }
}

TEST_F(ExpressionContextTest, FeatureFlagInParserPrefersOperationFCVOverTheGlobalFCV) {
    auto flag = makeLatestGatedFlag();
    auto opCtx = makeOperationContext();
    const auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv);

    // OFCV above the gate, so flags should be true.
    {
        // (Generic FCV reference): test-only
        ScopedGlobalFCV lastLTS{multiversion::GenericFCV::kLastLTS};
        auto expCtx = ExpressionContextBuilder{}
                          .opCtx(opCtx.get(), VersionContext{multiversion::GenericFCV::kLatest})
                          .ns(nss)
                          .build();
        ASSERT_TRUE(expCtx->isFeatureFlagEnabledInParser(flag));
    }

    // OFCV below the gate, so flags should be false.
    {
        // (Generic FCV reference): test-only
        ScopedGlobalFCV latest{multiversion::GenericFCV::kLatest};
        auto expCtx = ExpressionContextBuilder{}
                          .opCtx(opCtx.get(), VersionContext{multiversion::GenericFCV::kLastLTS})
                          .ns(nss)
                          .build();
        ASSERT_FALSE(expCtx->isFeatureFlagEnabledInParser(flag));
    }
}

TEST_F(ExpressionContextTest, FeatureFlagInParserSkipsTheCheckWhenReplayingValidatedMql) {
    auto flag = makeLatestGatedFlag();
    // Pin the node below the gate so the skip is the only thing that can return true.
    // (Generic FCV reference): test-only
    ScopedGlobalFCV lastLTS{multiversion::GenericFCV::kLastLTS};
    const auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv);

    auto buildExpCtx = [&](OperationContext* opCtx, bool isView, bool isValidator) {
        return ExpressionContextBuilder{}
            .opCtx(opCtx)
            .ns(nss)
            .isParsingViewDefinition(isView)
            .isParsingCollectionValidator(isValidator)
            .build();
    };
    {
        // Control: an ordinary user parse on an enforcing operation gets no skip.
        auto opCtx = makeOperationContext();
        ASSERT_FALSE(
            buildExpCtx(opCtx.get(), true /* isView */, false)->isFeatureFlagEnabledInParser(flag));
        ASSERT_FALSE(buildExpCtx(opCtx.get(), false, true /* isValidator */)
                         ->isFeatureFlagEnabledInParser(flag));
    }
    {
        auto opCtx = makeOperationContext();
        opCtx->setEnforceConstraints(false);

        ASSERT_TRUE(
            buildExpCtx(opCtx.get(), true /* isView */, false)->isFeatureFlagEnabledInParser(flag));
        ASSERT_TRUE(buildExpCtx(opCtx.get(), false, true /* isValidator */)
                        ->isFeatureFlagEnabledInParser(flag));

        // A non-enforcing operation parsing anything else still checks the flag.
        ASSERT_FALSE(buildExpCtx(opCtx.get(), false, false)->isFeatureFlagEnabledInParser(flag));
    }
}

TEST_F(ExpressionContextTest, CheckFeatureFlagInParserThrowsOnlyWhenTheFlagIsDisabled) {
    auto flag = makeLatestGatedFlag();
    auto opCtx = makeOperationContext();
    const auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv);

    auto buildExpCtx = [&] {
        return ExpressionContextBuilder{}.opCtx(opCtx.get()).ns(nss).build();
    };

    {
        // Node below the gate: the parser rejects the syntax, naming it in the error.
        // (Generic FCV reference): test-only
        ScopedGlobalFCV lastLTS{multiversion::GenericFCV::kLastLTS};
        auto expCtx = buildExpCtx();
        ASSERT_THROWS_WITH_CHECK(
            expCtx->throwIfFeatureFlagNotEnabledInParser("$testOnlyOperator"sv, flag),
            AssertionException,
            [](const AssertionException& ex) {
                ASSERT_EQ(ex.code(), ErrorCodes::QueryFeatureNotAllowed);
                ASSERT_STRING_CONTAINS(ex.reason(), "$testOnlyOperator");
            });
    }
    {
        // Node at the gate: the parser accepts it.
        // (Generic FCV reference): test-only
        ScopedGlobalFCV latest{multiversion::GenericFCV::kLatest};
        auto expCtx = buildExpCtx();
        ASSERT_DOES_NOT_THROW(
            expCtx->throwIfFeatureFlagNotEnabledInParser("$testOnlyOperator"sv, flag));
    }
}

TEST_F(ExpressionContextTest, CheckFeatureFlagInParserSkipsTheCheckWhenReplayingValidatedMql) {
    auto flag = makeLatestGatedFlag();
    // Pin the node below the gate so the skip is the only thing that can suppress the throw.
    // (Generic FCV reference): test-only
    ScopedGlobalFCV lastLTS{multiversion::GenericFCV::kLastLTS};
    const auto nss = NamespaceString::createNamespaceString_forTest("test"sv, "coll"sv);

    auto buildExpCtx = [&](OperationContext* opCtx, bool isView, bool isValidator) {
        return ExpressionContextBuilder{}
            .opCtx(opCtx)
            .ns(nss)
            .isParsingViewDefinition(isView)
            .isParsingCollectionValidator(isValidator)
            .build();
    };
    {
        // Control: an ordinary user parse on an enforcing operation still rejects.
        auto opCtx = makeOperationContext();
        ASSERT_THROWS_CODE(buildExpCtx(opCtx.get(), true /* isView */, false)
                               ->throwIfFeatureFlagNotEnabledInParser("$testOnlyOperator"sv, flag),
                           AssertionException,
                           ErrorCodes::QueryFeatureNotAllowed);
        ASSERT_THROWS_CODE(buildExpCtx(opCtx.get(), false, true /* isValidator */)
                               ->throwIfFeatureFlagNotEnabledInParser("$testOnlyOperator"sv, flag),
                           AssertionException,
                           ErrorCodes::QueryFeatureNotAllowed);
    }
    {
        auto opCtx = makeOperationContext();
        opCtx->setEnforceConstraints(false);

        ASSERT_DOES_NOT_THROW(
            buildExpCtx(opCtx.get(), true /* isView */, false)
                ->throwIfFeatureFlagNotEnabledInParser("$testOnlyOperator"sv, flag));
        ASSERT_DOES_NOT_THROW(
            buildExpCtx(opCtx.get(), false, true /* isValidator */)
                ->throwIfFeatureFlagNotEnabledInParser("$testOnlyOperator"sv, flag));

        // Should throw for ordinary parse.
        ASSERT_THROWS_CODE(buildExpCtx(opCtx.get(), false, false)
                               ->throwIfFeatureFlagNotEnabledInParser("$testOnlyOperator"sv, flag),
                           AssertionException,
                           ErrorCodes::QueryFeatureNotAllowed);
    }
}

}  // namespace
}  // namespace mongo
