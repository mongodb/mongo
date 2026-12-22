// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/single_doc_lookup/express_single_document_lookup_executor.h"

#include "mongo/bson/json.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/exec/single_doc_lookup/collection_acquirer.h"
#include "mongo/db/exec/single_doc_lookup/mock_local_lookup_eligibility.h"
#include "mongo/db/exec/single_doc_lookup/single_document_lookup_stats.h"
#include "mongo/db/exec/single_doc_lookup/single_document_lookup_stats_test_util.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/router_role/routing_cache/shard_cannot_refresh_due_to_locks_held_exception.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/collection_sharding_runtime.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/shard_server_test_fixture.h"
#include "mongo/db/versioning_protocol/shard_version.h"
#include "mongo/db/versioning_protocol/shard_version_factory.h"
#include "mongo/db/versioning_protocol/stale_exception.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <functional>
#include <memory>

#include <boost/optional/optional.hpp>

namespace mongo::exec::agg {
namespace {
using namespace std::literals::string_view_literals;

using LookupResult = SingleDocumentLookupExecutor::LookupResult;
using otel::metrics::OtelMetricsCapturer;

const NamespaceString kTestNss =
    NamespaceString::createNamespaceString_forTest("test", "express_lookup");
const NamespaceString kShardedTestNss =
    NamespaceString::createNamespaceString_forTest("test", "express_lookup_sharded");

/**
 * Test acquirer whose acquireCollection() runs an injected callback that throws. Lets the exception
 * matrix be driven without a sharded fixture.
 */
class ThrowingCollectionAcquirer final : public CollectionAcquirer {
public:
    explicit ThrowingCollectionAcquirer(std::function<void()> thrower)
        : _thrower(std::move(thrower)) {}

    Handle acquireCollection(OperationContext*, const SingleDocumentLookupTarget&) override {
        _thrower();
        MONGO_UNREACHABLE;
    }

private:
    std::function<void()> _thrower;
};

class ExpressLookupTest : public CatalogTestFixture {
protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(), kTestNss, CollectionOptions()));
    }

    boost::intrusive_ptr<ExpressionContext> makeExpCtx() {
        return make_intrusive<ExpressionContextForTest>(operationContext(), kTestNss);
    }

    void insert(BSONObj doc) {
        std::vector<BSONObj> docs{doc};
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(
                operationContext(), kTestNss, AcquisitionPrerequisites::OperationType::kWrite),
            MODE_IX);
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(), coll.getCollectionPtr(), docs));
        wuow.commit();
    }

    void createClusteredCollection(const NamespaceString& nss) {
        CollectionOptions opts;
        opts.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
        ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, opts));
    }

    void createClusteredCollectionWithCaseInsensitiveCollation(const NamespaceString& nss) {
        CollectionOptions opts;
        opts.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
        opts.collation = BSON("locale" << "en" << "strength" << 2);
        ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, opts));
    }

    void dropIdIndex(const NamespaceString& nss) {
        OperationContext* opCtx = operationContext();
        AutoGetDb autoDb(opCtx, nss.dbName(), MODE_IX);
        Lock::CollectionLock collLock(opCtx, nss, MODE_X);
        WriteUnitOfWork wuow{opCtx};
        CollectionWriter coll{opCtx, nss};
        auto* indexCatalog = coll.getWritableCollection(opCtx)->getIndexCatalog();
        auto* entry = indexCatalog->getWritableEntryByName(opCtx, "_id_");
        ASSERT(entry);
        ASSERT_OK(indexCatalog->dropIndexEntry(opCtx, coll.getWritableCollection(opCtx), entry));
        wuow.commit();
    }

    void insertInto(const NamespaceString& nss, BSONObj doc) {
        std::vector<BSONObj> docs{doc};
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(
                operationContext(), nss, AcquisitionPrerequisites::OperationType::kWrite),
            MODE_IX);
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(), coll.getCollectionPtr(), docs));
        wuow.commit();
    }

    // Express executor over the real collection (OnDemand acquirer) with the given eligibility.
    ExpressSingleDocumentLookupExecutor makeExecutor(
        std::unique_ptr<LocalLookupEligibility> eligibility) {
        return ExpressSingleDocumentLookupExecutor(std::make_unique<OnDemandCollectionAcquirer>(),
                                                   std::move(eligibility));
    }

    // Same as makeExecutor(), but wired to the real process-global express cell so metrics tests
    // can observe recording. Other tests use makeExecutor()'s boost::none default so they don't
    // have an incidental side effect on the process-global counters.
    ExpressSingleDocumentLookupExecutor makeExecutorWithRealRecorder(
        std::unique_ptr<LocalLookupEligibility> eligibility) {
        return ExpressSingleDocumentLookupExecutor(
            std::make_unique<OnDemandCollectionAcquirer>(),
            std::move(eligibility),
            exec::SingleDocumentLookupStatsRecorder::makeUpdateLookupExpressRecorder());
    }

    LookupResult lookup(ExpressSingleDocumentLookupExecutor& exec, const Document& documentKey) {
        return exec.performLookup(makeExpCtx(),
                                  SingleDocumentLookupTarget::byNamespace(kTestNss),
                                  documentKey,
                                  boost::none);
    }

    LookupResult lookupByUuid(ExpressSingleDocumentLookupExecutor& exec,
                              const NamespaceString& eventNss,
                              const UUID& uuid,
                              const BSONObj& documentKey) {
        return exec.performLookup(makeExpCtx(),
                                  SingleDocumentLookupTarget::byUUID(eventNss, uuid),
                                  Document(documentKey),
                                  boost::none);
    }

    UUID currentUuid() {
        auto uuid = CollectionCatalog::get(operationContext())
                        ->lookupUUIDByNSS(operationContext(), kTestNss);
        ASSERT_TRUE(uuid);
        return *uuid;
    }
};

