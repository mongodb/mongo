// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/search/document_source_internal_search_id_lookup.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/db/curop_metrics.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/agg/search/internal_search_id_lookup_local_read_executor.h"
#include "mongo/db/exec/agg/search/internal_search_id_lookup_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value_comparator.h"
#include "mongo/db/exec/single_doc_lookup/express_single_document_lookup_executor.h"
#include "mongo/db/exec/single_doc_lookup/sbe_single_document_lookup_executor.h"
#include "mongo/db/exec/single_doc_lookup/single_document_lookup_executor.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/catalog_resource_handle.h"
#include "mongo/db/pipeline/document_source_cursor.h"
#include "mongo/db/pipeline/document_source_mock.h"
#include "mongo/db/pipeline/document_source_project.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_d.h"
#include "mongo/db/pipeline/process_interface/stub_lookup_single_document_process_interface.h"
#include "mongo/db/pipeline/search/lite_parsed_internal_search_id_lookup.h"
#include "mongo/db/pipeline/stage_params_to_document_source_registry.h"
#include "mongo/db/query/collation/collator_factory_interface.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/query_test_service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_sharding_runtime.h"
#include "mongo/db/shard_role/shard_catalog/metadata_manager.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/sharding_environment/shard_server_test_fixture.h"
#include "mongo/db/versioning_protocol/shard_version_factory.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/temp_dir.h"

#include <deque>
#include <string>
#include <vector>

#include <boost/intrusive_ptr.hpp>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

using boost::intrusive_ptr;
using std::vector;

const NamespaceString kTestNss =
    NamespaceString::createNamespaceString_forTest("unittests.pipeline_test");

/**
 * Returns the number of values recorded in search.idLookup.view.latencyMicros. Returns 0 if no
 * value has been recorded yet, because the capturer reports no data for such a histogram.
 */
uint64_t readViewLatencyCount(otel::metrics::OtelMetricsCapturer& capturer) {
    try {
        return capturer.readInt64Histogram(otel::metrics::MetricNames::kSearchIdLookupViewLatency)
            .count;
    } catch (const ExceptionFor<ErrorCodes::KeyNotFound>&) {
        return 0;
    }
}

class InternalSearchIdLookupTest : public unittest::Test {};

TEST_F(InternalSearchIdLookupTest, TestSearchIdLookupMetricsGetLookupSuccessRate) {
    // Test the expected / in-bounds modes of the 'getDocsLookupByIdSuccessRate()' function.
    DocumentSourceInternalSearchIdLookUp::SearchIdLookupMetrics searchIdLookupMetrics;

    // First, check that with zero documents seen that the success rate is 0.
    ASSERT_EQUALS(double(0), searchIdLookupMetrics.getIdLookupSuccessRate());

    // Now, add some docs as seen.
    for (int i = 0; i < 6; i++) {
        searchIdLookupMetrics.incrementDocsSeenByIdLookup();
    }

    // Ensure that the success rate remains 0.
    ASSERT_EQUALS(double(0), searchIdLookupMetrics.getIdLookupSuccessRate());

    // Now, add some docs successfully found.
    for (int i = 0; i < 3; i++) {
        searchIdLookupMetrics.incrementDocsReturnedByIdLookup();
    }

    // Lastly, ensure that the sucess rate is as expected.
    ASSERT_EQUALS(double(0.5), searchIdLookupMetrics.getIdLookupSuccessRate());
}

using InternalSearchIdLookupTestDeathTest = InternalSearchIdLookupTest;
DEATH_TEST_F(InternalSearchIdLookupTestDeathTest,
             TestSearchIdLookupMetricsGetLookupSuccessRateTAssert,
             "9074400") {
    // Check the (should be impossible) case where the number of documents
    // that are found by id is greater than the number of document seen
    // (indicating an error in how / where the metrics are being tracked).
    DocumentSourceInternalSearchIdLookUp::SearchIdLookupMetrics searchIdLookupMetrics;
    for (int i = 0; i < 5; i++) {
        searchIdLookupMetrics.incrementDocsSeenByIdLookup();
        searchIdLookupMetrics.incrementDocsReturnedByIdLookup();
    }
    // More docs returned than seen.
    searchIdLookupMetrics.incrementDocsReturnedByIdLookup();

    // Expect tassert to be tripped here.
    searchIdLookupMetrics.getIdLookupSuccessRate();
}

class MongoProcessInterfaceForTest : public StubMongoProcessInterface {
public:
    std::unique_ptr<Pipeline> attachCursorSourceToPipelineForLocalReadWithCatalog(
        std::unique_ptr<Pipeline> pipeline,
        const MultipleCollectionAccessor& collections,
        const boost::intrusive_ptr<CatalogResourceHandle>& catalogResourceHandle) override {

        const boost::intrusive_ptr<ExpressionContext>& expCtx = pipeline->getContext();

        auto stasher = catalogResourceHandle->getStasher();
        PipelineD::buildAndAttachInnerQueryExecutorAndBindCatalogInfoToPipeline(
            collections,
            expCtx->getNamespaceString(),
            /*aggRequest=*/nullptr,
            pipeline.get(),
            stasher);
        return pipeline;
    }
};

// A lookup executor that always declines (kNotHandled). The real executors never decline an _id
// lookup, so this stub lets us verify the stage tasserts rather than silently dropping the input.
class AlwaysNotHandledLookupExecutor final : public exec::agg::SingleDocumentLookupExecutor {
public:
    LookupResult performLookup(const boost::intrusive_ptr<ExpressionContext>&,
                               const NamespaceString&,
                               boost::optional<UUID>,
                               const Document&,
                               boost::optional<Timestamp>) override {
        return {LookupResult::HandledStatus::kNotHandled, boost::none};
    }
};

/**
 * Holds the components created by the idLookup construction helper.
 */
struct IdLookupTestComponents {
    boost::intrusive_ptr<DocumentSourceInternalSearchIdLookUp> docSource;
    exec::agg::StagePtr stage;
    MultipleCollectionAccessor collections;
};

/**
 * Holds the components created by the explicit-batch-size idLookup helper (built directly, so the
 * metrics are owned here rather than reachable through a DocumentSource).
 */
struct BatchedIdLookupComponents {
    exec::agg::StagePtr stage;
    std::shared_ptr<exec::agg::InternalSearchIdLookUpStage::SearchIdLookupMetrics> metrics;
    MultipleCollectionAccessor collections;
};

/**
 * Builds an IdLookup stage from catalog resources.
 */
IdLookupTestComponents buildIdLookup(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    std::pair<boost::intrusive_ptr<ShardRoleTransactionResourcesStasherForPipeline>,
              MultipleCollectionAccessor> catalogResources,
    boost::optional<std::vector<BSONObj>> viewPipeline = boost::none) {
    auto& [sharedStasher, collections] = catalogResources;
    DocumentSourceIdLookupSpec spec;
    spec.setLimit(0LL);
    spec.setViewPipeline(std::move(viewPipeline));
    auto idLookup = make_intrusive<DocumentSourceInternalSearchIdLookUp>(std::move(spec), expCtx);
    idLookup->bindCatalogInfo(collections, sharedStasher);
    auto idLookupStage = exec::agg::buildStage(idLookup);
    return {std::move(idLookup), std::move(idLookupStage), std::move(collections)};
}

class InternalSearchIdLookupWithCatalogTest : public CatalogTestFixture {
protected:
    void setUp() final {
        CatalogTestFixture::setUp();
        OperationContext* opCtx = operationContext();
        expCtx = make_intrusive<ExpressionContextForTest>(opCtx, kTestNss);
        expCtx->setMongoProcessInterface(std::make_shared<MongoProcessInterfaceForTest>());
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(), kTestNss, CollectionOptions()));
    }

    void tearDown() final {
        expCtx.reset();
        CatalogTestFixture::tearDown();
    }

    void insertDocuments(const NamespaceString& nss, std::span<BSONObj> docs) {
        const auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(
                operationContext(), nss, AcquisitionPrerequisites::OperationType::kWrite),
            MODE_IX);
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(), coll.getCollectionPtr(), docs));
        wuow.commit();
    }

    std::pair<boost::intrusive_ptr<ShardRoleTransactionResourcesStasherForPipeline>,
              MultipleCollectionAccessor>
    createCatalogResources() {
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(operationContext(),
                                                    expCtx->getNamespaceString(),
                                                    AcquisitionPrerequisites::OperationType::kRead),
            MODE_IS);
        auto collections = MultipleCollectionAccessor(
            std::move(coll), {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

        auto transactionResourcesStasher =
            make_intrusive<ShardRoleTransactionResourcesStasherForPipeline>();
        stashTransactionResourcesFromOperationContext(operationContext(),
                                                      transactionResourcesStasher.get());
        return {transactionResourcesStasher, collections};
    }
    IdLookupTestComponents createIdLookup() {
        return buildIdLookup(expCtx, createCatalogResources());
    }

    IdLookupTestComponents createIdLookupWithView(std::vector<BSONObj> viewPipeline) {
        return buildIdLookup(expCtx, createCatalogResources(), std::move(viewPipeline));
    }

    // Builds an idLookup stage with an explicit batch size, bypassing the factory's production
    // batch-of-one, so tests can drive several _ids through a single BatchedEnrichmentStage window.
    // Uses the local-read executor directly, so it is independent of the feature flag.
    BatchedIdLookupComponents createBatchedIdLookup(size_t maxInputEvents, long long limit = 0) {
        auto [sharedStasher, collections] = createCatalogResources();
        auto catalogResourceHandle = make_intrusive<DSInternalSearchIdLookUpCatalogResourceHandle>(
            sharedStasher, collections.getMainCollectionAcquisition());
        DocumentSourceIdLookupSpec spec;
        spec.setLimit(limit);
        auto metrics =
            std::make_shared<exec::agg::InternalSearchIdLookUpStage::SearchIdLookupMetrics>();
        auto executor = std::make_unique<exec::agg::InternalSearchIdLookUpLocalReadExecutor>(
            catalogResourceHandle,
            /*view=*/boost::none,
            exec::SingleDocumentLookupStatsRecorder::makeSearchIdLookupAggregationRecorder());
        exec::agg::StagePtr stage = make_intrusive<exec::agg::InternalSearchIdLookUpStage>(
            DocumentSourceInternalSearchIdLookUp::kStageName,
            std::move(spec),
            expCtx,
            catalogResourceHandle,
            metrics,
            std::move(executor),
            exec::agg::BatchedEnrichmentStage::Limits{.maxInputEvents = maxInputEvents,
                                                      .maxInputBytes = 16 * 1024 * 1024,
                                                      .maxOutputBytes = 16 * 1024 * 1024});
        return {std::move(stage), std::move(metrics), std::move(collections)};
    }

    UUID collectionUUID() {
        AutoGetCollection coll(operationContext(), expCtx->getNamespaceString(), MODE_IS);
        return coll->uuid();
    }

    // Runs the basic three-document _id lookup and asserts all are returned in order. Shared by the
    // flag-off and flag-on tests so both exercise an identical body: with the Express fast path
    // disabled and enabled the stage must return the same documents.
    void assertReturnsAllDocuments(bool expressEnabled) {
        unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", expressEnabled};
        std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"),
                                  BSON("_id" << 1 << "color" << "blue"),
                                  BSON("_id" << 2 << "color" << "yellow")};
        insertDocuments(kTestNss, docs);
        expCtx->setUUID(collectionUUID());

        auto [idLookup, idLookupStage, collections] = createIdLookup();

        auto mockLocalStage = exec::agg::MockStage::createForTest(
            {Document{{"_id", 0}}, Document{{"_id", 1}}, Document{{"_id", 2}}}, expCtx);
        exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

        auto next = idLookupStage->getNext();
        ASSERT_DOCUMENT_EQ(next.releaseDocument(), (Document{{"_id", 0}, {"color", "red"sv}}));
        next = idLookupStage->getNext();
        ASSERT_DOCUMENT_EQ(next.releaseDocument(), (Document{{"_id", 1}, {"color", "blue"sv}}));
        next = idLookupStage->getNext();
        ASSERT_DOCUMENT_EQ(next.releaseDocument(), (Document{{"_id", 2}, {"color", "yellow"sv}}));
        ASSERT_TRUE(idLookupStage->getNext().isEOF());

        // Clearing collections as it needs to be destroyed before the stasher.
        collections.clear();
    }

    boost::intrusive_ptr<ExpressionContext> expCtx;
};

// Both paths must return identical documents; run the shared body with the flag off and on.
TEST_F(InternalSearchIdLookupWithCatalogTest, ReturnsAllDocumentsExpressDisabled) {
    assertReturnsAllDocuments(/*expressEnabled=*/false);
}

TEST_F(InternalSearchIdLookupWithCatalogTest, ReturnsAllDocumentsExpressEnabled) {
    assertReturnsAllDocuments(/*expressEnabled=*/true);
}

TEST_F(InternalSearchIdLookupWithCatalogTest,
       BuildIdLookupExecutorReturnsLocalReadExecutorWhenFlagOff) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", false};
    auto [sharedStasher, collections] = createCatalogResources();
    auto catalogResourceHandle = make_intrusive<DSInternalSearchIdLookUpCatalogResourceHandle>(
        sharedStasher, collections.getMainCollectionAcquisition());
    auto executor = exec::agg::buildIdLookupExecutor(
        expCtx, catalogResourceHandle, /*viewPipeline=*/boost::none);
    // No Express fast path: the executor is the local-read executor itself.
    ASSERT_TRUE(
        dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(executor.get()));

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, StageHoldsLocalReadExecutorWhenFlagOff) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", false};
    expCtx->setUUID(UUID::gen());
    auto [idLookup, idLookupStage, collections] = createIdLookup();

    auto* stage = dynamic_cast<exec::agg::InternalSearchIdLookUpStage*>(idLookupStage.get());
    ASSERT_TRUE(stage);
    ASSERT_TRUE(dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(
        stage->getLookupExecutor_forTest()));

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, BuildIdLookupExecutorReturnsSbeWhenFlagOn) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    auto [sharedStasher, collections] = createCatalogResources();
    auto catalogResourceHandle = make_intrusive<DSInternalSearchIdLookUpCatalogResourceHandle>(
        sharedStasher, collections.getMainCollectionAcquisition());
    auto executor = exec::agg::buildIdLookupExecutor(
        expCtx, catalogResourceHandle, /*viewPipeline=*/boost::none);

    // Flag on + no view: SBE with local-read fallback for _ids SBE declines (kNotHandled).
    auto* chain = dynamic_cast<const exec::agg::PrimaryWithFallbackSingleDocumentLookupExecutor*>(
        executor.get());
    ASSERT_TRUE(chain);
    ASSERT_TRUE(
        dynamic_cast<const exec::agg::SbeSingleDocumentLookupExecutor*>(chain->primary_forTest()));
    ASSERT_TRUE(dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(
        chain->fallback_forTest()));

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

// Express cannot serve a view, so a view forces the local-read executor even with the flag on.
TEST_F(InternalSearchIdLookupWithCatalogTest,
       BuildIdLookupExecutorReturnsLocalReadExecutorWhenViewPresent) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    auto [sharedStasher, collections] = createCatalogResources();
    auto catalogResourceHandle = make_intrusive<DSInternalSearchIdLookUpCatalogResourceHandle>(
        sharedStasher, collections.getMainCollectionAcquisition());
    std::vector<BSONObj> viewPipeline{BSON("$match" << BSON("active" << true))};
    auto executor =
        exec::agg::buildIdLookupExecutor(expCtx, catalogResourceHandle, std::move(viewPipeline));
    ASSERT_TRUE(
        dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(executor.get()));

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, StageHoldsSbeExecutorWhenFlagOn) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    expCtx->setUUID(UUID::gen());
    auto [idLookup, idLookupStage, collections] = createIdLookup();

    auto* stage = dynamic_cast<exec::agg::InternalSearchIdLookUpStage*>(idLookupStage.get());
    ASSERT_TRUE(stage);
    auto* chain = dynamic_cast<const exec::agg::PrimaryWithFallbackSingleDocumentLookupExecutor*>(
        stage->getLookupExecutor_forTest());
    ASSERT_TRUE(chain);
    ASSERT_TRUE(
        dynamic_cast<const exec::agg::SbeSingleDocumentLookupExecutor*>(chain->primary_forTest()));
    ASSERT_TRUE(dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(
        chain->fallback_forTest()));

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

using InternalSearchIdLookupWithCatalogDeathTest = InternalSearchIdLookupWithCatalogTest;

// The installed executor must resolve every _id; kNotHandled tasserts rather than silently dropping
// the input. Drive a stub executor that always declines.
DEATH_TEST_F(InternalSearchIdLookupWithCatalogDeathTest,
             TAssertsWhenExecutorReturnsNotHandled,
             "13006201") {
    expCtx->setUUID(UUID::gen());
    auto [sharedStasher, collections] = createCatalogResources();
    auto catalogResourceHandle = make_intrusive<DSInternalSearchIdLookUpCatalogResourceHandle>(
        sharedStasher, collections.getMainCollectionAcquisition());

    DocumentSourceIdLookupSpec spec;
    spec.setLimit(0LL);
    auto metrics =
        std::make_shared<exec::agg::InternalSearchIdLookUpStage::SearchIdLookupMetrics>();
    exec::agg::StagePtr stage = make_intrusive<exec::agg::InternalSearchIdLookUpStage>(
        DocumentSourceInternalSearchIdLookUp::kStageName,
        std::move(spec),
        expCtx,
        catalogResourceHandle,
        metrics,
        std::make_unique<AlwaysNotHandledLookupExecutor>(),
        exec::agg::BatchedEnrichmentStage::Limits{.maxInputEvents = 1,
                                                  .maxInputBytes = 16 * 1024 * 1024,
                                                  .maxOutputBytes = 16 * 1024 * 1024});

    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(stage, mockLocalStage.get());

    stage->getNext();  // Expected to tassert: the executor declined an _id lookup.

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

// SBE SlotBinder cannot encode object _ids; without a fallback enrich() tripwires 13006201
// (AF-20648). Local-read must resolve the document instead.
TEST_F(InternalSearchIdLookupWithCatalogTest, OptimizedPathFallsBackForObjectIdWhenFlagOn) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    std::vector<BSONObj> docs{fromjson("{_id: {a: 1}, color: 'red'}")};
    insertDocuments(kTestNss, docs);
    expCtx->setUUID(collectionUUID());

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{fromjson("{_id: {a: 1}}")}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    auto next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), Document{fromjson("{_id: {a: 1}, color: 'red'}")});
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, OptimizedPathSkipsMissingIdWhenFlagOn) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv)};
    insertDocuments(kTestNss, docs);
    expCtx->setUUID(collectionUUID());

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"_id", 0}}, Document{{"_id", 1}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    auto next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), (Document{{"_id", 0}, {"color", "red"sv}}));
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, OptimizedPathPreservesMetadataWhenFlagOn) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv)};
    insertDocuments(kTestNss, docs);
    expCtx->setUUID(collectionUUID());

    MutableDocument docOne(Document({{"_id", 0}}));
    docOne.metadata().setSearchScore(0.123);
    auto mockLocalStage = exec::agg::MockStage::createForTest({docOne.freeze()}, expCtx);

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    auto next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    auto result = next.releaseDocument();
    ASSERT_DOCUMENT_EQ(result, (Document{{"_id", 0}, {"color", "red"sv}}));
    ASSERT_EQ(result.metadata().getSearchScore(), 0.123);
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