using ExpressLookupDeathTest = ExpressLookupTest;

// --- Constructor invariants -------------------------------------------------------------------

DEATH_TEST_REGEX_F(ExpressLookupDeathTest, TassertsOnNullAcquirer, "Tripwire assertion.*12841300") {
    ExpressSingleDocumentLookupExecutor(nullptr, MockLocalLookupEligibility::makeAlwaysLocal());
}

DEATH_TEST_REGEX_F(ExpressLookupDeathTest,
                   TassertsOnNullEligibility,
                   "Tripwire assertion.*12841301") {
    ExpressSingleDocumentLookupExecutor(std::make_unique<OnDemandCollectionAcquirer>(), nullptr);
}

// --- Eligibility gating (C1.6 / C3.1) ---------------------------------------------------------

TEST_F(ExpressLookupTest, UnknownEligibilityReturnsNotHandled) {
    insert(BSON("_id" << 1));
    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysUnknown());
    auto result = lookup(exec, Document{{"_id", 1}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kNotHandled);
}

TEST_F(ExpressLookupTest, LookupByUuidIgnoresTheEventNamespace) {
    const BSONObj doc = BSON("_id" << 1 << "x" << "hello");
    insert(doc);

    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    // The event's namespace is stale (the collection was renamed); only the UUID identifies it.
    const auto staleNss =
        NamespaceString::createNamespaceString_forTest(kTestNss.db_forTest(), "oldName");
    auto result = lookupByUuid(exec, staleNss, currentUuid(), fromjson("{_id: 1}"));

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(result.document->toBson(), doc);
}

TEST_F(ExpressLookupTest, UuidTargetRequiresALocalDecision) {
    auto eligibility = std::make_unique<MockLocalLookupEligibility>(
        [](const boost::intrusive_ptr<ExpressionContext>&, const NamespaceString&, const Document&)
            -> LocalLookupEligibility::Decision { return LocalLookupEligibility::Unknown{}; });
    auto exec = makeExecutor(std::move(eligibility));
    insert(BSON("_id" << 1));

    ASSERT_THROWS_CODE(lookupByUuid(exec, kTestNss, currentUuid(), fromjson("{_id: 1}")),
                       AssertionException,
                       13996801);
}

// --- Happy paths (C1.1 / C1.3 / C3.2) ---------------------------------------------------------

// An existing _id is found and the full document returned. This fixture's collection is unsharded,
// so this also covers the shard-filter no-op: Express always requests the acquisition's shard
// filter, but an unsharded acquisition has none to apply (getShardingFilter() would tassert), so
// the document is returned unfiltered. Orphan dropping on a truly sharded collection is exercised
// end-to-end by the $_internalSearchIdLookup orphan tests with the feature flag on.
TEST_F(ExpressLookupTest, FindsExistingDocument) {
    insert(BSON("_id" << 1 << "value" << "hello"));
    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = lookup(exec, Document{{"_id", 1}});

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_TRUE(result.document.has_value());
    ASSERT_BSONOBJ_EQ(result.document->toBson(), BSON("_id" << 1 << "value" << "hello"));
}