// The optimized (SBE) path must still surface per-lookup execution stats in explain
// (totalDocs/KeysExamined, one per found document on the _id index), matching the local-read path.
// SBE folds these into its stats only when the batch window is torn down, so they are guaranteed
// only after the source is fully drained.
TEST_F(InternalSearchIdLookupWithCatalogTest, OptimizedPathPopulatesExplainExecStatsWhenFlagOn) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv),
                              BSON("_id" << 1 << "color" << "blue"sv),
                              BSON("_id" << 2 << "color" << "green"sv)};
    insertDocuments(kTestNss, docs);
    expCtx->setUUID(collectionUUID());

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    auto mockLocalStage = exec::agg::MockStage::createForTest(
        {Document{{"_id", 0}}, Document{{"_id", 1}}, Document{{"_id", 2}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    while (idLookupStage->getNext().isAdvanced()) {
    }

    const auto* stats =
        static_cast<const DocumentSourceIdLookupStats*>(idLookupStage->getSpecificStats());
    ASSERT_EQ(3, stats->planSummaryStats.totalDocsExamined);
    ASSERT_EQ(3, stats->planSummaryStats.totalKeysExamined);
    // The non-clustered collection resolves each _id via its default _id index.
    ASSERT_EQ(1, stats->planSummaryStats.indexesUsed.count("_id_"));

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, ShouldSkipResultsWhenIdNotFound) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", false};
    expCtx->setUUID(UUID::gen());

    // Create documents for the collection - only _id = 0 exists.
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv)};
    insertDocuments(kTestNss, docs);

    auto [idLookup, idLookupStage, collections] = createIdLookup();

    // Mock input to stage.
    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"_id", 0}}, Document{{"_id", 1}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    // We should find one document here with _id = 0.
    auto next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), (Document{{"_id", 0}, {"color", "red"sv}}));

    ASSERT_TRUE(idLookupStage->getNext().isEOF());
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, ShouldNotRemoveMetadata) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", false};
    expCtx->setUUID(UUID::gen());

    // Create documents for the collection.
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv << "something else"
                                         << "will be projected out"sv)};
    insertDocuments(kTestNss, docs);

    // Create a mock data source with metadata.
    MutableDocument docOne(Document({{"_id", 0}}));
    docOne.metadata().setSearchScore(0.123);
    auto searchScoreDetails = BSON("scoreDetails" << "foo");
    docOne.metadata().setSearchScoreDetails(searchScoreDetails);
    auto mockLocalStage = exec::agg::MockStage::createForTest({docOne.freeze()}, expCtx);

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    // Set up a project stage that asks for metadata.
    auto projectSpec = fromjson(
        "{$project: {score: {$meta: \"searchScore\"}, "
        "scoreInfo: {$meta: \"searchScoreDetails\"},"
        " _id: 1, color: 1}}");
    auto project = DocumentSourceProject::createFromBson(projectSpec.firstElement(), expCtx);
    auto projectStage = exec::agg::buildStageAndStitch(project, idLookupStage);

    // We should find one document here with _id = 0.
    auto next = projectStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(
        next.releaseDocument(),
        (Document{
            {"_id", 0}, {"color", "red"sv}, {"score", 0.123}, {"scoreInfo", searchScoreDetails}}));

    ASSERT_TRUE(idLookupStage->getNext().isEOF());
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, ShouldAllowStringOrObjectIdValues) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", false};
    expCtx->setUUID(UUID::gen());

    // Create documents for the collection with string and document _ids.
    std::vector<BSONObj> docs{BSON("_id" << "tango"sv << "color"
                                         << "red"sv),
                              BSON("_id" << BSON("number" << 42 << "irrelevant"
                                                          << "something"sv))};
    insertDocuments(kTestNss, docs);

    // Mock its input with string and document _ids.
    auto mockLocalStage = exec::agg::MockStage::createForTest(
        {Document{{"_id", "tango"sv}},
         Document{{"_id", Document{{"number", 42}, {"irrelevant", "something"sv}}}}},
        expCtx);

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    // Find documents when _id is a string or document.
    auto next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), (Document{{"_id", "tango"sv}, {"color", "red"sv}}));

    next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(
        next.releaseDocument(),
        (Document{{"_id", Document{{"number", 42}, {"irrelevant", "something"sv}}}}));

    ASSERT_TRUE(idLookupStage->getNext().isEOF());
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, ShouldNotErrorOnEmptyResult) {
    expCtx->setUUID(UUID::gen());

    // Create a document for the collection.
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv)};
    insertDocuments(kTestNss, docs);

    auto [idLookup, idLookupStage, collections] = createIdLookup();

    // Mock its input.
    auto mockLocalStage = exec::agg::MockStage::createForTest({}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    // Should return EOF since the input is empty.
    ASSERT_TRUE(idLookupStage->getNext().isEOF());
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

// --- BatchedEnrichmentStage behavior, exercised at batch sizes > 1 -----------------------------
//
// The production factory pins the batch size to 1, so these tests build the stage directly with a
// larger 'maxInputEvents' to cover the batched paths specific to idLookup: several _ids resolved in
// one window, drops that don't disturb ordering, a whole window dropped (which must refill rather
// than EOF), and the 'limit' cap tripping mid-window.

// Several _ids resolved in a single batch window come back in arrival order.
TEST_F(InternalSearchIdLookupWithCatalogTest, BatchedResolvesAllIdsInArrivalOrder) {
    expCtx->setUUID(UUID::gen());
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv),
                              BSON("_id" << 1 << "color" << "blue"sv),
                              BSON("_id" << 2 << "color" << "green"sv),
                              BSON("_id" << 3 << "color" << "yellow"sv),
                              BSON("_id" << 4 << "color" << "purple"sv)};
    insertDocuments(kTestNss, docs);

    auto [idLookupStage, metrics, collections] = createBatchedIdLookup(/*maxInputEvents=*/3);
    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}},
                                                               Document{{"_id", 1}},
                                                               Document{{"_id", 2}},
                                                               Document{{"_id", 3}},
                                                               Document{{"_id", 4}}},
                                                              expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    for (int i = 0; i < 5; ++i) {
        auto next = idLookupStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_EQ(next.getDocument()["_id"].getInt(), i);
    }
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    ASSERT_EQ(5, metrics->getDocsSeenByIdLookup());
    ASSERT_EQ(5, metrics->getDocsReturnedByIdLookup());

    collections.clear();
}

// Missing _ids are dropped mid-window without disturbing the order of the resolved documents.
TEST_F(InternalSearchIdLookupWithCatalogTest, BatchedSkipsMissingIdsWithinWindow) {
    expCtx->setUUID(UUID::gen());
    // Only the even _ids exist; the odd ones fed below resolve to nothing.
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv),
                              BSON("_id" << 2 << "color" << "green"sv),
                              BSON("_id" << 4 << "color" << "purple"sv)};
    insertDocuments(kTestNss, docs);

    auto [idLookupStage, metrics, collections] = createBatchedIdLookup(/*maxInputEvents=*/5);
    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}},
                                                               Document{{"_id", 1}},
                                                               Document{{"_id", 2}},
                                                               Document{{"_id", 3}},
                                                               Document{{"_id", 4}}},
                                                              expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    for (int expectedId : {0, 2, 4}) {
        auto next = idLookupStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_EQ(next.getDocument()["_id"].getInt(), expectedId);
    }
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    ASSERT_EQ(5, metrics->getDocsSeenByIdLookup());
    ASSERT_EQ(3, metrics->getDocsReturnedByIdLookup());

    collections.clear();
}

// A whole window that resolves to nothing must refill (not report EOF early) until upstream ends.
TEST_F(InternalSearchIdLookupWithCatalogTest, BatchedWholeWindowDroppedRefillsUntilEof) {
    expCtx->setUUID(UUID::gen());
    // Collection is empty, so every fed _id misses.
    auto [idLookupStage, metrics, collections] = createBatchedIdLookup(/*maxInputEvents=*/2);
    auto mockLocalStage = exec::agg::MockStage::createForTest(
        {Document{{"_id", 10}}, Document{{"_id", 11}}, Document{{"_id", 12}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // All three seen across the (dropped) windows, none returned.
    ASSERT_EQ(3, metrics->getDocsSeenByIdLookup());
    ASSERT_EQ(0, metrics->getDocsReturnedByIdLookup());

    collections.clear();
}

// A batch larger than the 'limit' pulls only 'limit' results upstream (leaving the rest un-pulled),
// returns exactly 'limit', then EOFs -- so it never advances mongot for results the limit discards.
TEST_F(InternalSearchIdLookupWithCatalogTest, BatchedLimitCapsUpstreamPullWithinWindow) {
    expCtx->setUUID(UUID::gen());
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv),
                              BSON("_id" << 1 << "color" << "blue"sv),
                              BSON("_id" << 2 << "color" << "green"sv),
                              BSON("_id" << 3 << "color" << "yellow"sv),
                              BSON("_id" << 4 << "color" << "purple"sv)};
    insertDocuments(kTestNss, docs);

    auto [idLookupStage, metrics, collections] =
        createBatchedIdLookup(/*maxInputEvents=*/5, /*limit=*/2);
    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}},
                                                               Document{{"_id", 1}},
                                                               Document{{"_id", 2}},
                                                               Document{{"_id", 3}},
                                                               Document{{"_id", 4}}},
                                                              expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    for (int expectedId : {0, 1}) {
        auto next = idLookupStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_EQ(next.getDocument()["_id"].getInt(), expectedId);
    }
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    // Only the 2 the limit needs are seen/returned; _ids 2..4 stay in the source (never pulled),
    // though the batch could hold all 5.
    ASSERT_EQ(2, metrics->getDocsSeenByIdLookup());
    ASSERT_EQ(2, metrics->getDocsReturnedByIdLookup());
    ASSERT_EQ(3u, mockLocalStage->size());

    collections.clear();
}

// The cap tracks the remaining limit across batches: earlier windows fill fully, the last pulls
// only the few results still needed to reach the limit.
TEST_F(InternalSearchIdLookupWithCatalogTest, BatchedLimitCapsUpstreamPullAcrossBatches) {
    expCtx->setUUID(UUID::gen());
    std::vector<BSONObj> docs{BSON("_id" << 0 << "color" << "red"sv),
                              BSON("_id" << 1 << "color" << "blue"sv),
                              BSON("_id" << 2 << "color" << "green"sv),
                              BSON("_id" << 3 << "color" << "yellow"sv),
                              BSON("_id" << 4 << "color" << "purple"sv)};
    insertDocuments(kTestNss, docs);

    // Window 2, limit 3: window 1 pulls _ids 0,1; window 2 is capped to the 1 remaining (_id 2), so
    // _ids 3,4 are never pulled.
    auto [idLookupStage, metrics, collections] =
        createBatchedIdLookup(/*maxInputEvents=*/2, /*limit=*/3);
    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}},
                                                               Document{{"_id", 1}},
                                                               Document{{"_id", 2}},
                                                               Document{{"_id", 3}},
                                                               Document{{"_id", 4}}},
                                                              expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    for (int expectedId : {0, 1, 2}) {
        auto next = idLookupStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_EQ(next.getDocument()["_id"].getInt(), expectedId);
    }
    ASSERT_TRUE(idLookupStage->getNext().isEOF());

    ASSERT_EQ(3, metrics->getDocsSeenByIdLookup());
    ASSERT_EQ(3, metrics->getDocsReturnedByIdLookup());
    ASSERT_EQ(2u, mockLocalStage->size());

    collections.clear();
}

exec::agg::InternalSearchIdLookUpStage& asIdLookupStage(const exec::agg::StagePtr& stage) {
    auto* idLookupStage = dynamic_cast<exec::agg::InternalSearchIdLookUpStage*>(stage.get());
    ASSERT_TRUE(idLookupStage);
    return *idLookupStage;
}

bool holdsSbeWithFallback(const exec::agg::InternalSearchIdLookUpStage& stage) {
    auto* chain = dynamic_cast<const exec::agg::PrimaryWithFallbackSingleDocumentLookupExecutor*>(
        stage.getLookupExecutor_forTest());
    return chain &&
        dynamic_cast<const exec::agg::SbeSingleDocumentLookupExecutor*>(chain->primary_forTest()) &&
        dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(
               chain->fallback_forTest());
}

bool holdsLocalReadOnly(const exec::agg::InternalSearchIdLookUpStage& stage) {
    return dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(
        stage.getLookupExecutor_forTest());
}

std::vector<Document> drainStage(const exec::agg::StagePtr& stage) {
    std::vector<Document> results;
    for (auto next = stage->getNext(); !next.isEOF(); next = stage->getNext()) {
        ASSERT_TRUE(next.isAdvanced());
        results.push_back(next.releaseDocument());
    }
    return results;
}

void assertDocumentsEq(const std::vector<Document>& actual, const std::vector<Document>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < actual.size(); ++i) {
        ASSERT_DOCUMENT_EQ(actual[i], expected[i]);
    }
}

const BSONObj kCaseInsensitiveCollation = BSON("locale" << "en" << "strength" << 2);

// Treats spaces and punctuation as ignorable, so "" and " " compare equal.
const BSONObj kIgnoreSpacesCollation = BSON("locale" << "en" << "alternate" << "shifted");

const std::vector<BSONObj> kPerDocumentView{fromjson("{$addFields: {t: 'v'}}"),
                                            fromjson("{$match: {$expr: {$gte: ['$x', 5]}}}")};

class InternalSearchIdLookupOnViewTest : public InternalSearchIdLookupWithCatalogTest {
protected:
    // Expect SBE with the local-read fallback and the configured batch size, or local reads alone
    // with batch size one. Also check whether the stage applies the view itself.
    void assertLookupPath(const exec::agg::StagePtr& idLookupStage,
                          bool expectSbe,
                          bool expectViewApplier) {
        const auto& stage = asIdLookupStage(idLookupStage);
        if (expectSbe) {
            ASSERT_TRUE(holdsSbeWithFallback(stage));
            ASSERT_EQ(stage.getLimits_forTest().maxInputEvents,
                      static_cast<size_t>(
                          expCtx->getQueryKnobConfiguration().getSearchIdLookupMaxBatchSize()));
        } else {
            ASSERT_TRUE(holdsLocalReadOnly(stage));
            ASSERT_EQ(stage.getLimits_forTest().maxInputEvents, 1u);
        }
        ASSERT_EQ(stage.getViewApplier_forTest() != nullptr, expectViewApplier);
    }

    // Check the factory's executor, batch size and view applier for the given flags and view.
    void assertExecutorChoice(bool optimizedFlag,
                              bool onViewsFlag,
                              std::vector<BSONObj> viewPipeline,
                              bool expectSbe,
                              bool expectViewApplier) {
        unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", optimizedFlag};
        unittest::ServerParameterGuard viewsFlag{"featureFlagSearchOptimizedIdLookupOnViews",
                                                 onViewsFlag};
        expCtx->setUUID(collectionUUID());
        auto [idLookup, idLookupStage, collections] =
            createIdLookupWithView(std::move(viewPipeline));
        assertLookupPath(idLookupStage, expectSbe, expectViewApplier);

        // Release collection acquisitions before destroying the stasher.
        collections.clear();
    }

    // Check the lookup path, and that enabling view optimization preserves results and search
    // scores for found, missing and filtered _ids.
    void assertPerDocumentViewResults(bool onViewsFlag) {
        unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
        unittest::ServerParameterGuard viewsFlag{"featureFlagSearchOptimizedIdLookupOnViews",
                                                 onViewsFlag};
        std::vector<BSONObj> docs{BSON("_id" << 0 << "x" << 1),
                                  BSON("_id" << 1 << "x" << 5),
                                  BSON("_id" << 2 << "x" << 10)};
        insertDocuments(kTestNss, docs);
        expCtx->setUUID(collectionUUID());

        auto [idLookup, idLookupStage, collections] = createIdLookupWithView(kPerDocumentView);
        // With the views flag on, the stage uses SBE and applies the view. With it off, the
        // local-read executor applies the view.
        assertLookupPath(
            idLookupStage, /*expectSbe=*/onViewsFlag, /*expectViewApplier=*/onViewsFlag);

        // Each input has search score _id + 0.5.
        std::deque<exec::agg::GetNextResult> inputs;
        for (int id : {0, 1, 3, 2}) {
            MutableDocument input(Document{{"_id", id}});
            input.metadata().setSearchScore(id + 0.5);
            inputs.emplace_back(input.freeze());
        }
        auto mockLocalStage = exec::agg::MockStage::createForTest(std::move(inputs), expCtx);
        exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

        otel::metrics::OtelMetricsCapturer capturer;
        const bool canReadMetrics = capturer.canReadMetrics();
        const auto viewAppliedBefore = canReadMetrics
            ? capturer.readInt64Counter(otel::metrics::MetricNames::kSearchIdLookupViewApplied)
            : 0;
        const auto viewLatencyCountBefore = canReadMetrics ? readViewLatencyCount(capturer) : 0;

        // _id 0 is dropped by the view's $match, and _id 3 does not exist.
        auto results = drainStage(idLookupStage);
        assertDocumentsEq(results,
                          {Document{{"_id", 1}, {"x", 5}, {"t", "v"sv}},
                           Document{{"_id", 2}, {"x", 10}, {"t", "v"sv}}});
        ASSERT_EQ(results[0].metadata().getSearchScore(), 1.5);
        ASSERT_EQ(results[1].metadata().getSearchScore(), 2.5);
        auto metrics = idLookup->getSearchIdLookupMetrics();
        ASSERT_EQ(4, metrics->getDocsSeenByIdLookup());
        ASSERT_EQ(2, metrics->getDocsReturnedByIdLookup());

        // The stage passes the three found documents (_id 0, 1 and 2) through the view. The
        // local-read executor applies the view itself, so it does not change the counter.
        if (canReadMetrics) {
            ASSERT_EQ(
                capturer.readInt64Counter(otel::metrics::MetricNames::kSearchIdLookupViewApplied),
                viewAppliedBefore + (onViewsFlag ? 3 : 0));
            // One latency value is recorded for each document passed through the view.
            ASSERT_EQ(readViewLatencyCount(capturer),
                      viewLatencyCountBefore + (onViewsFlag ? 3 : 0));
        }

        collections.clear();
    }

    // A stage built through the factory, with its mock source already attached.
    struct ViewLookupSetup {
        IdLookupTestComponents components;
        boost::intrusive_ptr<exec::agg::MockStage> source;
    };

    ViewLookupSetup makeViewLookupSetup(std::vector<BSONObj> viewPipeline, Document input) {
        auto components = createIdLookupWithView(std::move(viewPipeline));
        auto source = exec::agg::MockStage::createForTest(std::move(input), expCtx);
        exec::agg::MockStage::setSource_forTest(components.stage, source.get());
        return {std::move(components), std::move(source)};
    }