TEST_F(ExpressLookupTest, AbsentDocumentReturnsHandledNotFound) {
    insert(BSON("_id" << 1));
    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = lookup(exec, Document{{"_id", 404}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentNotFound);
}

// --- _id-only seek behaviour (C1.7 / C3.5) ----------------------------------------------------

TEST_F(ExpressLookupTest, DocumentKeyWithoutIdReturnsNotHandled) {
    insert(BSON("_id" << 1 << "sk" << 5));
    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = lookup(exec, Document{{"sk", 5}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kNotHandled);
}

TEST_F(ExpressLookupTest, MultiFieldDocumentKeyMatchesById) {
    insert(BSON("_id" << 1 << "sk" << 5));
    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    // Sharded-shape documentKey {_id, sk}: must be served locally by matching _id alone.
    auto result = lookup(exec, Document{{"_id", 1}, {"sk", 5}});

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(result.document->toBson(), BSON("_id" << 1 << "sk" << 5));
}

TEST_F(ExpressLookupTest, IdOnlyLookupIgnoresStaleShardKeyInDocumentKey) {
    insert(BSON("_id" << 1 << "sk" << 1));
    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    // documentKey carries a stale shard-key value; the _id-only seek returns the on-disk document.
    auto result = lookup(exec, Document{{"_id", 1}, {"sk", 999}});

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(result.document->toBson(), BSON("_id" << 1 << "sk" << 1));
}

// --- Missing _id index -------------------------------------------------------------------------

// A non-clustered collection missing its _id index must not plan a collection scan: the executor
// declines so the caller's aggregation fallback resolves it instead.
TEST_F(ExpressLookupTest, MissingIdIndexOnNonClusteredCollectionReturnsNotHandled) {
    insert(BSON("_id" << 1));
    dropIdIndex(kTestNss);

    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = lookup(exec, Document{{"_id", 1}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kNotHandled);
}

// --- Missing collection -----------------------------------------------------------------------

TEST_F(ExpressLookupTest, MissingCollectionReturnsHandledNotFound) {
    auto otherNss = NamespaceString::createNamespaceString_forTest("test", "does_not_exist");
    ExpressSingleDocumentLookupExecutor exec(std::make_unique<OnDemandCollectionAcquirer>(),
                                             MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = exec.performLookup(makeExpCtx(),
                                     SingleDocumentLookupTarget::byNamespace(otherNss),
                                     Document{{"_id", 1}},
                                     boost::none);
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentNotFound);
}

// --- Exception matrix (C1.4 / C3.3) -----------------------------------------------------------

TEST_F(ExpressLookupTest, NamespaceNotFoundReturnsHandledNotFound) {
    ExpressSingleDocumentLookupExecutor exec(std::make_unique<ThrowingCollectionAcquirer>([] {
                                                 uasserted(ErrorCodes::NamespaceNotFound,
                                                           "ns gone");
                                             }),
                                             MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = lookup(exec, Document{{"_id", 1}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentNotFound);
}

// On a sharded cluster, eligibility routing (not just collection acquisition) can throw
// NamespaceNotFound when the *database* has been dropped, before the acquisition body ever runs.
// That must also be mapped to kDocumentNotFound rather than propagating out of performLookup.
TEST_F(ExpressLookupTest, EligibilityRunThrowsNamespaceNotFoundReturnsHandledNotFound) {
    auto eligibility = std::make_unique<MockLocalLookupEligibility>(
        [](const boost::intrusive_ptr<ExpressionContext>&,
           const NamespaceString&,
           const Document&) -> LocalLookupEligibility::Decision {
            uasserted(ErrorCodes::NamespaceNotFound, "database not found");
        });
    ExpressSingleDocumentLookupExecutor exec(std::make_unique<OnDemandCollectionAcquirer>(),
                                             std::move(eligibility));
    auto result = lookup(exec, Document{{"_id", 1}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentNotFound);
}

TEST_F(ExpressLookupTest, ShardCannotRefreshDueToLocksHeldPropagates) {
    ExpressSingleDocumentLookupExecutor exec(
        std::make_unique<ThrowingCollectionAcquirer>(
            [] { uasserted(ShardCannotRefreshDueToLocksHeldInfo(kTestNss), "locks held"); }),
        MockLocalLookupEligibility::makeAlwaysLocal());
    ASSERT_THROWS_CODE(lookup(exec, Document{{"_id", 1}}),
                       DBException,
                       ErrorCodes::ShardCannotRefreshDueToLocksHeld);
}

TEST_F(ExpressLookupTest, UnhandledExceptionPropagates) {
    ExpressSingleDocumentLookupExecutor exec(std::make_unique<ThrowingCollectionAcquirer>([] {
                                                 uasserted(ErrorCodes::InternalError, "boom");
                                             }),
                                             MockLocalLookupEligibility::makeAlwaysLocal());
    ASSERT_THROWS_CODE(lookup(exec, Document{{"_id", 1}}), DBException, ErrorCodes::InternalError);
}

// CAR errors (StaleConfig etc.) propagate out of the body: the eligibility owns refresh + retry
// inside run(). The non-routing AlwaysLocal impl has no route() wrapper, so the error escapes
// performLookup; the routing-aware impl's refresh + retry is covered by
// ShardedEligibilityRouteTest.
TEST_F(ExpressLookupTest, StaleConfigPropagates) {
    ExpressSingleDocumentLookupExecutor exec(
        std::make_unique<ThrowingCollectionAcquirer>([] {
            uasserted(StaleConfigInfo(
                          kTestNss, ShardVersion::UNTRACKED(), boost::none, ShardId("shard0")),
                      "stale config");
        }),
        MockLocalLookupEligibility::makeAlwaysLocal());

    ASSERT_THROWS_CODE(lookup(exec, Document{{"_id", 1}}), DBException, ErrorCodes::StaleConfig);
}

// --- _id shapes and collation -----------------------------------------------------------------

TEST_F(ExpressLookupTest, ObjectValuedIdWithOperatorShapeMatchesByEquality) {
    // A DBRef-shaped _id: its first field name starts with '$'. The lookup must match it by
    // equality rather than misparsing it as a query operator.
    const BSONObj dbRefId = BSON("$ref" << "other" << "$id" << 1);
    insert(BSON("_id" << dbRefId));
    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());

    auto result = lookup(exec, Document{{"_id", dbRefId}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(result.document->toBson(), BSON("_id" << dbRefId));
}

TEST_F(ExpressLookupTest, IdLookupUsesCollectionDefaultCollation) {
    // A collection whose _id index is encoded under a case-insensitive default collation. The
    // lookup must adopt that collation, or the _id seek computes simple-collation bounds and
    // misses.
    const auto ciNss = NamespaceString::createNamespaceString_forTest("test", "ci_collation");
    CollectionOptions options;
    options.collation = BSON("locale" << "en" << "strength" << 2);
    ASSERT_OK(storageInterface()->createCollection(operationContext(), ciNss, options));
    {
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(
                operationContext(), ciNss, AcquisitionPrerequisites::OperationType::kWrite),
            MODE_IX);
        WriteUnitOfWork wuow{operationContext()};
        std::vector<BSONObj> docs{BSON("_id" << "abc")};
        ASSERT_OK(Helpers::insert(operationContext(), coll.getCollectionPtr(), docs));
        wuow.commit();
    }

    ExpressSingleDocumentLookupExecutor exec(std::make_unique<OnDemandCollectionAcquirer>(),
                                             MockLocalLookupEligibility::makeAlwaysLocal());
    // Same _id value with different case; under the collection's case-insensitive collation it must
    // still resolve to the stored document.
    auto result =
        exec.performLookup(make_intrusive<ExpressionContextForTest>(operationContext(), ciNss),
                           SingleDocumentLookupTarget::byNamespace(ciNss),
                           Document{{"_id", "ABC"sv}},
                           boost::none);
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(result.document->toBson(), BSON("_id" << "abc"));
}

// --- Clustered collections ---------------------------------------------------------------------
//
// Mirrors sbe_single_document_lookup_executor_test.cpp's clustered-collection coverage
// (ClusteredScalarIdEngagesSlotBinder / ClusteredCompoundIdEngagesSlotBinder /
// NonSimpleCollationDeclinesClusteredFastPath): the Express executor independently implements its
// own clustered path (isClusteredOnId branch in makeExpressExecutor), so it needs its own coverage
// rather than relying on the SBE executor's.

TEST_F(ExpressLookupTest, ClusteredScalarIdFindsExistingDocument) {
    const auto nss = NamespaceString::createNamespaceString_forTest("test", "express_clustered");
    createClusteredCollection(nss);
    insertInto(nss, BSON("_id" << 1 << "value" << "hello"));

    ExpressSingleDocumentLookupExecutor exec(std::make_unique<OnDemandCollectionAcquirer>(),
                                             MockLocalLookupEligibility::makeAlwaysLocal());
    auto result =
        exec.performLookup(make_intrusive<ExpressionContextForTest>(operationContext(), nss),
                           SingleDocumentLookupTarget::byNamespace(nss),
                           Document{{"_id", 1}},
                           boost::none);

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(result.document->toBson(), BSON("_id" << 1 << "value" << "hello"));
}

// Clustered collection with a compound BSON _id, mimicking config.system.preimages's shape
// (ChangeStreamPreImageId: nsUUID + ts + applyOpsIndex), the same shape exercised by the SBE
// executor's ClusteredCompoundIdEngagesSlotBinder.
TEST_F(ExpressLookupTest, ClusteredCompoundIdFindsExistingDocument) {
    const auto nss =
        NamespaceString::createNamespaceString_forTest("test", "express_clustered_compound");
    createClusteredCollection(nss);

    auto uuidA = UUID::gen();
    auto id1 = BSON("nsUUID" << uuidA.toBSON().firstElement() << "ts" << Timestamp(100, 1)
                             << "applyOpsIndex" << 0);
    auto id2 = BSON("nsUUID" << uuidA.toBSON().firstElement() << "ts" << Timestamp(101, 1)
                             << "applyOpsIndex" << 0);
    insertInto(nss, BSON("_id" << id1 << "body" << "first"));
    insertInto(nss, BSON("_id" << id2 << "body" << "second"));

    ExpressSingleDocumentLookupExecutor exec(std::make_unique<OnDemandCollectionAcquirer>(),
                                             MockLocalLookupEligibility::makeAlwaysLocal());
    auto expCtx = make_intrusive<ExpressionContextForTest>(operationContext(), nss);

    auto r1 = exec.performLookup(
        expCtx, SingleDocumentLookupTarget::byNamespace(nss), Document{{"_id", id1}}, boost::none);
    ASSERT_EQ(r1.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(r1.document->toBson(), BSON("_id" << id1 << "body" << "first"));

    auto r2 = exec.performLookup(
        expCtx, SingleDocumentLookupTarget::byNamespace(nss), Document{{"_id", id2}}, boost::none);
    ASSERT_EQ(r2.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(r2.document->toBson(), BSON("_id" << id2 << "body" << "second"));
}

// Unlike SBE's SlotBinder::make (which declines a clustered collection with a non-simple
// collation because its RecordId encoding can't apply collation keys), Express's
// makeExpressExecutorForFindByClusteredId has no such decline branch: it must still return the
// correct document under a non-simple collation on a clustered collection.
TEST_F(ExpressLookupTest, ClusteredCollectionWithNonSimpleCollationFindsExistingDocument) {
    const auto nss = NamespaceString::createNamespaceString_forTest("test", "express_clustered_ci");
    createClusteredCollectionWithCaseInsensitiveCollation(nss);
    insertInto(nss, BSON("_id" << "abc"));

    ExpressSingleDocumentLookupExecutor exec(std::make_unique<OnDemandCollectionAcquirer>(),
                                             MockLocalLookupEligibility::makeAlwaysLocal());
    auto result =
        exec.performLookup(make_intrusive<ExpressionContextForTest>(operationContext(), nss),
                           SingleDocumentLookupTarget::byNamespace(nss),
                           Document{{"_id", "ABC"sv}},
                           boost::none);

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_BSONOBJ_EQ(result.document->toBson(), BSON("_id" << "abc"));
}

// --- Metrics recording ------------------------------------------------------------------------

TEST_F(ExpressLookupTest, FoundDocumentRecordsFoundAndLatency) {
    OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    insert(BSON("_id" << 1 << "value" << "hello"));
    auto exec = makeExecutorWithRealRecorder(MockLocalLookupEligibility::makeAlwaysLocal());

    const auto before = snapshotExpressCell(capturer);
    auto result = lookup(exec, Document{{"_id", 1}});
    const auto after = snapshotExpressCell(capturer);

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
    ASSERT_EQ(after.found, before.found + 1);
    ASSERT_EQ(after.notFound, before.notFound);
    ASSERT_EQ(after.notHandled, before.notHandled);
    ASSERT_EQ(after.latencyCount, before.latencyCount + 1);
}

TEST_F(ExpressLookupTest, AbsentDocumentRecordsNotFound) {
    OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    insert(BSON("_id" << 1));
    auto exec = makeExecutorWithRealRecorder(MockLocalLookupEligibility::makeAlwaysLocal());

    const auto before = snapshotExpressCell(capturer);
    auto result = lookup(exec, Document{{"_id", 404}});
    const auto after = snapshotExpressCell(capturer);

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentNotFound);
    ASSERT_EQ(after.found, before.found);
    ASSERT_EQ(after.notFound, before.notFound + 1);
    ASSERT_EQ(after.notHandled, before.notHandled);
    ASSERT_EQ(after.latencyCount, before.latencyCount + 1);
}

TEST_F(ExpressLookupTest, UnknownDecisionRecordsNotHandledWithNoLatency) {
    OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    insert(BSON("_id" << 1));
    auto exec = makeExecutorWithRealRecorder(MockLocalLookupEligibility::makeAlwaysUnknown());

    const auto before = snapshotExpressCell(capturer);
    auto result = lookup(exec, Document{{"_id", 1}});
    const auto after = snapshotExpressCell(capturer);

    ASSERT_EQ(result.status, LookupResult::HandledStatus::kNotHandled);
    ASSERT_EQ(after.found, before.found);
    ASSERT_EQ(after.notFound, before.notFound);
    ASSERT_EQ(after.notHandled, before.notHandled + 1);
    // A declined lookup carries no meaningful latency.
    ASSERT_EQ(after.latencyCount, before.latencyCount);
}

// --- Shard filtering -----------------------------------------------------------------------
//
// Exercises the acquisition's real shard filter against a physically-present orphan, rather than
// asserting on an eligibility's checksShardKeyOwnership() flag in isolation: proves the executor
// actually applies (or skips) shard filtering, not just that the flag it reads is set correctly.
// Mirrored by the behavioral tests in sbe_single_document_lookup_executor_test.cpp's
// SbeSingleDocumentLookupExecutorShardFilteringTest, which additionally inspects the compiled plan
// for the shard-filter stage (not possible here: Express has no plan tree to introspect).

class ExpressLookupShardFilteringTest : public ShardServerTestFixture {
protected:
    void setUp() override {
        ShardServerTestFixture::setUp();
        _client = std::make_unique<DBDirectClient>(operationContext());
        _client->createCollection(kShardedTestNss);
    }

    boost::intrusive_ptr<ExpressionContext> makeExpCtx() {
        return make_intrusive<ExpressionContextForTest>(operationContext(), kShardedTestNss);
    }

    // Shard key "sk", split at 'splitPoint': documents with sk < splitPoint are owned by this
    // shard, sk >= splitPoint are orphans physically present here but owned by "otherShard".
    CollectionMetadata setupShardingMetadata(int splitPoint) {
        OperationContext* opCtx = operationContext();
        const UUID uuid = [&] {
            AutoGetCollection autoColl(opCtx, kShardedTestNss, MODE_IS);
            return autoColl->uuid();
        }();

        const ShardKeyPattern shardKeyPattern(BSON("sk" << 1));
        const KeyPattern keyPattern = shardKeyPattern.getKeyPattern();
        const OID epoch = OID::gen();
        const Timestamp timestamp(1, 1);
        ChunkVersion version({epoch, timestamp}, {1, 0});

        ChunkType ownedChunk(uuid,
                             ChunkRange{keyPattern.globalMin(), BSON("sk" << splitPoint)},
                             version,
                             kMyShardName);
        version.incMinor();
        ChunkType orphanChunk(uuid,
                              ChunkRange{BSON("sk" << splitPoint), keyPattern.globalMax()},
                              version,
                              ShardId("otherShard"));

        auto rt = RoutingTableHistory::makeNew(kShardedTestNss,
                                               uuid,
                                               keyPattern,
                                               /*unsplittable=*/false,
                                               nullptr,
                                               false,
                                               epoch,
                                               timestamp,
                                               /*timeseriesFields=*/boost::none,
                                               /*reshardingFields=*/boost::none,
                                               /*allowMigrations=*/true,
                                               {ownedChunk, orphanChunk});
        CurrentChunkManager cm(makeStandaloneRoutingTableHistory(std::move(rt)));
        CollectionMetadata metadata(std::move(cm), kMyShardName);

        auto scopedCsr = CollectionShardingRuntime::acquireExclusive(opCtx, kShardedTestNss);
        scopedCsr->setCollectionMetadata(opCtx, metadata);
        return metadata;
    }

    ExpressSingleDocumentLookupExecutor makeExecutor(
        std::unique_ptr<LocalLookupEligibility> eligibility) {
        return ExpressSingleDocumentLookupExecutor(std::make_unique<OnDemandCollectionAcquirer>(),
                                                   std::move(eligibility));
    }

    LookupResult lookup(ExpressSingleDocumentLookupExecutor& exec, const Document& documentKey) {
        return exec.performLookup(makeExpCtx(),
                                  SingleDocumentLookupTarget::byNamespace(kShardedTestNss),
                                  documentKey,
                                  boost::none);
    }

    std::unique_ptr<DBDirectClient> _client;
};

// AlwaysLocal-shaped eligibility (checksShardKeyOwnership() == false, see
// AlwaysLocalDoesNotCheckShardKeyOwnership in local_lookup_eligibility_test.cpp): the executor must
// apply the acquisition's shard filter and drop a physically-present orphan. Mirrors
// SbeSingleDocumentLookupExecutorShardFilteringTest's
// EligibilityWithoutOwnershipCheckAppliesShardFilterAndDropsOrphan.
TEST_F(ExpressLookupShardFilteringTest,
       EligibilityWithoutOwnershipCheckAppliesShardFilterAndDropsOrphan) {
    auto metadata = setupShardingMetadata(/*splitPoint=*/10);
    _client->insert(kShardedTestNss, BSON("_id" << 1 << "sk" << 99));  // orphan: sk >= 10

    ScopedSetShardRole scopedSetShardRole{
        operationContext(), kShardedTestNss, ShardVersionFactory::make(metadata), boost::none};

    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = lookup(exec, Document{{"_id", 1}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentNotFound);
}

// Same eligibility shape, but the looked-up document is owned: the shard filter is applied but has
// nothing to drop, so the document is still returned. SBE's analog,
// EligibilityWithoutOwnershipCheckIncludesShardFilterStage, additionally asserts the compiled plan
// includes the shard-filter stage (Express has no plan tree to introspect).
TEST_F(ExpressLookupShardFilteringTest,
       EligibilityWithoutOwnershipCheckReturnsOwnedDocumentUnfiltered) {
    auto metadata = setupShardingMetadata(/*splitPoint=*/10);
    _client->insert(kShardedTestNss, BSON("_id" << 1 << "sk" << 1));  // owned: sk < 10

    ScopedSetShardRole scopedSetShardRole{
        operationContext(), kShardedTestNss, ShardVersionFactory::make(metadata), boost::none};

    auto exec = makeExecutor(MockLocalLookupEligibility::makeAlwaysLocal());
    auto result = lookup(exec, Document{{"_id", 1}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
}

// An eligibility whose Local decision already resolved ownership from the shard key: the executor
// must skip the redundant shard filter, so even a physically-present orphan is returned. Mirrors
// SbeSingleDocumentLookupExecutorShardFilteringTest's
// EligibilityThatChecksOwnershipSkipsShardFilterAndReturnsOrphan.
TEST_F(ExpressLookupShardFilteringTest,
       EligibilityThatChecksOwnershipSkipsShardFilterAndReturnsOrphan) {
    auto metadata = setupShardingMetadata(/*splitPoint=*/10);
    _client->insert(kShardedTestNss, BSON("_id" << 1 << "sk" << 99));  // orphan: sk >= 10

    ScopedSetShardRole scopedSetShardRole{
        operationContext(), kShardedTestNss, ShardVersionFactory::make(metadata), boost::none};

    auto eligibility = MockLocalLookupEligibility::makeAlwaysLocal();
    eligibility->setChecksShardKeyOwnership(true);
    auto exec = makeExecutor(std::move(eligibility));
    auto result = lookup(exec, Document{{"_id", 1}});
    ASSERT_EQ(result.status, LookupResult::HandledStatus::kDocumentFound);
}

}  // namespace
}  // namespace mongo::exec::agg