    // Build a view lookup with separate collection and view collations; unset collations are
    // simple. The expression context supplies the view's collation.
    ViewLookupSetup setUpCollationCase(boost::optional<BSONObj> collectionCollation,
                                       boost::optional<BSONObj> expCtxCollation,
                                       std::vector<BSONObj> docs,
                                       std::vector<BSONObj> viewPipeline,
                                       Value mongotId) {
        // The fixture's collection has the simple collation, so use a second collection.
        const auto nss = NamespaceString::createNamespaceString_forTest("unittests.collation_coll");
        CollectionOptions options;
        if (collectionCollation) {
            options.collation = *collectionCollation;
        }
        ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, options));
        insertDocuments(nss, docs);
        expCtx->setNamespaceString(nss);
        expCtx->setUUID(collectionUUID());
        if (expCtxCollation) {
            expCtx->setCollator(uassertStatusOK(CollatorFactoryInterface::get(getServiceContext())
                                                    ->makeFromBSON(*expCtxCollation)));
        }
        return makeViewLookupSetup(std::move(viewPipeline), Document{{"_id", std::move(mongotId)}});
    }
};

TEST_F(InternalSearchIdLookupOnViewTest, ViewWithSortKeepsLocalReadWhenBothFlagsOn) {
    assertExecutorChoice(/*optimizedFlag=*/true,
                         /*onViewsFlag=*/true,
                         {fromjson("{$addFields: {t: 'v'}}"), fromjson("{$sort: {x: 1}}")},
                         /*expectSbe=*/false,
                         /*expectViewApplier=*/false);
}

TEST_F(InternalSearchIdLookupOnViewTest, MongotViewKeepsLocalReadWhenBothFlagsOn) {
    assertExecutorChoice(/*optimizedFlag=*/true,
                         /*onViewsFlag=*/true,
                         {fromjson("{$search: {text: {query: 'x', path: 'y'}}}")},
                         /*expectSbe=*/false,
                         /*expectViewApplier=*/false);
}

TEST_F(InternalSearchIdLookupOnViewTest, EmptyViewUsesSbeWhenBothFlagsOn) {
    assertExecutorChoice(/*optimizedFlag=*/true,
                         /*onViewsFlag=*/true,
                         {},
                         /*expectSbe=*/true,
                         /*expectViewApplier=*/false);
}

TEST_F(InternalSearchIdLookupOnViewTest, EmptyViewKeepsLocalReadWhenOnlyOptimizedFlagOn) {
    assertExecutorChoice(/*optimizedFlag=*/true,
                         /*onViewsFlag=*/false,
                         {},
                         /*expectSbe=*/false,
                         /*expectViewApplier=*/false);
}

TEST_F(InternalSearchIdLookupOnViewTest, PerDocumentViewKeepsLocalReadWhenOptimizedFlagOff) {
    assertExecutorChoice(/*optimizedFlag=*/false,
                         /*onViewsFlag=*/true,
                         kPerDocumentView,
                         /*expectSbe=*/false,
                         /*expectViewApplier=*/false);
}

// The stage-applied view must return the same documents and search scores as the local-read
// executor with the view.
TEST_F(InternalSearchIdLookupOnViewTest, PerDocumentViewResultsWithLocalReadPath) {
    assertPerDocumentViewResults(/*onViewsFlag=*/false);
}

TEST_F(InternalSearchIdLookupOnViewTest, PerDocumentViewResultsWithViewApplier) {
    assertPerDocumentViewResults(/*onViewsFlag=*/true);
}

// Different view and collection collations require local reads using the view's collation,
// even with both flags enabled.

// A simple view must not match stale mongot result "A" to a replacement document with _id "a",
// even though the collection uses case-insensitive collation.
TEST_F(InternalSearchIdLookupOnViewTest, CaseInsensitiveCollectionSimpleViewLocalReadPathDropsId) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    unittest::ServerParameterGuard viewsFlag{"featureFlagSearchOptimizedIdLookupOnViews", true};
    auto setup = setUpCollationCase(kCaseInsensitiveCollation,
                                    /*expCtxCollation=*/boost::none,
                                    {BSON("_id" << "a" << "c" << 1)},
                                    {fromjson("{$addFields: {v: 1}}")},
                                    Value("A"sv));
    const auto& idLookupStage = setup.components.stage;
    assertLookupPath(idLookupStage, /*expectSbe=*/false, /*expectViewApplier=*/false);

    ASSERT_TRUE(drainStage(idLookupStage).empty());

    setup.components.collections.clear();
}

// The view collation matches "" to both "" and " ", but $match drops " ". Checking for duplicates
// after applying the view must avoid TooManyMatchingDocuments.
TEST_F(InternalSearchIdLookupOnViewTest,
       SimpleCollectionIgnoreSpacesViewLocalReadPathAppliesViewBeforeDuplicateCheck) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    unittest::ServerParameterGuard viewsFlag{"featureFlagSearchOptimizedIdLookupOnViews", true};
    auto setup =
        setUpCollationCase(/*collectionCollation=*/boost::none,
                           kIgnoreSpacesCollation,
                           {fromjson("{_id: '', keep: true}"), fromjson("{_id: ' ', keep: false}")},
                           {fromjson("{$match: {$expr: '$keep'}}")},
                           Value(""sv));
    const auto& idLookupStage = setup.components.stage;
    assertLookupPath(idLookupStage, /*expectSbe=*/false, /*expectViewApplier=*/false);

    assertDocumentsEq(drainStage(idLookupStage), {Document{fromjson("{_id: '', keep: true}")}});

    setup.components.collections.clear();
}

// A shared case-insensitive collation lets SBE match "A" to "a" and the view match "ABC" to "abc".
TEST_F(InternalSearchIdLookupOnViewTest, EqualCaseInsensitiveCollationsUseSbeAndViewApplier) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    unittest::ServerParameterGuard viewsFlag{"featureFlagSearchOptimizedIdLookupOnViews", true};
    auto setup = setUpCollationCase(kCaseInsensitiveCollation,
                                    kCaseInsensitiveCollation,
                                    {BSON("_id" << "a" << "x" << "ABC")},
                                    {fromjson("{$match: {$expr: {$eq: ['$x', 'abc']}}}")},
                                    Value("A"sv));
    const auto& idLookupStage = setup.components.stage;
    assertLookupPath(idLookupStage, /*expectSbe=*/true, /*expectViewApplier=*/true);

    assertDocumentsEq(drainStage(idLookupStage), {Document{fromjson("{_id: 'a', x: 'ABC'}")}});

    setup.components.collections.clear();
}

// After a view error, the view stages are destroyed and the stage can still detach and reattach.
TEST_F(InternalSearchIdLookupOnViewTest, StageDetachesAndReattachesAfterViewThrows) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    unittest::ServerParameterGuard viewsFlag{"featureFlagSearchOptimizedIdLookupOnViews", true};
    std::vector<BSONObj> docs{BSON("_id" << 0 << "zero" << 0)};
    insertDocuments(kTestNss, docs);
    expCtx->setUUID(collectionUUID());

    auto [idLookup, idLookupStage, collections] =
        createIdLookupWithView({fromjson("{$addFields: {q: {$divide: [1, '$zero']}}}")});
    ASSERT_TRUE(asIdLookupStage(idLookupStage).getViewApplier_forTest());
    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    // The view's $divide by zero throws inside apply(), after the view stages are built.
    ASSERT_THROWS_CODE(idLookupStage->getNext(), AssertionException, ErrorCodes::BadValue);
    const auto* applier = asIdLookupStage(idLookupStage).getViewApplier_forTest();
    ASSERT_EQ(applier->executableStagesBuilt_forTest(), 1u);
    // closeBatch() runs when enrich() throws, so it destroys the view stages.
    ASSERT_FALSE(applier->hasExecutableStages_forTest());
    idLookupStage->detachFromOperationContext();
    idLookupStage->reattachToOperationContext(operationContext());

    collections.clear();
}

// make() rejects an unsupported stage name before parsing. Parsing this $sort would throw.
TEST_F(InternalSearchIdLookupOnViewTest, ViewApplierRejectsUnsupportedStageNameWithoutParsing) {
    ASSERT_FALSE(exec::agg::InternalSearchIdLookUpViewApplier::make(
        expCtx, {fromjson("{$addFields: {v: 1}}"), fromjson("{$sort: 1}")}));
}

class InternalSearchIdLookupOrphanFilteringTest : public ShardServerTestFixture {
protected:
    void setUp() override {
        ShardServerTestFixture::setUp();
        OperationContext* opCtx = operationContext();

        _client = std::make_unique<DBDirectClient>(opCtx);
        _client->createCollection(kTestNss);

        _expCtx = make_intrusive<ExpressionContextForTest>(opCtx, kTestNss);
        _expCtx->setMongoProcessInterface(std::make_shared<MongoProcessInterfaceForTest>());
    }

    void insertDocuments(const std::vector<BSONObj>& docs) {
        for (const auto& doc : docs) {
            _client->insert(kTestNss, doc);
        }
    }

    /**
     * Sets up sharding metadata for the collection. The shard key is on the "skey" field.
     * Documents with skey in [min, splitPoint) are owned by this shard.
     * Documents with skey in [splitPoint, max) are orphans (owned by other shard).
     */
    CollectionMetadata setupShardingMetadata(int splitPoint) {
        OperationContext* opCtx = operationContext();
        const UUID uuid = [&] {
            AutoGetCollection autoColl(opCtx, kTestNss, MODE_IS);
            return autoColl->uuid();
        }();

        const ShardKeyPattern shardKeyPattern(BSON("skey" << 1));
        const KeyPattern keyPattern = shardKeyPattern.getKeyPattern();

        const OID epoch = OID::gen();
        const Timestamp timestamp(1, 1);
        ChunkVersion version({epoch, timestamp}, {1, 0});

        // Chunk owned by this shard: [MinKey, splitPoint)
        ChunkType ownedChunk(uuid,
                             ChunkRange{keyPattern.globalMin(), BSON("skey" << splitPoint)},
                             version,
                             kMyShardName);
        version.incMinor();

        // Chunk owned by other shard (orphans): [splitPoint, MaxKey)
        ChunkType orphanChunk(uuid,
                              ChunkRange{BSON("skey" << splitPoint), keyPattern.globalMax()},
                              version,
                              ShardId("otherShard"));

        auto rt = RoutingTableHistory::makeNew(kTestNss,
                                               uuid,
                                               keyPattern,
                                               false, /* unsplittable */
                                               nullptr,
                                               false,
                                               epoch,
                                               timestamp,
                                               /*timeseriesFields=*/boost::none,
                                               /*reshardingFields=*/boost::none,
                                               /*allowMigrations=*/true,
                                               {ownedChunk, orphanChunk});

        CurrentChunkManager cm(makeStandaloneRoutingTableHistory(std::move(rt)));
        ASSERT_EQ(2, cm.numChunks());

        CollectionMetadata metadata(std::move(cm), kMyShardName);

        {
            auto scopedCsr = CollectionShardingRuntime::acquireExclusive(opCtx, kTestNss);
            scopedCsr->setCollectionMetadata(opCtx, metadata);
        }

        return metadata;
    }

    std::pair<boost::intrusive_ptr<ShardRoleTransactionResourcesStasherForPipeline>,
              MultipleCollectionAccessor>
    createCatalogResources(boost::optional<CollectionMetadata> metadata = boost::none) {
        OperationContext* opCtx = operationContext();

        // Set the shard version to enable shard filtering if metadata is provided.
        boost::optional<ScopedSetShardRole> scopedSetShardRole;
        if (metadata) {
            scopedSetShardRole.emplace(opCtx,
                                       kTestNss,
                                       ShardVersionFactory::make(*metadata),
                                       /*databaseVersion=*/boost::none);
        }

        auto coll =
            acquireCollection(opCtx,
                              CollectionAcquisitionRequest::fromOpCtx(
                                  opCtx, kTestNss, AcquisitionPrerequisites::OperationType::kRead),
                              MODE_IS);

        auto collections = MultipleCollectionAccessor(
            std::move(coll), {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

        auto transactionResourcesStasher =
            make_intrusive<ShardRoleTransactionResourcesStasherForPipeline>();
        stashTransactionResourcesFromOperationContext(opCtx, transactionResourcesStasher.get());

        return {transactionResourcesStasher, std::move(collections)};
    }

    IdLookupTestComponents createIdLookup(
        boost::optional<CollectionMetadata> metadata = boost::none) {
        return buildIdLookup(_expCtx, createCatalogResources(std::move(metadata)));
    }

    // Runs the orphan-filtering scenario (shard key "skey", split at 10) and asserts only the 3
    // owned documents are returned. Shared by the flag-off and flag-on tests so both exercise an
    // identical body: orphan filtering must hold whether or not the optimized fast path is enabled.
    void assertFiltersOrphans(bool optimizedEnabled) {
        unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", optimizedEnabled};

        std::vector<BSONObj> docs{
            BSON("_id" << 0 << "skey" << 0 << "color" << "red"),      // owned
            BSON("_id" << 1 << "skey" << 5 << "color" << "blue"),     // owned
            BSON("_id" << 2 << "skey" << 10 << "color" << "green"),   // orphan
            BSON("_id" << 3 << "skey" << 15 << "color" << "yellow"),  // orphan
            BSON("_id" << 4 << "skey" << 9 << "color" << "purple"),   // owned
        };
        insertDocuments(docs);

        // Use the real collection UUID: with the optimized fast path on, the stage passes
        // expCtx->getUUID() to PreAcquiredCollectionAcquirer, which requires it to match the held
        // acquisition's UUID. (The flag-off local-read path does not validate it.)
        _expCtx->setUUID([&] {
            AutoGetCollection autoColl(operationContext(), kTestNss, MODE_IS);
            return autoColl->uuid();
        }());

        auto metadata = setupShardingMetadata(10);
        auto [idLookup, idLookupStage, collections] = createIdLookup(metadata);

        auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}},
                                                                   Document{{"_id", 1}},
                                                                   Document{{"_id", 2}},
                                                                   Document{{"_id", 3}},
                                                                   Document{{"_id", 4}}},
                                                                  _expCtx);
        exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

        // Only the 3 owned documents (skey < 10) are returned; orphans (_id 2, 3) are filtered.
        auto next = idLookupStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_DOCUMENT_EQ(next.releaseDocument(),
                           (Document{{"_id", 0}, {"skey", 0}, {"color", "red"sv}}));
        next = idLookupStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_DOCUMENT_EQ(next.releaseDocument(),
                           (Document{{"_id", 1}, {"skey", 5}, {"color", "blue"sv}}));
        next = idLookupStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_DOCUMENT_EQ(next.releaseDocument(),
                           (Document{{"_id", 4}, {"skey", 9}, {"color", "purple"sv}}));
        ASSERT_TRUE(idLookupStage->getNext().isEOF());

        // Verify metrics: 5 docs seen, 3 returned (2 orphans filtered).
        auto metrics = idLookup->getSearchIdLookupMetrics();
        ASSERT_EQ(5, metrics->getDocsSeenByIdLookup());
        ASSERT_EQ(3, metrics->getDocsReturnedByIdLookup());

        // Clearing collections as it needs to be destroyed before the stasher.
        collections.clear();
    }

    boost::intrusive_ptr<ExpressionContext> _expCtx;
    std::unique_ptr<DBDirectClient> _client;
};

// Orphan filtering must hold identically whether the optimized fast path is off or on. With the
// flag off, the local-read executor applies the acquisition's shard filter. With the flag on, the
// SBE executor puts a SHARDING_FILTER above the scan (INCLUDE_SHARD_FILTER on a sharded
// acquisition) that drops orphans post-read. Run the shared body with the flag off and on.
TEST_F(InternalSearchIdLookupOrphanFilteringTest, ShouldFilterOrphanDocumentsExpressDisabled) {
    assertFiltersOrphans(/*optimizedEnabled=*/false);
}

TEST_F(InternalSearchIdLookupOrphanFilteringTest, ShouldFilterOrphanDocumentsExpressEnabled) {
    assertFiltersOrphans(/*optimizedEnabled=*/true);
}

// On a sharded collection with the flag on, the stage builds the same SBE + local-read fallback
// chain as for an unsharded collection -- there's no sharded-ness branch on our layer. This test
// pins that executor choice.
TEST_F(InternalSearchIdLookupOrphanFilteringTest,
       StageHoldsSbeExecutorForShardedCollectionWhenFlagOn) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", true};
    _expCtx->setUUID([&] {
        AutoGetCollection autoColl(operationContext(), kTestNss, MODE_IS);
        return autoColl->uuid();
    }());
    auto metadata = setupShardingMetadata(10);
    auto [idLookup, idLookupStage, collections] = createIdLookup(metadata);

    auto* stage = dynamic_cast<exec::agg::InternalSearchIdLookUpStage*>(idLookupStage.get());
    ASSERT_TRUE(stage);
    auto* chain = dynamic_cast<const exec::agg::PrimaryWithFallbackSingleDocumentLookupExecutor*>(
        stage->getLookupExecutor_forTest());
    ASSERT_TRUE(chain);
    ASSERT_TRUE(
        dynamic_cast<const exec::agg::SbeSingleDocumentLookupExecutor*>(chain->primary_forTest()));
    ASSERT_TRUE(dynamic_cast<const exec::agg::InternalSearchIdLookUpLocalReadExecutor*>(
        chain->fallback_forTest()));

    // Clearing collections as it needs to be destroyed before the stasher.
    collections.clear();
}

// Helper namespace strings for view-binding tests.
const NamespaceString kViewNss =
    NamespaceString::createNamespaceString_forTest("unittests.view_test");
const NamespaceString kResolvedNss =
    NamespaceString::createNamespaceString_forTest("unittests.resolved_coll");

/**
 * Integration test verifying the full flow from LiteParsed -> StageParams -> DocumentSource.
 */
class InternalSearchIdLookupBuildDocumentSourceTest : public AggregationContextFixture {};

const auto kExplain = query_shape::SerializationOptions{
    .verbosity = boost::make_optional(ExplainOptions::Verbosity::kQueryPlanner)};

TEST_F(InternalSearchIdLookupBuildDocumentSourceTest,
       BuildDocumentSourceFromLiteParsedWithViewPipeline) {
    BSONObj spec = BSON(DocumentSourceInternalSearchIdLookUp::kStageName << BSON("limit" << 50LL));
    auto liteParsed =
        LiteParsedInternalSearchIdLookUp::parse(kTestNss, spec.firstElement(), LiteParserOptions{});

    // Simulate what handleView() does: invoke bindResolvedNamespace with a view pipeline.
    std::vector<BSONObj> viewPipeline = {BSON("$match" << BSON("active" << true)),
                                         BSON("$sort" << BSON("createdAt" << -1))};
    auto view = ResolvedNamespace::makeForView(kViewNss, kResolvedNss, viewPipeline);

    liteParsed->bindResolvedNamespace(view, {});

    // Now use the registry to build the DocumentSource from the LiteParsed.
    auto docSources = buildDocumentSource(*liteParsed, getExpCtx());

    ASSERT_EQ(docSources.size(), 1U);
    auto* idLookup = dynamic_cast<DocumentSourceInternalSearchIdLookUp*>(docSources.front().get());
    ASSERT_TRUE(idLookup != nullptr);

    // Verify that the stage was created with the correct limit.
    auto serialized = idLookup->serialize(kExplain);
    ASSERT_TRUE(serialized.isObject());
    auto serializedObj = serialized.getDocument().toBson();
    ASSERT_EQ(
        serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["limit"].safeNumberLong(),
        50);

    // Verify that the stage was created with the correct view pipeline.
    ASSERT_EQ(serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"]
                  .Array()
                  .size(),
              3);
    // $match added by idLookup.
    ASSERT_EQ(serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"]
                  .Array()[0]
                  .Obj()
                  .firstElementFieldNameStringData(),
              "$match");
    // $match from the view pipeline.
    ASSERT_EQ(serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"]
                  .Array()[1]
                  .Obj()
                  .firstElementFieldNameStringData(),
              "$match");
    // $sort from the view pipeline.
    ASSERT_EQ(serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"]
                  .Array()[2]
                  .Obj()
                  .firstElementFieldNameStringData(),
              "$sort");
}

TEST_F(InternalSearchIdLookupBuildDocumentSourceTest,
       BuildDocumentSourceFromLiteParsedWithoutViewPipeline) {
    BSONObj spec = BSON(DocumentSourceInternalSearchIdLookUp::kStageName << BSON("limit" << 25LL));
    auto liteParsed =
        LiteParsedInternalSearchIdLookUp::parse(kTestNss, spec.firstElement(), LiteParserOptions{});

    // Don't invoke bindResolvedNamespace.

    auto docSources = buildDocumentSource(*liteParsed, getExpCtx());

    ASSERT_EQ(docSources.size(), 1U);
    auto* idLookup = dynamic_cast<DocumentSourceInternalSearchIdLookUp*>(docSources.front().get());
    ASSERT_TRUE(idLookup != nullptr);

    // Verify the limit is correct.
    auto serialized = idLookup->serialize(kExplain);
    ASSERT_TRUE(serialized.isObject());
    auto serializedObj = serialized.getDocument().toBson();
    ASSERT_EQ(
        serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["limit"].safeNumberLong(),
        25);

    // Verify that the stage was created with no view pipeline.
    ASSERT_EQ(serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"]
                  .Array()
                  .size(),
              1);
    // $match added by idLookup.
    ASSERT_EQ(serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"]
                  .Array()[0]
                  .Obj()
                  .firstElementFieldNameStringData(),
              "$match");
}

TEST_F(InternalSearchIdLookupBuildDocumentSourceTest,
       HandleViewAndParseFromLiteParsedWithViewPipeline) {
    // Create a user pipeline with $_internalSearchIdLookup as the first stage and a $project after.
    std::vector<BSONObj> userStages = {
        BSON(DocumentSourceInternalSearchIdLookUp::kStageName << BSON("limit" << 100LL)),
        BSON("$project" << BSON("color" << 1 << "_id" << 1))};
    LiteParsedPipeline liteParsedPipeline(kTestNss, userStages);

    // Create a view with a $match and $addFields stage.
    std::vector<BSONObj> viewStages = {BSON("$match" << BSON("status" << "active")),
                                       BSON("$addFields" << BSON("timestamp" << "$$NOW"))};
    auto view = ResolvedNamespace::makeForView(kViewNss, kResolvedNss, viewStages);

    // Call handleView() on the full pipeline, simulating what runAggregate() does.
    liteParsedPipeline.handleView(view, ResolvedNamespaceMap{});

    // Since $_internalSearchIdLookup has kDoNothing policy, the view pipeline should NOT be
    // prepended. The LiteParsedPipeline should still have 2 stages, not 4.
    ASSERT_EQ(liteParsedPipeline.getStages().size(), 2U);
    ASSERT_EQ(liteParsedPipeline.getStages()[0]->getParseTimeName(),
              DocumentSourceInternalSearchIdLookUp::kStageName);
    ASSERT_EQ(liteParsedPipeline.getStages()[1]->getParseTimeName(), "$project");

    // Parse the full pipeline using Pipeline::parseFromLiteParsed().
    auto pipeline = Pipeline::parseFromLiteParsed(liteParsedPipeline, getExpCtx());
    ASSERT_TRUE(pipeline != nullptr);

    // The pipeline should have 2 document sources.
    const auto& sources = pipeline->getSources();
    ASSERT_EQ(sources.size(), 2U);

    // First stage should be $_internalSearchIdLookup with the view pipeline stored internally.
    auto* idLookup = dynamic_cast<DocumentSourceInternalSearchIdLookUp*>(sources.front().get());
    ASSERT_TRUE(idLookup != nullptr);

    auto serialized = idLookup->serialize(kExplain);
    auto serializedObj = serialized.getDocument().toBson();

    // Verify the view pipeline was captured in the idLookup's subPipeline. subPipeline should
    // contain: $match (id filter) + $match (view) + $addFields (view)
    auto subPipeline =
        serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"].Array();
    ASSERT_EQ(subPipeline.size(), 3U);
    ASSERT_EQ(subPipeline[0].Obj().firstElementFieldNameStringData(), "$match");      // id filter
    ASSERT_EQ(subPipeline[1].Obj().firstElementFieldNameStringData(), "$match");      // from view
    ASSERT_EQ(subPipeline[2].Obj().firstElementFieldNameStringData(), "$addFields");  // from view
}

TEST_F(InternalSearchIdLookupBuildDocumentSourceTest,
       HandleViewWithIdLookupNotFirstStagePrependsViewPipeline) {
    // Create a user pipeline where $_internalSearchIdLookup is NOT the first stage. In real usage,
    // this would be after a mongot stage like $search.
    std::vector<BSONObj> userStages = {
        BSON("$match" << BSON("x" << 1)),
        BSON(DocumentSourceInternalSearchIdLookUp::kStageName << BSON("limit" << 30LL))};
    LiteParsedPipeline liteParsedPipeline(kTestNss, userStages);

    ASSERT_EQ(liteParsedPipeline.getStages().size(), 2U);

    // Create a view pipeline.
    std::vector<BSONObj> viewStages = {BSON("$match" << BSON("active" << true))};
    auto view = ResolvedNamespace::makeForView(kViewNss, kResolvedNss, viewStages);

    // Call handleView().
    liteParsedPipeline.handleView(view, ResolvedNamespaceMap{});

    // Since the first stage is $match (which has kDefaultPrepend policy), the view pipeline should
    // be prepended. The LiteParsedPipeline should now have 3 stages.
    ASSERT_EQ(liteParsedPipeline.getStages().size(), 3U);
    ASSERT_EQ(liteParsedPipeline.getStages()[0]->getParseTimeName(), "$match");  // from view
    ASSERT_EQ(liteParsedPipeline.getStages()[1]->getParseTimeName(), "$match");  // original first
    ASSERT_EQ(liteParsedPipeline.getStages()[2]->getParseTimeName(),
              DocumentSourceInternalSearchIdLookUp::kStageName);

    // Parse the pipeline.
    auto pipeline = Pipeline::parseFromLiteParsed(liteParsedPipeline, getExpCtx());
    ASSERT_TRUE(pipeline != nullptr);

    const auto& sources = pipeline->getSources();
    ASSERT_EQ(sources.size(), 3U);

    // The $_internalSearchIdLookup stage (now third) should also have captured the view pipeline
    // via the callback.
    auto it = sources.begin();
    std::advance(it, 2);
    auto* idLookup = dynamic_cast<DocumentSourceInternalSearchIdLookUp*>(it->get());
    ASSERT_TRUE(idLookup != nullptr);

    auto serialized = idLookup->serialize(kExplain);
    auto serializedObj = serialized.getDocument().toBson();

    // Even though the view pipeline was prepended, the idLookup also captured it via its callback.
    // subPipeline should contain: $match (id filter) + $match (from view).
    auto subPipeline =
        serializedObj[DocumentSourceInternalSearchIdLookUp::kStageName]["subPipeline"].Array();
    ASSERT_EQ(subPipeline.size(), 2U);
    ASSERT_EQ(subPipeline[0].Obj().firstElementFieldNameStringData(), "$match");  // id filter
    ASSERT_EQ(subPipeline[1].Obj().firstElementFieldNameStringData(), "$match");  // from view
}

// Tests for the non-ticketed interval tracking behavior introduced to exclude mongot network I/O
// wait time from the tracked intervals, while still tracking in-memory post-search work.
// See internal_search_id_lookup_stage.cpp for the implementation.
//
// After each per-document acquire()/release() cycle, the inner local-lookup pipeline also runs
// and its own cursor stage calls release() upon completion, leaving hasIntervalStart=true. This
// interval covers the legitimate in-memory work period that follows the local read. The outer
// release() interval (which would span mongot network I/O) is immediately suppressed before the
// inner pipeline runs.

TEST_F(InternalSearchIdLookupWithCatalogTest, SearchIntervalOpenAfterPerDocumentLookup) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", false};
    expCtx->setUUID(UUID::gen());
    std::vector<BSONObj> docs{BSON("_id" << 0 << "x" << "a"), BSON("_id" << 1 << "x" << "b")};
    insertDocuments(kTestNss, docs);

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"_id", 0}}, Document{{"_id", 1}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    auto& tracker = getAggNonTicketedIntervalTracker(operationContext());
    ASSERT_FALSE(tracker.hasIntervalStart);

    // After each id lookup the inner cursor's release() opens an interval, so hasIntervalStart
    // is true when getNext() returns. That interval is then closed by acquire() at the start of
    // the next document's cycle, which suppresses any accumulated mongot network-wait time.
    auto next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_TRUE(tracker.hasIntervalStart);

    next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_TRUE(tracker.hasIntervalStart);

    // After EOF the interval remains open for subsequent in-memory stages (e.g. $sort, $group).
    ASSERT_TRUE(idLookupStage->getNext().isEOF());
    ASSERT_TRUE(tracker.hasIntervalStart);

    collections.clear();
}

// When the search source is empty (zero docs from mongot), no inner cursor ever runs, so
// openIntervalForSubsequentWork() must explicitly open the interval at EOF to ensure that
// subsequent in-memory aggregation stages (e.g. $sort on an empty result set) are tracked.
TEST_F(InternalSearchIdLookupWithCatalogTest, SearchIntervalExplicitlyOpenedForEmptySource) {
    expCtx->setUUID(UUID::gen());

    auto [idLookup, idLookupStage, collections] = createIdLookup();
    auto mockLocalStage = exec::agg::MockStage::createForTest({}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    auto& tracker = getAggNonTicketedIntervalTracker(operationContext());
    ASSERT_FALSE(tracker.hasIntervalStart);

    ASSERT_TRUE(idLookupStage->getNext().isEOF());
    ASSERT_TRUE(tracker.hasIntervalStart);

    collections.clear();
}

TEST_F(InternalSearchIdLookupWithCatalogTest, SearchIntervalOpenedAtLimitBasedEOF) {
    unittest::ServerParameterGuard flag{"featureFlagSearchOptimizedIdLookup", false};
    expCtx->setUUID(UUID::gen());
    std::vector<BSONObj> docs{BSON("_id" << 0 << "x" << "a"), BSON("_id" << 1 << "x" << "b")};
    insertDocuments(kTestNss, docs);

    // Build a stage with limit=1 to exercise the limit-based early EOF path.
    auto catalogResources = createCatalogResources();
    auto& [sharedStasher, collections] = catalogResources;
    DocumentSourceIdLookupSpec spec;
    spec.setLimit(1LL);
    auto idLookup = make_intrusive<DocumentSourceInternalSearchIdLookUp>(std::move(spec), expCtx);
    idLookup->bindCatalogInfo(collections, sharedStasher);
    auto idLookupStage = exec::agg::buildStage(idLookup);

    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"_id", 0}}, Document{{"_id", 1}}}, expCtx);
    exec::agg::MockStage::setSource_forTest(idLookupStage, mockLocalStage.get());

    auto& tracker = getAggNonTicketedIntervalTracker(operationContext());
    ASSERT_FALSE(tracker.hasIntervalStart);

    // After the first document the inner cursor's release() opened an interval.
    auto next = idLookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_TRUE(tracker.hasIntervalStart);

    // The next call hits the limit check; the interval remains open for subsequent in-memory work.
    ASSERT_TRUE(idLookupStage->getNext().isEOF());
    ASSERT_TRUE(tracker.hasIntervalStart);

    collections.clear();
}

// Looks up in-memory documents without catalog state, allowing tests to replace the
// OperationContext between getNext() calls.
class InMemoryLookupExecutor final : public exec::agg::SingleDocumentLookupExecutor {
public:
    explicit InMemoryLookupExecutor(std::vector<Document> docs) : _docs(std::move(docs)) {}

    LookupResult performLookup(const boost::intrusive_ptr<ExpressionContext>&,
                               const NamespaceString&,
                               boost::optional<UUID>,
                               const Document& documentKey,
                               boost::optional<Timestamp>) override {
        for (const auto& doc : _docs) {
            if (ValueComparator::kInstance.evaluate(doc["_id"] == documentKey["_id"])) {
                return {LookupResult::HandledStatus::kDocumentFound, doc};
            }
        }
        return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
    }

private:
    std::vector<Document> _docs;
};

int64_t operationTrackerPeakBytes(OperationContext* opCtx) {
    auto tracker = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtx);
    ASSERT_TRUE(tracker);
    const auto peak = tracker->peakTrackedMemoryBytes();
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtx, std::move(tracker));
    return peak;
}

int64_t operationTrackerInUseBytes(OperationContext* opCtx) {
    auto tracker = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtx);
    ASSERT_TRUE(tracker);
    const auto inUse = tracker->inUseTrackedMemoryBytes();
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtx, std::move(tracker));
    return inUse;
}

class InternalSearchIdLookupViewOpCtxSwapTest : public unittest::Test {
protected:
    /**
     * Check that rebuilding view stages per sub-batch charges the current operation's memory
     * tracker after a getMore swaps OperationContexts. View stage trackers retain raw pointers
     * to the operation tracker used at construction; reattach does not update them.
     *
     * If 'transferOperationTracker' is true, move the tracker to the new OperationContext as
     * ClientCursorPin does. Otherwise destroy it with the old context (SERVER-130899).
     *
     * Run under AddressSanitizer to detect writes through stale tracker pointers.
     */
    void runOpCtxSwap(bool transferOperationTracker) {
        unittest::ServerParameterGuard queryMemoryTracking{"featureFlagQueryMemoryTracking", true};
        unittest::ServerParameterGuard expressionMemoryTracking{
            "featureFlagExpressionMemoryTracking", true};
        QueryTestServiceContext serviceContext;

        // Declared before the stage so that it outlives the stage.
        ServiceContext::UniqueOperationContext opCtxB;

        auto opCtxA = serviceContext.makeOperationContext();
        auto expCtx = make_intrusive<ExpressionContextForTest>(opCtxA.get(), kTestNss);
        expCtx->setUUID(UUID::gen());

        const std::string pad(1024, 'p');
        std::vector<Document> docs;
        std::deque<exec::agg::GetNextResult> inputs;
        for (int i = 0; i < 5; ++i) {
            docs.push_back(Document{{"_id", i}, {"pad", pad}});
            inputs.emplace_back(Document{{"_id", i}});
        }

        // Evaluating four 1 KB strings charges over 4 KB to the $match stage's tracker. Field paths
        // prevent constant folding, and the array stays out of the output so the peak measures
        // view evaluation.
        auto viewApplier = exec::agg::InternalSearchIdLookUpViewApplier::make(
            expCtx,
            {fromjson("{$addFields: {v: 1}}"),
             fromjson("{$match: {$expr: {$gt: [{$size: [['$pad', '$pad', '$pad', '$pad']]}, "
                      "0]}}}")});
        ASSERT_TRUE(viewApplier);

        DocumentSourceIdLookupSpec spec;
        spec.setLimit(0LL);
        exec::agg::StagePtr stage = make_intrusive<exec::agg::InternalSearchIdLookUpStage>(
            DocumentSourceInternalSearchIdLookUp::kStageName,
            std::move(spec),
            expCtx,
            /*catalogResourceHandle=*/nullptr,
            std::make_shared<exec::agg::InternalSearchIdLookUpStage::SearchIdLookupMetrics>(),
            std::make_unique<InMemoryLookupExecutor>(docs),
            exec::agg::BatchedEnrichmentStage::Limits{.maxInputEvents = 2,
                                                      .maxInputBytes = 16 * 1024 * 1024,
                                                      .maxOutputBytes = 16 * 1024 * 1024},
            std::move(viewApplier));
        auto source = exec::agg::MockStage::createForTest(std::move(inputs), expCtx);
        exec::agg::MockStage::setSource_forTest(stage, source.get());

        const int64_t kViewChargeBytes = 4 * 1024;

        // One full sub-batch under the first OperationContext.
        for (int expectedId : {0, 1}) {
            auto next = stage->getNext();
            ASSERT_TRUE(next.isAdvanced());
            ASSERT_EQ(next.getDocument()["_id"].getInt(), expectedId);
            ASSERT_EQ(next.getDocument()["v"].getInt(), 1);
        }
        ASSERT_GT(operationTrackerPeakBytes(opCtxA.get()), kViewChargeBytes);
        // Closing the sub-batch destroyed the view stages, so none exist when the stage detaches.
        const auto* applier = asIdLookupStage(stage).getViewApplier_forTest();
        ASSERT_FALSE(applier->hasExecutableStages_forTest());
        ASSERT_EQ(applier->executableStagesBuilt_forTest(), 1u);

        // The getMore boundary: detach, then destroy the first OperationContext.
        stage->detachFromOperationContext();
        std::shared_ptr<OperationMemoryUsageTracker> transferredTracker;
        if (transferOperationTracker) {
            transferredTracker =
                OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtxA.get());
            ASSERT_TRUE(transferredTracker);
        }
        opCtxA.reset();

        opCtxB = serviceContext.makeOperationContext();
        if (transferredTracker) {
            OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtxB.get(),
                                                                  std::move(transferredTracker));
        }
        expCtx->setOperationContext(opCtxB.get());
        stage->reattachToOperationContext(opCtxB.get());

        // A full sub-batch and a partial final sub-batch under the second OperationContext.
        for (int expectedId : {2, 3, 4}) {
            auto next = stage->getNext();
            ASSERT_TRUE(next.isAdvanced());
            ASSERT_EQ(next.getDocument()["_id"].getInt(), expectedId);
            ASSERT_EQ(next.getDocument()["v"].getInt(), 1);
        }
        ASSERT_TRUE(stage->getNext().isEOF());
        // The view stages are built once per sub-batch: {0, 1}, {2, 3} and {4}.
        ASSERT_FALSE(applier->hasExecutableStages_forTest());
        ASSERT_EQ(applier->executableStagesBuilt_forTest(), 3u);

        ASSERT_GT(operationTrackerPeakBytes(opCtxB.get()), kViewChargeBytes);
        // The last sub-batch destroyed the view stages, so they leave no bytes charged. The
        // enrichment buffers are empty.
        ASSERT_EQ(asIdLookupStage(stage).bufferedMemoryBytes_forTest(), 0);
        ASSERT_EQ(operationTrackerInUseBytes(opCtxB.get()), 0);
    }
};

TEST_F(InternalSearchIdLookupViewOpCtxSwapTest,
       ViewStagesChargeTheCurrentOperationAfterOriginalOpCtxIsDestroyed) {
    runOpCtxSwap(/*transferOperationTracker=*/false);
}

TEST_F(InternalSearchIdLookupViewOpCtxSwapTest,
       ViewStagesChargeTheTransferredOperationTrackerAfterOriginalOpCtxIsDestroyed) {
    runOpCtxSwap(/*transferOperationTracker=*/true);
}

}  // namespace
}  // namespace mongo
