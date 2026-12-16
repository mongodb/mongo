// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/bucket_catalog/bucket_catalog.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/client.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_catalog_internal.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_metadata.h"
#include "mongo/db/timeseries/bucket_catalog/execution_stats.h"
#include "mongo/db/timeseries/bucket_compression.h"
#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"
#include "mongo/db/timeseries/storage/time_partition.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_test_fixture.h"
#include "mongo/stdx/thread.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"

#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/node_hash_map.h>
#include <absl/meta/type_traits.h>
#include <boost/optional/optional.hpp>

namespace mongo::timeseries::bucket_catalog {
namespace {
using namespace std::literals::string_view_literals;
constexpr std::string_view kNumActiveBuckets = "numActiveBuckets"sv;
constexpr std::string_view kNumSchemaChanges = "numBucketsClosedDueToSchemaChange"sv;
constexpr std::string_view kNumBucketsReopened = "numBucketsReopened"sv;
constexpr std::string_view kNumArchivedDueToMemoryThreshold =
    "numBucketsArchivedDueToMemoryThreshold"sv;
constexpr std::string_view kNumClosedDueToReopening = "numBucketsClosedDueToReopening"sv;
constexpr std::string_view kNumClosedDueToTimeForward = "numBucketsClosedDueToTimeForward"sv;
constexpr std::string_view kNumClosedDueToMemoryThreshold =
    "numBucketsClosedDueToMemoryThreshold"sv;
constexpr std::string_view kNumClosedDueToCount = "numBucketsClosedDueToCount"sv;
constexpr std::string_view kNumClosedDueToSize = "numBucketsClosedDueToSize"sv;
constexpr std::string_view kNumClosedDueToCachePressure = "numBucketsClosedDueToCachePressure"sv;

class BucketCatalogTest : public TimeseriesTestFixture {
protected:
    class RunBackgroundTaskAndWaitForFailpoint {
        stdx::thread _taskThread;

    public:
        RunBackgroundTaskAndWaitForFailpoint(const std::string& failpointName,
                                             std::function<void()>&& fn);
        ~RunBackgroundTaskAndWaitForFailpoint();
    };

    std::pair<ServiceContext::UniqueClient, ServiceContext::UniqueOperationContext>
    _makeOperationContext();

    // Meta-sorted helpers for tests that use META_SORTED_TEST_CTX. They operate on the series and
    // stripe described by 'ctx' and always use _ns1's collator.
    //
    // Allocates a new meta-sorted bucket for the window containing 'time'.
    MetaSortedBucket& _allocateMetaSortedBucket(BatchedInsertContext& ctx, Date_t time);

    // Calls stageMetaSortedWritesToBucketCatalog() with _ns1's collator. The reopening-only
    // arguments are ignored by that function, so they are null here.
    void _stageMetaSortedWrites(BatchedInsertContext& ctx, TimeseriesWriteBatches& writeBatches);

    // Returns the eligible meta-sorted bucket for 'ctx.key' at 'time', allocating one if needed.
    MetaSortedBucket& _getEligibleMetaSortedBucket(BatchedInsertContext& ctx, Date_t time);

    // As above, but for 'key' instead of 'ctx.key'.
    MetaSortedBucket& _getEligibleMetaSortedBucket(BatchedInsertContext& ctx,
                                                   const BucketKey& key,
                                                   Date_t time);

    // Stages one measurement per element of 'times' for _metaValue into the eligible meta-sorted
    // bucket for the window containing 'times[0]', creating the bucket on first use. Returns the
    // resulting batch; 'bucket' is set to the bucket it was staged into.
    std::shared_ptr<MetaSortedWriteBatch> _stageMetaSortedBatch(const std::vector<Date_t>& times,
                                                                MetaSortedBucket*& bucket);

    void _commit(const NamespaceString& ns,
                 const std::shared_ptr<WriteBatch>& batch,
                 uint16_t numPreviouslyCommittedMeasurements,
                 size_t expectedBatchSize = 1);

    std::shared_ptr<bucket_catalog::WriteBatch> _insertOneWithoutReopening(
        OperationContext* opCtx,
        BucketCatalog& catalog,
        const mongo::NamespaceString& nss,
        const UUID& uuid,
        const mongo::BSONObj& doc);

    // Sets up the two buckets an interrupted-reopening test needs: an archived bucket at
    // 'archivedTime' for archive-based reopening to target, and an open bucket two hours earlier
    // for the first staged measurement to land in. Both are committed. Returns the open bucket's
    // batch.
    std::shared_ptr<WriteBatch> _makeArchivedAndOpenBuckets(Date_t archivedTime);

    // Stages 'insertContext' on behalf of 'opCtx', which is killed and parked in archived-bucket
    // reopening, and asserts that staging throws Interrupted.
    void _stageInsertBatchExpectingInterrupt(const Collection* bucketsColl,
                                             OperationContext* opCtx,
                                             BatchedInsertContext& insertContext);

    // Check that each group of objects has compatible schema with itself, but that inserting the
    // first object in new group closes the existing bucket and opens a new one
    void _testMeasurementSchema(
        const std::initializer_list<std::initializer_list<BSONObj>>& groups);

    StatusWith<tracking::unique_ptr<Bucket>> _testRehydrateBucket(const CollectionPtr& coll,
                                                                  const BSONObj& bucketDoc);

    Status _reopenBucket(
        const CollectionPtr& coll,
        const BSONObj& bucketDoc,
        const boost::optional<unsigned long>& rehydrateEra = boost::none,
        const boost::optional<unsigned long>& loadBucketIntoCatalogEra = boost::none,
        const boost::optional<BucketKey>& bucketKey = boost::none,
        const boost::optional<internal::BucketDocumentValidator>& documentValidator = boost::none);

    BSONObj _getCompressedBucketDoc(const BSONObj& bucketDoc);

    BSONObj _getMetadata(BucketCatalog& catalog, const BucketId& bucketId);

    RolloverReason _rolloverReason(const std::shared_ptr<WriteBatch>& batch);

    void _testBucketMetadataFieldOrdering(const BSONObj& inputMetadata,
                                          const BSONObj& expectedMetadata);
    boost::optional<bucket_catalog::BucketMetadata> getBucketMetadata(BSONObj measurement) const;

    void _testBuildBatchedInsertContextWithMetaField(
        std::vector<BSONObj>& userMeasurementsBatch,
        stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>&
            metaFieldMetadataToCorrectIndexOrderMap,
        stdx::unordered_set<size_t>& expectedIndicesWithErrors) const;

    void _testBuildBatchedInsertContextOneBatchWithSameMetaFieldType(BSONType type) const;

    template <typename T>
    void _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType type = BSONType::string,
        std::vector<T> metaValues = {_metaValue, _metaValue2, _metaValue3}) const;

    void _testBuildBatchedInsertContextWithoutMetaField(
        const NamespaceString& ns,
        const std::vector<BSONObj>& userMeasurementsBatch,
        const std::vector<size_t>& correctIndexOrder,
        stdx::unordered_set<size_t>& expectedIndicesWithErrors) const;

    void _testBuildBatchedInsertContextWithoutMetaFieldInCollWithMetaField(
        const NamespaceString& ns,
        const std::vector<BSONObj>& userMeasurementsBatch,
        const std::vector<size_t>& correctIndexOrder,
        stdx::unordered_set<size_t>& expectedIndicesWithErrors) const;

    void _testBuildBatchedInsertContextWithoutMetaFieldInCollWithoutMetaField(
        const NamespaceString& ns,
        const std::vector<BSONObj>& userMeasurementsBatch,
        const std::vector<size_t>& correctIndexOrder,
        stdx::unordered_set<size_t>& expectedIndicesWithErrors) const;

    void _testStageInsertBatch(const NamespaceString& ns,
                               const UUID& collectionUUID,
                               const std::vector<BSONObj>& batchOfMeasurements,
                               const std::vector<size_t>& numWriteBatches) const;

    void _testStageInsertBatchWithMetaField(const NamespaceString& ns,
                                            const UUID& collectionUUID,
                                            const std::vector<BSONObj>& batchOfMeasurements,
                                            const std::vector<size_t>& numWriteBatches) const;

    void _testStageInsertBatchInCollWithoutMetaField(
        const NamespaceString& ns,
        const UUID& collectionUUID,
        const std::vector<BSONObj>& batchOfMeasurements,
        const std::vector<size_t>& numWriteBatches) const;

    void _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType type, std::vector<BSONObj> metaValues) const;

    void _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        const NamespaceString& ns,
        const UUID& collectionUUID,
        const std::vector<BSONObj>& batchOfMeasurements,
        const std::vector<size_t>& numWriteBatches) const;

    void _testStageInsertBatchIntoEligibleBucket(
        const NamespaceString& ns,
        const UUID& collectionUUID,
        const std::vector<BSONObj>& batchOfMeasurements,
        const std::vector<size_t>& curBatchedInsertContextsIndex,
        const std::vector<size_t>& numMeasurementsInWriteBatch,
        size_t numBatchedInsertContexts,
        boost::optional<absl::InlinedVector<Bucket*, 8>> buckets = boost::none) const;

    void _testStageInsertBatchIntoEligibleBucketWithMetaField(
        const NamespaceString& ns,
        const UUID& collectionUUID,
        const std::vector<BSONObj>& batchOfMeasurements,
        const std::vector<size_t>& curBatchedInsertContextsIndex,
        const std::vector<size_t>& numMeasurementsInWriteBatch,
        size_t numBatchedInsertContexts,
        boost::optional<absl::InlinedVector<Bucket*, 8>> buckets = boost::none) const;

    void _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        const NamespaceString& ns,
        const UUID& collectionUUID,
        const std::vector<BSONObj>& batchOfMeasurements,
        const std::vector<size_t>& curBatchedInsertContextsIndex,
        const std::vector<size_t>& numMeasurementsInWriteBatch,
        size_t numBatchedInsertContexts,
        boost::optional<absl::InlinedVector<Bucket*, 8>> buckets = boost::none) const;

    void _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        const NamespaceString& ns,
        const UUID& collectionUUID,
        const std::vector<BSONObj>& batchOfMeasurements,
        const std::vector<size_t>& curBatchedInsertContextsIndex,
        const std::vector<size_t>& numMeasurementsInWriteBatch,
        size_t numBatchedInsertContexts,
        boost::optional<absl::InlinedVector<Bucket*, 8>> buckets = boost::none) const;

    void _testCreateOrderedPotentialBucketsVector(
        PotentialBucketOptions& potentialBucketOptions) const;

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> _getMeasurementRolloverReasonVec(
        const std::vector<std::vector<BSONObj>>& measurements, const RolloverReason& reason) const;

    // We generate these measurements without a rollover reason to guarantee that the measurements
    // we create will fit into one bucket, but we can mark the bucket generated with a rollover
    // reason.
    const std::vector<BSONObj> measurement1Vec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .numMeasurements = 1});
    const std::vector<BSONObj> measurement2Vec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .numMeasurements = 2});
    const std::vector<BSONObj> measurement3Vec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .numMeasurements = 3});
    const std::vector<BSONObj> measurement4Vec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .numMeasurements = 4});
    const std::vector<BSONObj> measurement5Vec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .numMeasurements = 5});
    const std::vector<BSONObj> measurementTimeseriesBucketMaxCountMinus1Vec =
        _generateMeasurementsWithRolloverReason(
            {.reason = RolloverReason::kNone,
             .numMeasurements = static_cast<size_t>(gTimeseriesBucketMaxCount - 1)});
    const std::vector<BSONObj> measurementTimeseriesBucketMaxCountVec =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kNone});

    const std::vector<std::vector<BSONObj>> unsorted1{measurement1Vec,
                                                      measurement2Vec,
                                                      measurement3Vec,
                                                      measurementTimeseriesBucketMaxCountVec,
                                                      measurement5Vec};
    const std::vector<std::vector<BSONObj>> unsorted2{
        measurementTimeseriesBucketMaxCountVec,
        measurement4Vec,
        measurement2Vec,
        measurement3Vec,
    };
    const std::vector<std::vector<BSONObj>> unsorted3{measurement1Vec,
                                                      measurement2Vec,
                                                      measurement1Vec,
                                                      measurement4Vec,
                                                      measurement3Vec,
                                                      measurement4Vec};
    const std::vector<std::vector<BSONObj>> unsorted4{measurementTimeseriesBucketMaxCountVec,
                                                      measurementTimeseriesBucketMaxCountVec,
                                                      measurementTimeseriesBucketMaxCountVec,
                                                      measurementTimeseriesBucketMaxCountVec,
                                                      measurementTimeseriesBucketMaxCountVec,
                                                      measurement1Vec};
    const std::vector<std::vector<BSONObj>> unsortedLong1 =
        _getFlattenedVector(std::vector<std::vector<std::vector<BSONObj>>>{unsorted1, unsorted2});
    const std::vector<std::vector<BSONObj>> unsortedLong2 =
        _getFlattenedVector(std::vector<std::vector<std::vector<BSONObj>>>{unsorted2, unsorted3});
    const std::vector<std::vector<BSONObj>> unsortedLong3 =
        _getFlattenedVector(std::vector<std::vector<std::vector<BSONObj>>>{unsorted3, unsorted4});
    const std::vector<std::vector<BSONObj>> sorted1{measurement1Vec,
                                                    measurement2Vec,
                                                    measurement3Vec,
                                                    measurement4Vec,
                                                    measurement5Vec,
                                                    measurementTimeseriesBucketMaxCountVec};
    const std::vector<std::vector<BSONObj>> sorted2{measurement2Vec,
                                                    measurement3Vec,
                                                    measurement3Vec,
                                                    measurement3Vec,
                                                    measurementTimeseriesBucketMaxCountVec,
                                                    measurementTimeseriesBucketMaxCountVec,
                                                    measurementTimeseriesBucketMaxCountVec};
    const std::vector<std::vector<BSONObj>> sorted3{
        measurement1Vec, measurement1Vec, measurement2Vec, measurement2Vec, measurement4Vec};
    const std::vector<std::vector<std::vector<BSONObj>>> allMeasurementVecs =
        std::vector<std::vector<std::vector<BSONObj>>>{unsorted1,
                                                       unsorted2,
                                                       unsorted3,
                                                       unsorted4,
                                                       unsortedLong1,
                                                       unsortedLong2,
                                                       unsortedLong3,
                                                       sorted1,
                                                       sorted2,
                                                       sorted3};
};


BucketCatalogTest::RunBackgroundTaskAndWaitForFailpoint::RunBackgroundTaskAndWaitForFailpoint(
    const std::string& failpointName, std::function<void()>&& fn) {
    auto fp = globalFailPointRegistry().find(failpointName);
    auto timesEntered = fp->setMode(FailPoint::alwaysOn, 0);

    // Start background job.
    _taskThread = stdx::thread(std::move(fn));

    // Once we hit the failpoint once, turn it off.
    fp->waitForTimesEntered(timesEntered + 1);
    fp->setMode(FailPoint::off, 0);
}

BucketCatalogTest::RunBackgroundTaskAndWaitForFailpoint::~RunBackgroundTaskAndWaitForFailpoint() {
    _taskThread.join();
}

std::pair<ServiceContext::UniqueClient, ServiceContext::UniqueOperationContext>
BucketCatalogTest::_makeOperationContext() {
    auto client = getServiceContext()->getService()->makeClient("BucketCatalogTest");
    auto opCtx = client->makeOperationContext();
    return {std::move(client), std::move(opCtx)};
}

MetaSortedBucket& BucketCatalogTest::_allocateMetaSortedBucket(BatchedInsertContext& ctx,
                                                               Date_t time) {
    return internal::allocateBucket(internal::MetaSortedTag{},
                                    *_bucketCatalog,
                                    *_bucketCatalog->stripes[ctx.stripeNumber],
                                    WithLock::withoutLock(),
                                    ctx.key,
                                    ctx.options,
                                    time,
                                    _getCollator(_ns1),
                                    ctx.stats);
}

std::shared_ptr<MetaSortedWriteBatch> BucketCatalogTest::_stageMetaSortedBatch(
    const std::vector<Date_t>& times, MetaSortedBucket*& bucket) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<BSONObj> measurements;
    for (auto time : times) {
        measurements.push_back(BSON(_timeField << time << _metaField << _metaValue << "v" << 1));
    }
    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                               _uuid1,
                                               tsOptions,
                                               measurements,
                                               /*startIndex=*/0,
                                               measurements.size(),
                                               /*indices=*/{},
                                               errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(contexts.size(), 1U);
    auto& context = contexts[0];

    auto& stripe = *_bucketCatalog->stripes[context.stripeNumber];
    std::lock_guard stripeLock{stripe.mutex};
    bucket = &_getEligibleMetaSortedBucket(context, times[0]);
    size_t curPosition = 0;
    auto batch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                              _opCtx->getOpID(),
                                                              _getCollator(_ns1),
                                                              context,
                                                              stripeLock,
                                                              _storageCacheSizeBytes,
                                                              *bucket,
                                                              curPosition);
    ASSERT_TRUE(batch);
    ASSERT_EQ(curPosition, measurements.size());
    return batch;
}

void BucketCatalogTest::_stageMetaSortedWrites(BatchedInsertContext& ctx,
                                               TimeseriesWriteBatches& writeBatches) {
    stageMetaSortedWritesToBucketCatalog(_opCtx,
                                         *_bucketCatalog,
                                         /*bucketsColl=*/nullptr,
                                         _opCtx->getOpID(),
                                         _getCollator(_ns1),
                                         _storageCacheSizeBytes,
                                         _compressBucketFuncUnused,
                                         AllowQueryBasedReopening::kAllow,
                                         ctx,
                                         writeBatches);
}

MetaSortedBucket& BucketCatalogTest::_getEligibleMetaSortedBucket(BatchedInsertContext& ctx,
                                                                  Date_t time) {
    return _getEligibleMetaSortedBucket(ctx, ctx.key, time);
}

MetaSortedBucket& BucketCatalogTest::_getEligibleMetaSortedBucket(BatchedInsertContext& ctx,
                                                                  const BucketKey& key,
                                                                  Date_t time) {
    bool bucketOpenedDueToMetadata = true;
    return getEligibleMetaSortedBucket(*_bucketCatalog,
                                       *_bucketCatalog->stripes[ctx.stripeNumber],
                                       WithLock::withoutLock(),
                                       key,
                                       time,
                                       ctx.options,
                                       _getCollator(_ns1),
                                       ctx.stats,
                                       bucketOpenedDueToMetadata);
}

void BucketCatalogTest::_commit(const NamespaceString& ns,
                                const std::shared_ptr<WriteBatch>& batch,
                                uint16_t numPreviouslyCommittedMeasurements,
                                size_t expectedBatchSize) {
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(ns)));
    EXPECT_EQ(batch->measurements.size(), expectedBatchSize) << batch->toBSON();
    EXPECT_EQ(batch->numPreviouslyCommittedMeasurements, numPreviouslyCommittedMeasurements)
        << batch->toBSON();
    finish(*_bucketCatalog, batch);
}

BatchedInsertContext _buildSingleInsertContext(BucketCatalog& bucketCatalog,
                                               const UUID& uuid,
                                               const TimeseriesOptions& options,
                                               const std::vector<BSONObj>& measurements) {
    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = buildBatchedInsertContexts(bucketCatalog,
                                                            uuid,
                                                            options,
                                                            measurements,
                                                            /*startIndex=*/0,
                                                            /*numDocsToStage=*/measurements.size(),
                                                            /*indices=*/{},
                                                            errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(1, batchedInsertContexts.size());
    return std::move(batchedInsertContexts[0]);
}

std::shared_ptr<bucket_catalog::WriteBatch> BucketCatalogTest::_insertOneWithoutReopening(
    OperationContext* opCtx,
    BucketCatalog& catalog,
    const mongo::NamespaceString& nss,
    const UUID& uuid,
    const mongo::BSONObj& doc) {
    auto timeseriesOptions = _getTimeseriesOptions(nss);
    auto batchedInsertCtx = _buildSingleInsertContext(catalog, uuid, timeseriesOptions, {doc});
    auto measurementTimestamp = std::get<Date_t>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    auto& stripe = *catalog.stripes[batchedInsertCtx.stripeNumber];
    auto bucketKey = batchedInsertCtx.key;
    auto options = batchedInsertCtx.options;
    auto& stats = batchedInsertCtx.stats;
    auto collator = _getCollator(nss);
    for (int retries = 0; retries < 2; ++retries) {
        Bucket& bucket = [&]() -> Bucket& {
            auto allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
            auto bucketOpenedDueToMetadata = true;
            if (auto eligibleBucket = findOpenBucketForMeasurement(catalog,
                                                                   stripe,
                                                                   WithLock::withoutLock(),
                                                                   doc,
                                                                   bucketKey,
                                                                   measurementTimestamp,
                                                                   options,
                                                                   collator,
                                                                   _storageCacheSizeBytes,
                                                                   allowQueryBasedReopening,
                                                                   stats,
                                                                   bucketOpenedDueToMetadata)) {
                return *eligibleBucket;
            }

            // Roll over buckets to preemptively update the stats.
            findAndRolloverOpenBuckets(catalog,
                                       stripe,
                                       WithLock::withoutLock(),
                                       bucketKey,
                                       measurementTimestamp,
                                       Seconds(*options.getBucketMaxSpanSeconds()),
                                       allowQueryBasedReopening,
                                       bucketOpenedDueToMetadata);

            return internal::allocateBucket(catalog,
                                            stripe,
                                            WithLock::withoutLock(),
                                            bucketKey,
                                            options,
                                            measurementTimestamp,
                                            collator,
                                            stats);
        }();

        auto opId = opCtx->getOpID();
        size_t currentPosition = 0;
        auto writeBatch =
            bucket_catalog::internal::stageInsertBatchIntoEligibleBucket(catalog,
                                                                         opId,
                                                                         collator,
                                                                         batchedInsertCtx,
                                                                         WithLock::withoutLock(),
                                                                         _storageCacheSizeBytes,
                                                                         bucket,
                                                                         currentPosition);
        if (writeBatch) {
            ASSERT_EQ(currentPosition, 1);
            return writeBatch;
        }
    }
    // The second insert attempt must always succeed as it'll be on a fresh bucket. If that fails as
    // well, we'd loop forever.
    GTEST_FAIL();
    return nullptr;
}

void BucketCatalogTest::_testMeasurementSchema(
    const std::initializer_list<std::initializer_list<BSONObj>>& groups) {
    // Make sure we start and end with a clean slate.
    clear(*_bucketCatalog, _uuid1);
    ScopeGuard guard([this]() { clear(*_bucketCatalog, _uuid1); });

    bool firstGroup = true;
    for (const auto& group : groups) {
        bool firstMember = true;
        for (const auto& doc : group) {
            BSONObjBuilder timestampedDoc;
            timestampedDoc.append(_timeField, Date_t::now());
            timestampedDoc.appendElements(doc);

            auto pre = _getExecutionStat(_uuid1, kNumSchemaChanges);
            auto batch = _insertOneWithoutReopening(
                _opCtx, *_bucketCatalog, _ns1, _uuid1, timestampedDoc.obj());
            ASSERT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));
            finish(*_bucketCatalog, batch);
            auto post = _getExecutionStat(_uuid1, kNumSchemaChanges);

            if (firstMember) {
                if (firstGroup) {
                    // We don't expect to close a bucket if we are on the first group.
                    EXPECT_EQ(pre, post) << "expected " << doc << " to be compatible";
                    firstGroup = false;
                } else {
                    // Otherwise we expect that we are in fact closing a bucket because we have
                    // an incompatible schema change.
                    EXPECT_EQ(pre + 1, post) << "expected " << doc << " to be incompatible";
                }
                firstMember = false;
            } else {
                // Should have compatible schema, no expected bucket closure.
                EXPECT_EQ(pre, post) << "expected " << doc << " to be compatible";
            }
        }
    }
}

BSONObj BucketCatalogTest::_getCompressedBucketDoc(const BSONObj& bucketDoc) {
    CompressionResult compressionResult = compressBucket(bucketDoc,
                                                         _timeField,
                                                         _ns1,
                                                         /*validateDecompression=*/true);
    return compressionResult.compressedBucket.value();
}

BSONObj BucketCatalogTest::_getMetadata(BucketCatalog& catalog, const BucketId& bucketId) {
    auto const& stripe = *catalog.stripes[internal::getStripeNumber(catalog, bucketId)];
    std::lock_guard stripeLock{stripe.mutex};

    const Bucket* bucket =
        internal::findBucket(catalog.bucketStateRegistry, stripe, stripeLock, bucketId);
    if (!bucket) {
        return {};
    }

    return bucket->key.metadata.toBSON();
}

StatusWith<tracking::unique_ptr<Bucket>> BucketCatalogTest::_testRehydrateBucket(
    const CollectionPtr& coll, const BSONObj& bucketDoc) {
    const UUID uuid = coll->uuid();
    const boost::optional<TimeseriesOptions> options = coll->getTimeseriesOptions();

    BSONElement metadata;
    auto metaFieldName = options->getMetaField();
    if (metaFieldName) {
        metadata = bucketDoc.getField(kBucketMetaFieldName);
    }
    auto key = BucketKey{uuid,
                         BucketMetadata{getTrackingContext(_bucketCatalog->trackingContexts,
                                                           TrackingScope::kOpenBucketsByKey),
                                        metadata,
                                        metaFieldName}};
    auto stats = internal::getOrInitializeExecutionStats(*_bucketCatalog, uuid);
    auto validator = [opCtx = _opCtx, &coll](const BSONObj& bucketDoc) -> auto {
        return coll->checkValidation(opCtx, bucketDoc);
    };
    auto era = getCurrentEra(_bucketCatalog->bucketStateRegistry);

    return internal::rehydrateBucket(*_bucketCatalog,
                                     bucketDoc,
                                     key,
                                     *options,
                                     era,
                                     coll->getDefaultCollator(),
                                     validator,
                                     stats);
}

Status BucketCatalogTest::_reopenBucket(
    const CollectionPtr& coll,
    const BSONObj& bucketDoc,
    const boost::optional<unsigned long>& rehydrateEra,
    const boost::optional<unsigned long>& loadBucketIntoCatalogEra,
    const boost::optional<BucketKey>& bucketKey,
    const boost::optional<internal::BucketDocumentValidator>& documentValidator) {
    const NamespaceString ns = coll->ns().isTimeseriesBucketsCollection()
        ? coll->ns().getTimeseriesViewNamespace()
        : coll->ns();
    const UUID uuid = coll->uuid();
    const boost::optional<TimeseriesOptions> options = coll->getTimeseriesOptions();
    invariant(options,
              str::stream() << "Attempting to reopen a bucket for a non-timeseries collection: "
                            << ns.toStringForErrorMsg());

    BSONElement metadata;
    auto metaFieldName = options->getMetaField();
    if (metaFieldName) {
        metadata = bucketDoc.getField(kBucketMetaFieldName);
    }
    auto key = bucketKey.value_or(
        BucketKey{uuid,
                  BucketMetadata{getTrackingContext(_bucketCatalog->trackingContexts,
                                                    TrackingScope::kOpenBucketsByKey),
                                 metadata,
                                 metaFieldName}});
    auto stats = internal::getOrInitializeExecutionStats(*_bucketCatalog, uuid);
    auto stripeNumber = internal::getStripeNumber(*_bucketCatalog, key);
    // Validate the bucket document against the schema.
    auto validator =
        documentValidator.value_or([opCtx = _opCtx, &coll](const BSONObj& bucketDoc) -> auto {
            return coll->checkValidation(opCtx, bucketDoc);
        });
    auto era = rehydrateEra.value_or(getCurrentEra(_bucketCatalog->bucketStateRegistry));

    auto res = internal::rehydrateBucket(*_bucketCatalog,
                                         bucketDoc,
                                         key,
                                         *options,
                                         era,
                                         coll->getDefaultCollator(),
                                         validator,
                                         stats);
    if (!res.isOK()) {
        return res.getStatus();
    }
    auto bucket = std::move(res.getValue());

    // Register the reopened bucket with the catalog.
    auto& stripe = *_bucketCatalog->stripes[stripeNumber];
    std::lock_guard stripeLock{stripe.mutex};

    era = loadBucketIntoCatalogEra.value_or(getCurrentEra(_bucketCatalog->bucketStateRegistry));
    return internal::loadBucketIntoCatalog(
               *_bucketCatalog, stripe, stripeLock, stats, key, std::move(bucket), era)
        .getStatus();
}

RolloverReason BucketCatalogTest::_rolloverReason(const std::shared_ptr<WriteBatch>& batch) {
    auto& stripe =
        _bucketCatalog->stripes[internal::getStripeNumber(*_bucketCatalog, batch->bucketId)];
    auto& [key, bucket] = *stripe->openBucketsById.find(batch->bucketId);
    return bucket->rolloverReason;
}

void BucketCatalogTest::_testBucketMetadataFieldOrdering(const BSONObj& inputMetadata,
                                                         const BSONObj& expectedMetadata) {
    auto swBucketKeyAndTime = extractBucketingParameters(
        getTrackingContext(_bucketCatalog->trackingContexts, TrackingScope::kOpenBucketsByKey),
        UUID::gen(),
        _getTimeseriesOptions(_ns1),
        BSON(_timeField << Date_t::now() << _metaField << inputMetadata));
    ASSERT_OK(swBucketKeyAndTime);

    auto metadata = swBucketKeyAndTime.getValue().first.metadata.toBSON();
    EXPECT_EQ(metadata.woCompare(BSON(_metaField << expectedMetadata)), 0);
}

boost::optional<bucket_catalog::BucketMetadata> BucketCatalogTest::getBucketMetadata(
    BSONObj measurement) const {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    auto metaValue = measurement.getField(_metaField);
    if (metaValue.eoo())
        return boost::none;
    return bucket_catalog::BucketMetadata{
        getTrackingContext(_bucketCatalog->trackingContexts,
                           bucket_catalog::TrackingScope::kMeasurementBatching),
        metaValue,
        tsOptions.getMetaField().get()};
}

// expectedIndicesWithErrors should have unique index values.
void BucketCatalogTest::_testBuildBatchedInsertContextWithMetaField(
    std::vector<BSONObj>& userMeasurementsBatch,
    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>&
        metaFieldMetadataToCorrectIndexOrderMap,
    stdx::unordered_set<size_t>& expectedIndicesWithErrors) const {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), LockMode::MODE_IX);
    tracking::Context trackingContext;
    timeseries::bucket_catalog::ExecutionStatsController stats;
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto tsOptions = _getTimeseriesOptions(_ns1);

    auto batchedInsertContextVector = bucket_catalog::buildBatchedInsertContextsWithMetaField(
        *_bucketCatalog,
        autoColl->uuid(),
        tsOptions,
        userMeasurementsBatch,
        /*startIndex=*/0,
        /*numDocsToStage=*/userMeasurementsBatch.size(),
        /*indices=*/{},
        stats,
        trackingContext,
        errorsAndIndices);

    EXPECT_EQ(batchedInsertContextVector.size(), metaFieldMetadataToCorrectIndexOrderMap.size());

    // Check that all of the tuples in each BatchedInsertContext have the correct order and
    // measurement.
    for (size_t i = 0; i < batchedInsertContextVector.size(); i++) {
        auto insertBatchContext = batchedInsertContextVector[i];
        EXPECT_EQ(insertBatchContext.key.metadata.getMetaField().get(), _metaField);
        auto metaFieldMetadata = insertBatchContext.key.metadata;
        ASSERT_EQ(insertBatchContext.measurementsTimesAndIndices.size(),
                  metaFieldMetadataToCorrectIndexOrderMap[metaFieldMetadata].size());

        for (size_t j = 0; j < insertBatchContext.measurementsTimesAndIndices.size(); j++) {
            auto tuple = insertBatchContext.measurementsTimesAndIndices[j];
            auto measurement = std::get<BSONObj>(tuple);
            bucket_catalog::BucketMetadata metadata = bucket_catalog::BucketMetadata{
                trackingContext, measurement[_metaField], tsOptions.getMetaField().get()};
            ASSERT(metadata == metaFieldMetadata);
            auto index = std::get<size_t>(tuple);
            EXPECT_EQ(index, metaFieldMetadataToCorrectIndexOrderMap[metaFieldMetadata][j]);
            EXPECT_EQ(userMeasurementsBatch[index].woCompare(measurement), 0);
        }
    }

    EXPECT_EQ(errorsAndIndices.size(), expectedIndicesWithErrors.size());

    // If we expected to see errors, check that the Statuses have the correct error code and
    // that there is a one-to-one mapping between indices that we expected to see errors for and
    // the indices that we did see errors for.
    for (size_t i = 0; i < errorsAndIndices.size(); i++) {
        auto writeStageErrorAndIndex = errorsAndIndices[i];
        EXPECT_EQ(writeStageErrorAndIndex.error.code(), ErrorCodes::BadValue);
        auto index = writeStageErrorAndIndex.index;
        ASSERT(expectedIndicesWithErrors.contains(index));
    }
};

void BucketCatalogTest::_testBuildBatchedInsertContextOneBatchWithSameMetaFieldType(
    BSONType type) const {
    std::vector<BSONObj> userMeasurementsBatch{
        _generateMeasurement(type, Date_t::fromMillisSinceEpoch(200)).obj(),
        _generateMeasurement(type, Date_t::fromMillisSinceEpoch(100)).obj(),
        _generateMeasurement(type, Date_t::fromMillisSinceEpoch(101)).obj(),
        _generateMeasurement(type, Date_t::fromMillisSinceEpoch(202)).obj(),
        _generateMeasurement(type, Date_t::fromMillisSinceEpoch(201)).obj(),
    };

    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>
        metaFieldMetadataToCorrectIndexOrderMap;
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[0])),
        std::initializer_list<size_t>{1, 2, 0, 4, 3});
    stdx::unordered_set<size_t> expectedIndicesWithErrors;
    _testBuildBatchedInsertContextWithMetaField(
        userMeasurementsBatch, metaFieldMetadataToCorrectIndexOrderMap, expectedIndicesWithErrors);
}

template <typename T>
void BucketCatalogTest::_testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
    BSONType type, std::vector<T> metaValues) const {
    BSONObj meta0 = BSON(_metaField << metaValues[0]);
    BSONObj meta1 = BSON(_metaField << metaValues[1]);
    BSONObj meta2 = BSON(_metaField << metaValues[2]);
    std::vector<BSONObj> userMeasurementsBatch{
        _generateMeasurement(meta1, Date_t::fromMillisSinceEpoch(101)).obj(),
        _generateMeasurement(meta2, Date_t::fromMillisSinceEpoch(104)).obj(),
        _generateMeasurement(meta0, Date_t::fromMillisSinceEpoch(105)).obj(),
        _generateMeasurement(meta0, Date_t::fromMillisSinceEpoch(107)).obj(),
        _generateMeasurement(meta1, Date_t::fromMillisSinceEpoch(103)).obj(),
        _generateMeasurement(meta2, Date_t::fromMillisSinceEpoch(102)).obj(),
        _generateMeasurement(meta0, Date_t::fromMillisSinceEpoch(106)).obj(),
    };
    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>
        metaFieldMetadataToCorrectIndexOrderMap;
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[2])), /* for _metaValues[0] */
        std::initializer_list<size_t>{2, 6, 3});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[0])), /* for _metaValue[1] */
        std::initializer_list<size_t>{0, 4});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[1])), /* for _metaValue[2] */
        std::initializer_list<size_t>{5, 1});
    stdx::unordered_set<size_t> expectedIndicesWithErrors;
    _testBuildBatchedInsertContextWithMetaField(
        userMeasurementsBatch, metaFieldMetadataToCorrectIndexOrderMap, expectedIndicesWithErrors);
}

// expectedIndicesWithErrors should have unique index values.
void BucketCatalogTest::_testBuildBatchedInsertContextWithoutMetaField(
    const NamespaceString& ns,
    const std::vector<BSONObj>& userMeasurementsBatch,
    const std::vector<size_t>& correctIndexOrder,
    stdx::unordered_set<size_t>& expectedIndicesWithErrors) const {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(ns), MODE_IS);
    const auto& bucketsColl = *autoColl;
    tracking::Context trackingContext;
    timeseries::bucket_catalog::ExecutionStatsController stats;
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    auto batchedInsertContextVector =
        buildBatchedInsertContextsNoMetaField(*_bucketCatalog,
                                              bucketsColl->uuid(),
                                              bucketsColl->getTimeseriesOptions().get(),
                                              userMeasurementsBatch,
                                              /*startIndex=*/0,
                                              /*numDocs=*/userMeasurementsBatch.size(),
                                              /*indices=*/{},
                                              stats,
                                              trackingContext,
                                              errorsAndIndices);

    // Since we are inserting measurements with metadata values, all of the measurements should
    // fit into one batch. The only exception here will be when all of the measurements are
    // malformed, in which case we should have an empty vector.
    if (expectedIndicesWithErrors.size() == userMeasurementsBatch.size()) {
        EXPECT_EQ(batchedInsertContextVector.size(), 0);
    } else {
        ASSERT_EQ(batchedInsertContextVector.size(), 1);
        auto batchedInsertContext = batchedInsertContextVector.front();
        EXPECT_EQ(batchedInsertContext.key.metadata.getMetaField(), boost::none);

        // Check that all of the tuples in the BatchedInsertContext have the correct order and
        // measurement.
        for (size_t i = 0; i < batchedInsertContext.measurementsTimesAndIndices.size(); i++) {
            auto tuple = batchedInsertContext.measurementsTimesAndIndices[i];
            EXPECT_EQ(correctIndexOrder[i], std::get<size_t>(tuple));
            EXPECT_EQ(
                userMeasurementsBatch[correctIndexOrder[i]].woCompare(std::get<BSONObj>(tuple)), 0);
        }
    }

    EXPECT_EQ(errorsAndIndices.size(), expectedIndicesWithErrors.size());

    // If we expected to see errors, check that the Statuses have the correct error code and
    // that there is a one-to-one mapping between indices that we expected to see errors for and
    // the indices that we did see errors for.
    for (size_t i = 0; i < errorsAndIndices.size(); i++) {
        auto writeStageErrorAndIndex = errorsAndIndices[i];
        EXPECT_EQ(writeStageErrorAndIndex.error.code(), ErrorCodes::BadValue);
        auto index = writeStageErrorAndIndex.index;
        ASSERT(expectedIndicesWithErrors.contains(index));
    }
}

void BucketCatalogTest::_testBuildBatchedInsertContextWithoutMetaFieldInCollWithMetaField(
    const NamespaceString& ns,
    const std::vector<BSONObj>& userMeasurementsBatch,
    const std::vector<size_t>& correctIndexOrder,
    stdx::unordered_set<size_t>& expectedIndicesWithErrors) const {
    _assertNoMetaFieldsInCollWithMetaField(ns, userMeasurementsBatch);
    _testBuildBatchedInsertContextWithoutMetaField(
        ns, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);
}

void BucketCatalogTest::_testBuildBatchedInsertContextWithoutMetaFieldInCollWithoutMetaField(
    const NamespaceString& ns,
    const std::vector<BSONObj>& userMeasurementsBatch,
    const std::vector<size_t>& correctIndexOrder,
    stdx::unordered_set<size_t>& expectedIndicesWithErrors) const {
    _assertCollWithoutMetaField(ns);
    _testBuildBatchedInsertContextWithoutMetaField(
        ns, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);
}

// _testBuildBatchedInsertContextWithMalformedMeasurements will accept a BSONType and an optional
// std::vector<T> with only two elements that should store the values of meta values if we have a
// non-constant BSONType.
// We assert if the BSONType is non-constant and we don't have a metaValues vector.
// We assert if metaValues.size() != 2.
void BucketCatalogTest::_testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
    const BSONType type, const std::vector<BSONObj> metaValues) const {
    auto isConstantBSONType =
        (std::find(_constantBSONTypes.begin(), _constantBSONTypes.end(), type) !=
         _constantBSONTypes.end());
    // We case on how we generate based on if we have the metaValues vector or not.
    // We assert if there is no metaValues vector and a non-constant BSONType.
    ASSERT(isConstantBSONType || metaValues.size() == 2);
    auto measurement1 = (isConstantBSONType)
        ? _generateMeasurement(type, Date_t::fromMillisSinceEpoch(105)).obj()
        : _generateMeasurement(metaValues[0], Date_t::fromMillisSinceEpoch(105)).obj();
    auto measurement2 = (isConstantBSONType)
        ? _generateMeasurement(type, boost::none).obj()
        : _generateMeasurement(metaValues[0], boost::none).obj();
    auto measurement3 = (isConstantBSONType)
        ? _generateMeasurement(type, boost::none).obj()
        : _generateMeasurement(metaValues[0], boost::none).obj();
    auto measurement4 = (isConstantBSONType)
        ? _generateMeasurement(type, Date_t::fromMillisSinceEpoch(103)).obj()
        : _generateMeasurement(metaValues[1], Date_t::fromMillisSinceEpoch(103)).obj();
    auto measurement5 = (isConstantBSONType)
        ? _generateMeasurement(type, Date_t::fromMillisSinceEpoch(101)).obj()
        : _generateMeasurement(metaValues[0], Date_t::fromMillisSinceEpoch(101)).obj();
    std::vector<BSONObj> userMeasurementsBatch{
        measurement1, measurement2, measurement3, measurement4, measurement5};
    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>
        metaFieldMetadataToCorrectIndexOrderMap;
    if (isConstantBSONType) {
        metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
            *(getBucketMetadata(userMeasurementsBatch[0])), std::initializer_list<size_t>{4, 3, 0});
    } else {
        metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
            *(getBucketMetadata(userMeasurementsBatch[0])), std::initializer_list<size_t>{4, 0});
        metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
            *(getBucketMetadata(userMeasurementsBatch[3])), std::initializer_list<size_t>{3});
    }
    stdx::unordered_set<size_t> expectedIndicesWithErrors{1, 2};
    _testBuildBatchedInsertContextWithMetaField(
        userMeasurementsBatch, metaFieldMetadataToCorrectIndexOrderMap, expectedIndicesWithErrors);
}

// numWriteBatches is the size of the writeBatches that should be generated from the
// batchedInsertContext at the same index.
// numWriteBatches.size() == batchedInsertContexts.size()
// sum(numWriteBatches) == the total number of buckets that should be written to from the input
// batchOfMeasurements.
// Example with RolloverReason::kSchemaChange and two distinct meta fields:
// batchOfMeasurements = [
//                         {_timeField: Date_t::now(), _metaField: "a",  "deathGrips": "isOnline"},
//                         {_timeField: Date_t::now(), _metaField: "a",  "deathGrips": "isOffline"},
//                         {_timeField: Date_t::now() + Seconds(1), _metaField: "a",  "deathGrips":
//                         100},
//                         {_timeField: Date_t::now(), _metaField: "b",  "deathGrips": "isOffline"},
//                       ]
// The batchedInsertContexts = [
//                      {bucketKey: [...], stripeNumber: 0, options: [...], stats: [...],
//                          measurementsTimesAndIndices: [
//                              {_timeField: Date_t::now(), _metaField: "a",  "deathGrips":
//                              "isOnline"},
//                              {_timeField: Date_t::now(), _metaField: "a",  "deathGrips":
//                              "isOffline"},
//                              {_timeField: Date_t::now() + Seconds(1), _metaField: "a",
//                              "deathGrips": 100},
//                          ]},
//                       {bucketKey: [...], stripeNumber: 1, options: [...], stats: [...],
//                          measurementsTimesAndIndices: [
//                              {_timeField: Date_t::now(), _metaField: "b",  "deathGrips":
//                              "isOffline"},
//                          ]},
//                     ]
// Note: we simplified the measurementsTimesAndIndices vector to consist of measurement's BSONObj
// and not measurement's BatchedInsertTuple.
//
// numWriteBatches = [2, 1]
//
// We are accessing {_metaField: "a"}/batchedInsertContexts[0] and write the first two elements into
// one bucket.
// We detect a schema change with the "deathGrips" field for the last measurement in
// batchedInsertContexts[0].measurementsTimesAndIndices and write this measurement to a second
// bucket.
// This means for {_metaField: "a"}/batchedInsertContexts[0], we have two distinct write
// batches (numWriteBatches[0]).
//
// We then write one measurement to a third bucket because we have a distinct {_metaField:
// "b"} in batchedInsertContexts[1] (that doesn't hash to the same stripe).
// This means for {_metaField: "b"}/batchedInsertContexts[1], we have one distinct write batch
// (numWriteBatches[1]).

// If we are attempting to trigger kCachePressure, we must call this function with
// _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes. Otherwise, _storageCacheSizeBytes
// = kDefaultStorageCacheSizeBytes.
void BucketCatalogTest::_testStageInsertBatch(const NamespaceString& ns,
                                              const UUID& collectionUUID,
                                              const std::vector<BSONObj>& batchOfMeasurements,
                                              const std::vector<size_t>& numWriteBatches) const {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(ns), MODE_IS);
    const auto& bucketsColl = *autoColl;
    auto timeseriesOptions = _getTimeseriesOptions(ns);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    auto batchedInsertContexts =
        bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                   collectionUUID,
                                                   timeseriesOptions,
                                                   batchOfMeasurements,
                                                   /*startIndex=*/0,
                                                   /*numDocsToStage=*/batchOfMeasurements.size(),
                                                   /*indices=*/{},
                                                   errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    ASSERT_EQ(batchedInsertContexts.size(), numWriteBatches.size());
    size_t numMeasurements = 0;
    for (size_t i = 0; i < batchedInsertContexts.size(); i++) {
        numMeasurements += batchedInsertContexts[i].measurementsTimesAndIndices.size();
    }
    EXPECT_EQ(numMeasurements, batchOfMeasurements.size());

    for (size_t i = 0; i < batchedInsertContexts.size(); i++) {
        bucket_catalog::TimeseriesWriteBatches writeBatches;
        bucket_catalog::stageInsertBatch(_opCtx,
                                         *_bucketCatalog,
                                         bucketsColl.get(),
                                         _opCtx->getOpID(),
                                         _stringDataComparatorUnused,
                                         _storageCacheSizeBytes,
                                         _compressBucketFuncUnused,
                                         AllowQueryBasedReopening::kAllow,
                                         batchedInsertContexts[i],
                                         writeBatches);
        EXPECT_EQ(writeBatches.size(), numWriteBatches[i]);
    }
}

void BucketCatalogTest::_testStageInsertBatchWithMetaField(
    const NamespaceString& ns,
    const UUID& collectionUUID,
    const std::vector<BSONObj>& batchOfMeasurements,
    const std::vector<size_t>& numWriteBatches) const {
    _assertCollWithMetaField(ns, batchOfMeasurements);
    _testStageInsertBatch(ns, collectionUUID, batchOfMeasurements, numWriteBatches);
}

void BucketCatalogTest::_testStageInsertBatchInCollWithoutMetaField(
    const NamespaceString& ns,
    const UUID& collectionUUID,
    const std::vector<BSONObj>& batchOfMeasurements,
    const std::vector<size_t>& numWriteBatches) const {
    _assertCollWithoutMetaField(ns);
    _testStageInsertBatch(ns, collectionUUID, batchOfMeasurements, numWriteBatches);
}

void BucketCatalogTest::_testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
    const NamespaceString& ns,
    const UUID& collectionUUID,
    const std::vector<BSONObj>& batchOfMeasurements,
    const std::vector<size_t>& numWriteBatches) const {
    _assertNoMetaFieldsInCollWithMetaField(ns, batchOfMeasurements);
    _testStageInsertBatch(ns, collectionUUID, batchOfMeasurements, numWriteBatches);
}

// curBatchedInsertContextsIndex is the index in batchedInsertContexts that the current write
// batch should be accessing.
// numMeasurementsInWriteBatch is the number of measurements that should be in the current write
// batch returned by stageInsertBatch.
// The curBatchedInsertContextsIndex.size() == numMeasurementsInWriteBatch.size() == the total
// number of buckets that should be written to from the input batchOfMeasurements.
// We require curBatchedInsertContextsIndex.size() == numMeasurementsInWriteBatch.size() > 0, and
// will assert otherwise.
// Example with RolloverReason::kSchemaChange and two distinct meta fields:
// batchOfMeasurements = [
//                         {_timeField: Date_t::now(), _metaField: "a",  "deathGrips": "isOnline"},
//                         {_timeField: Date_t::now(), _metaField: "a",  "deathGrips": "isOffline"},
//                         {_timeField: Date_t::now() + Second(1), _metaField: "a",  "deathGrips":
//                         100},
//                         {_timeField: Date_t::now(), _metaField: "b",  "deathGrips": "isOffline"},
//                       ]
// The batchedInsertContexts = [
//                      {bucketKey: [...], stripeNumber: 0, options: [...], stats: [...],
//                          measurementsTimesAndIndices: [
//                              {_timeField: Date_t::now(), _metaField: "a",  "deathGrips":
//                              "isOnline"},
//                              {_timeField: Date_t::now(), _metaField: "a",  "deathGrips":
//                              "isOffline"},
//                              {_timeField: Date_t::now() + Second(1), _metaField: "a",
//                              "deathGrips": 100},
//                          ]},
//                       {bucketKey: [...], stripeNumber: 1, options: [...], stats: [...],
//                          measurementsTimesAndIndices: [
//                              {_timeField: Date_t::now(), _metaField: "b",  "deathGrips":
//                              "isOffline"},
//                          ]},
//                     ]
// Note: we simplified the measurementsTimesAndIndices vector to consist of measurement's BSONObj
// and not measurement's BatchedInsertTuple.
//
// curBatchedInsertContextsIndex = [0, 0, 1]
// numMeasurementsInWriteBatch = [2, 1, 1]
//
// We are accessing the {_metaField: "a"}/batchedInsertContexts[0] and write the
// two measurements into one bucket (numMeasurementsInWriteBatch[0]).
// We detect a schema change with the "deathGrips" field for the
// last measurement in batchedInsertContexts[0].measurementsTimesAndIndices and write one
// measurement to a second bucket (numMeasurementsInWriteBatch[1]).
//
// We then write one measurement to a third bucket because we have a
// distinct {_metaField: "b"} in batchedInsertContexts[1] (that doesn't hash to the same stripe)
// with only one measurement (numMeasurementsInWriteBatch[2]).
//
// If we are attempting to trigger kCachePressure, we must call this function with
// _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes. Otherwise, _storageCacheSizeBytes
// = kDefaultStorageCacheSizeBytes.
//
// We can also test stageInsertBatchIntoEligibleBucket for an vector of input buckets.
// We require that buckets.size() == curBatchedInsertContextsIndex.size() ==
// numMeasurementsInWriteBatch.size(), and will assert otherwise.
void BucketCatalogTest::_testStageInsertBatchIntoEligibleBucket(
    const NamespaceString& ns,
    const UUID& collectionUUID,
    const std::vector<BSONObj>& measurements,
    const std::vector<size_t>& curBatchedInsertContextsIndex,
    const std::vector<size_t>& numMeasurementsInWriteBatch,
    size_t numBatchedInsertContexts,
    boost::optional<absl::InlinedVector<Bucket*, 8>> buckets) const {
    ASSERT(numMeasurementsInWriteBatch.size() > 0 && numBatchedInsertContexts > 0);
    // These size values are equivalent to the total number of buckets that should be written to
    // from the input measurements.
    ASSERT(curBatchedInsertContextsIndex.size() == numMeasurementsInWriteBatch.size());
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(ns), MODE_IS);
    const auto& bucketsColl = *autoColl;

    auto timeseriesOptions = _getTimeseriesOptions(ns);
    std::vector<timeseries::bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts =
        bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                   collectionUUID,
                                                   timeseriesOptions,
                                                   measurements,
                                                   /*startIndex=*/0,
                                                   /*numDocsToStage=*/measurements.size(),
                                                   /*indices=*/{},
                                                   errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    EXPECT_EQ(batchedInsertContexts.size(), numBatchedInsertContexts);
    size_t numMeasurements = 0;
    for (size_t i = 0; i < batchedInsertContexts.size(); i++) {
        numMeasurements += batchedInsertContexts[i].measurementsTimesAndIndices.size();
    }
    EXPECT_EQ(numMeasurements, measurements.size());

    size_t curPosition = 0;
    size_t totalMeasurementsInserted = 0;
    size_t curPositionFromNumMeasurementsInBatch = 0;
    for (size_t i = 0; i < numMeasurementsInWriteBatch.size(); i++) {
        auto& curBatch = batchedInsertContexts[curBatchedInsertContextsIndex[i]];
        auto& stripe = *_bucketCatalog->stripes[curBatch.stripeNumber];
        std::lock_guard stripeLock{stripe.mutex};

        // We are looking at a new batchedInsertContext, so we should reset curPosition
        if (i != 0 && (curBatchedInsertContextsIndex[i] != curBatchedInsertContextsIndex[i - 1])) {
            curPosition = 0;
        }
        Bucket* bucketToInsertInto = (buckets)
            ? (*buckets)[i]
            : _generateBucketWithBatch(ns, collectionUUID, curBatch, curPosition);
        if (buckets) {
            bucketToInsertInto->rolloverReason = RolloverReason::kNone;
        }
        size_t prevNumMeasurements = bucketToInsertInto->numMeasurements;
        size_t prevCurPosition = curPosition;
        auto newWriteBatch =
            internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                         _opCtx->getOpID(),
                                                         bucketsColl->getDefaultCollator(),
                                                         curBatch,
                                                         stripeLock,
                                                         _storageCacheSizeBytes,
                                                         *bucketToInsertInto,
                                                         curPosition);
        if (prevCurPosition < curPosition) {
            EXPECT_TRUE(newWriteBatch);
        } else {
            EXPECT_FALSE(newWriteBatch);
        }
        EXPECT_EQ((bucketToInsertInto->numMeasurements - prevNumMeasurements),
                  numMeasurementsInWriteBatch[i]);
        curPositionFromNumMeasurementsInBatch += numMeasurementsInWriteBatch[i];
        totalMeasurementsInserted += (curPosition - prevCurPosition);
        EXPECT_EQ(totalMeasurementsInserted, curPositionFromNumMeasurementsInBatch);

        // We need to rollover so we don't have multiple open buckets.
        // We rollover with kSchemaChange regardless of the rollover reason. This
        // will make our stats inaccurate, but shouldn't impact testing
        // stageInsertBatchIntoEligibleBucket itself.
        bucketToInsertInto->rolloverReason = RolloverReason::kSchemaChange;
        internal::rollover(*_bucketCatalog,
                           stripe,
                           stripeLock,
                           *bucketToInsertInto,
                           RolloverReason::kSchemaChange);
    }
}

void BucketCatalogTest::_testStageInsertBatchIntoEligibleBucketWithMetaField(
    const NamespaceString& ns,
    const UUID& collectionUUID,
    const std::vector<BSONObj>& measurements,
    const std::vector<size_t>& curBatchedInsertContextsIndex,
    const std::vector<size_t>& numMeasurementsInWriteBatch,
    size_t numBatchedInsertContexts,
    boost::optional<absl::InlinedVector<Bucket*, 8>> buckets) const {
    _assertCollWithMetaField(ns, measurements);
    _testStageInsertBatchIntoEligibleBucket(ns,
                                            collectionUUID,
                                            measurements,
                                            curBatchedInsertContextsIndex,
                                            numMeasurementsInWriteBatch,
                                            numBatchedInsertContexts,
                                            buckets);
}

void BucketCatalogTest::_testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
    const NamespaceString& ns,
    const UUID& collectionUUID,
    const std::vector<BSONObj>& measurements,
    const std::vector<size_t>& curBatchedInsertContextsIndex,
    const std::vector<size_t>& numMeasurementsInWriteBatch,
    size_t numBatchedInsertContexts,
    boost::optional<absl::InlinedVector<Bucket*, 8>> buckets) const {
    _assertCollWithoutMetaField(ns);
    _testStageInsertBatchIntoEligibleBucket(ns,
                                            collectionUUID,
                                            measurements,
                                            curBatchedInsertContextsIndex,
                                            numMeasurementsInWriteBatch,
                                            numBatchedInsertContexts,
                                            buckets);
}

void BucketCatalogTest::_testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
    const NamespaceString& ns,
    const UUID& collectionUUID,
    const std::vector<BSONObj>& measurements,
    const std::vector<size_t>& curBatchedInsertContextsIndex,
    const std::vector<size_t>& numMeasurementsInWriteBatch,
    size_t numBatchedInsertContexts,
    boost::optional<absl::InlinedVector<Bucket*, 8>> buckets) const {
    _assertNoMetaFieldsInCollWithMetaField(ns, measurements);
    _testStageInsertBatchIntoEligibleBucket(ns,
                                            collectionUUID,
                                            measurements,
                                            curBatchedInsertContextsIndex,
                                            numMeasurementsInWriteBatch,
                                            numBatchedInsertContexts,
                                            buckets);
}

void BucketCatalogTest::_testCreateOrderedPotentialBucketsVector(
    PotentialBucketOptions& potentialBucketOptions) const {
    auto& kSoftClosedBuckets = potentialBucketOptions.kSoftClosedBuckets;
    auto& kArchivedBuckets = potentialBucketOptions.kArchivedBuckets;
    auto& kNoneBucket = potentialBucketOptions.kNoneBucket;
    bool kNoneBucketExists = (kNoneBucket != nullptr);
    auto potentialBuckets = createOrderedPotentialBucketsVector(potentialBucketOptions);
    ASSERT_EQ(potentialBuckets.size(),
              (kSoftClosedBuckets.size() + kArchivedBuckets.size() + kNoneBucketExists));

    // Check that all the buckets are correctly ordered by their action priority:
    // kSoftClose -> kArchived -> kNone
    // and check that all buckets have numMeasurements in increasing order.
    for (size_t i = 0; i < kSoftClosedBuckets.size(); i++) {
        ASSERT(getRolloverAction(potentialBuckets[i]->rolloverReason) ==
               RolloverAction::kSoftClose);
        if (i != kSoftClosedBuckets.size() - 1) {
            ASSERT(potentialBuckets[i]->numMeasurements <=
                   potentialBuckets[i + 1]->numMeasurements);
        }
    }
    for (size_t i = kSoftClosedBuckets.size();
         i < (kSoftClosedBuckets.size() + kArchivedBuckets.size());
         i++) {
        ASSERT(getRolloverAction(potentialBuckets[i]->rolloverReason) == RolloverAction::kArchive);
        if (i != (kSoftClosedBuckets.size() + kArchivedBuckets.size()) - 1) {
            ASSERT(potentialBuckets[i]->numMeasurements <=
                   potentialBuckets[i + 1]->numMeasurements);
        }
    }
    if (kNoneBucketExists) {
        ASSERT(getRolloverAction(potentialBuckets[potentialBuckets.size() - 1]->rolloverReason) ==
               RolloverAction::kNone);
    }
}

std::vector<std::pair<std::vector<BSONObj>, RolloverReason>>
BucketCatalogTest::_getMeasurementRolloverReasonVec(
    const std::vector<std::vector<BSONObj>>& measurements, const RolloverReason& reason) const {
    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> result;
    result.reserve(measurements.size());
    std::transform(
        measurements.begin(),
        measurements.end(),
        std::back_inserter(result),
        [&reason](const std::vector<BSONObj>& element) { return std::make_pair(element, reason); });
    return result;
}

TEST_F(BucketCatalogTest, InsertIntoSameBucket) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    // A subsequent insert into the same bucket should land in the same batch.
    auto batch2 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    EXPECT_EQ(batch1, batch2) << batch1->toBSON() << batch2->toBSON();

    // The batch hasn't actually been committed yet.
    ASSERT(!isWriteBatchFinished(*batch1));

    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));

    // Still not finished.
    ASSERT(!isWriteBatchFinished(*batch1));

    // The batch should contain both documents since they belong in the same bucket and happened
    // in the same commit epoch. Nothing else has been committed in this bucket yet.
    EXPECT_EQ(batch1->measurements.size(), 2) << batch1->toBSON();
    EXPECT_EQ(batch1->numPreviouslyCommittedMeasurements, 0) << batch1->toBSON();

    // Once the commit has occurred, the waiter should be notified.
    finish(*_bucketCatalog, batch1);
    ASSERT(isWriteBatchFinished(*batch2));
    ASSERT_OK(getWriteBatchStatus(*batch2));
}

TEST_F(BucketCatalogTest, InsertIntoDifferentBuckets) {
    auto batch1 =
        _insertOneWithoutReopening(_opCtx,
                                   *_bucketCatalog,
                                   _ns1,
                                   _uuid1,
                                   BSON(_timeField << Date_t::now() << _metaField << "123"));
    auto batch2 =
        _insertOneWithoutReopening(_opCtx,
                                   *_bucketCatalog,
                                   _ns1,
                                   _uuid1,
                                   BSON(_timeField << Date_t::now() << _metaField << BSONObj()));
    auto batch3 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns2, _uuid2, BSON(_timeField << Date_t::now()));

    // Inserts should all be into three distinct buckets (and therefore batches).
    EXPECT_NE(batch1, batch2);
    EXPECT_NE(batch1, batch3);
    EXPECT_NE(batch2, batch3);

    // Check metadata in buckets.
    ASSERT_BSONOBJ_EQ(BSON(_metaField << "123"), _getMetadata(*_bucketCatalog, batch1->bucketId));
    ASSERT_BSONOBJ_EQ(BSON(_metaField << BSONObj()),
                      _getMetadata(*_bucketCatalog, batch2->bucketId));
    ASSERT(_getMetadata(*_bucketCatalog, batch3->bucketId).isEmpty());

    // Committing one bucket should only return the one document in that bucket and should not
    // affect the other bucket.
    _commit(_ns1, batch1, 0);
    _commit(_ns1, batch2, 0);
    _commit(_ns2, batch3, 0);
}

TEST_F(BucketCatalogTest, InsertThroughDifferentCatalogsIntoDifferentBuckets) {
    BucketCatalog temporaryBucketCatalog(/*numberOfStripes=*/1,
                                         getTimeseriesIdleBucketExpiryMemoryUsageThresholdBytes);
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    auto batch2 = _insertOneWithoutReopening(
        _opCtx, temporaryBucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    // Inserts should be into different buckets (and therefore batches) because they went through
    // different bucket catalogs.
    EXPECT_NE(batch1, batch2) << batch1->toBSON() << batch2->toBSON();

    // Committing one bucket should only return the one document in that bucket and should not
    // affect the other bucket.
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));
    EXPECT_EQ(batch1->measurements.size(), 1) << batch1->toBSON();
    EXPECT_EQ(batch1->numPreviouslyCommittedMeasurements, 0) << batch1->toBSON();
    finish(*_bucketCatalog, batch1);

    ASSERT_OK(prepareCommit(temporaryBucketCatalog, batch2, _getCollator(_ns2)));
    EXPECT_EQ(batch2->measurements.size(), 1) << batch2->toBSON();
    EXPECT_EQ(batch2->numPreviouslyCommittedMeasurements, 0) << batch2->toBSON();
    finish(temporaryBucketCatalog, batch2);
}

TEST_F(BucketCatalogTest, InsertIntoSameBucketArray) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts1 = bucket_catalog::buildBatchedInsertContexts(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << Date_t::now() << _metaField << BSON_ARRAY(BSON("a" << 0 << "b" << 1)))},
        /*startIndex=*/0,
        /*numDocsToStage=*/1,
        /*indices=*/{},
        errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx1 = batchedInsertContexts1[0];

    auto batchedInsertContexts2 = bucket_catalog::buildBatchedInsertContexts(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << Date_t::now() << _metaField << BSON_ARRAY(BSON("b" << 1 << "a" << 0)))},
        /*startIndex=*/0,
        /*numDocsToStage=*/1,
        /*indices=*/{},
        errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx2 = batchedInsertContexts2[0];

    // Check metadata in buckets.
    EXPECT_EQ(batchedInsertCtx1.key, batchedInsertCtx2.key);
}

TEST_F(BucketCatalogTest, InsertIntoSameBucketObjArray) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts1 = bucket_catalog::buildBatchedInsertContexts(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << Date_t::now() << _metaField
                         << BSONObj(BSON("c" << BSON_ARRAY(BSON("a" << 0 << "b" << 1)
                                                           << BSON("f" << 1 << "g" << 0)))))},
        /*startIndex=*/0,
        /*numDocsToStage=*/1,
        /*indices=*/{},
        errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx1 = batchedInsertContexts1[0];

    auto batchedInsertContexts2 = bucket_catalog::buildBatchedInsertContexts(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << Date_t::now() << _metaField
                         << BSONObj(BSON("c" << BSON_ARRAY(BSON("b" << 1 << "a" << 0)
                                                           << BSON("g" << 0 << "f" << 1)))))},
        /*startIndex=*/0,
        /*numDocsToStage=*/1,
        /*indices=*/{},
        errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx2 = batchedInsertContexts2[0];

    // Check metadata in buckets.
    EXPECT_EQ(batchedInsertCtx1.key, batchedInsertCtx2.key);
}


TEST_F(BucketCatalogTest, InsertIntoSameBucketNestedArray) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts1 = bucket_catalog::buildBatchedInsertContexts(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << Date_t::now() << _metaField
                         << BSONObj(BSON("c" << BSON_ARRAY(BSON("a" << 0 << "b" << 1)
                                                           << BSON_ARRAY("123" << "456")))))},
        /*startIndex=*/0,
        /*numDocsToStage=*/1,
        /*indices=*/{},
        errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx1 = batchedInsertContexts1[0];

    auto batchedInsertContexts2 = bucket_catalog::buildBatchedInsertContexts(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << Date_t::now() << _metaField
                         << BSONObj(BSON("c" << BSON_ARRAY(BSON("b" << 1 << "a" << 0)
                                                           << BSON_ARRAY("123" << "456")))))},
        /*startIndex=*/0,
        /*numDocsToStage=*/1,
        /*indices=*/{},
        errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx2 = batchedInsertContexts2[0];

    // Check metadata in buckets.
    EXPECT_EQ(batchedInsertCtx1.key, batchedInsertCtx2.key);
}

TEST_F(BucketCatalogTest, InsertNullAndMissingMetaFieldIntoDifferentBuckets) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts1 = bucket_catalog::buildBatchedInsertContexts(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << Date_t::now() << _metaField << BSONNULL)},
        /*startIndex=*/0,
        /*numDocsToStage=*/1,
        /*indices=*/{},
        errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx1 = batchedInsertContexts1[0];

    auto batchedInsertContexts2 =
        bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                   _uuid1,
                                                   timeseriesOptions,
                                                   {BSON(_timeField << Date_t::now())},
                                                   /*startIndex=*/0,
                                                   /*numDocsToStage=*/1,
                                                   /*indices=*/{},
                                                   errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx2 = batchedInsertContexts2[0];

    // Inserts should all be into two distinct buckets.
    EXPECT_NE(batchedInsertCtx1.key, batchedInsertCtx2.key);

    // Check metadata in buckets.
    ASSERT_BSONOBJ_EQ(BSON(_metaField << BSONNULL), batchedInsertCtx1.key.metadata.toBSON());
    ASSERT(batchedInsertCtx2.key.metadata.toBSON().isEmpty());
}


TEST_F(BucketCatalogTest, InsertBetweenPrepareAndFinish) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));
    EXPECT_EQ(batch1->measurements.size(), 1) << batch1->toBSON();
    EXPECT_EQ(batch1->numPreviouslyCommittedMeasurements, 0) << batch1->toBSON();

    // Insert before finish so there's a second batch live at the same time.
    auto batch2 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    EXPECT_NE(batch1, batch2) << batch1->toBSON() << batch2->toBSON();

    finish(*_bucketCatalog, batch1);
    ASSERT(isWriteBatchFinished(*batch1));

    // Verify the second batch still commits one doc, and that the first batch only commited one.
    _commit(_ns1, batch2, 1);
}

TEST_F(BucketCatalogTest, GetMetadataReturnsEmptyDoc) {
    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _nsNoMeta, _uuidNoMeta, BSON(_timeField << Date_t::now()));

    ASSERT_BSONOBJ_EQ(BSONObj(), _getMetadata(*_bucketCatalog, batch->bucketId));

    _commit(_nsNoMeta, batch, 0);
}

TEST_F(BucketCatalogTest, CommitReturnsNewFields) {
    // Creating a new bucket should return all fields from the initial measurement.
    auto batch = _insertOneWithoutReopening(_opCtx,
                                            *_bucketCatalog,
                                            _nsNoMeta,
                                            _uuidNoMeta,
                                            BSON(_timeField << Date_t::now() << "a" << 0));
    auto oldId = batch->bucketId;
    _commit(_nsNoMeta, batch, 0);
    EXPECT_EQ(2U, batch->newFieldNamesToBeInserted.size()) << batch->toBSON();
    ASSERT(batch->newFieldNamesToBeInserted.count(_timeField)) << batch->toBSON();
    ASSERT(batch->newFieldNamesToBeInserted.count("a")) << batch->toBSON();

    // Inserting a new measurement with the same fields should return an empty set of new fields.
    batch = _insertOneWithoutReopening(_opCtx,
                                       *_bucketCatalog,
                                       _nsNoMeta,
                                       _uuidNoMeta,
                                       BSON(_timeField << Date_t::now() << "a" << 1));
    _commit(_nsNoMeta, batch, 1);
    EXPECT_EQ(0U, batch->newFieldNamesToBeInserted.size()) << batch->toBSON();

    // Insert a new measurement with the a new field.
    batch = _insertOneWithoutReopening(_opCtx,
                                       *_bucketCatalog,
                                       _nsNoMeta,
                                       _uuidNoMeta,
                                       BSON(_timeField << Date_t::now() << "a" << 2 << "b" << 2));
    _commit(_nsNoMeta, batch, 2);
    EXPECT_EQ(1U, batch->newFieldNamesToBeInserted.size()) << batch->toBSON();
    ASSERT(batch->newFieldNamesToBeInserted.count("b")) << batch->toBSON();

    // Fill up the bucket.
    for (auto i = 3; i < gTimeseriesBucketMaxCount; ++i) {
        batch = _insertOneWithoutReopening(_opCtx,
                                           *_bucketCatalog,
                                           _nsNoMeta,
                                           _uuidNoMeta,
                                           BSON(_timeField << Date_t::now() << "a" << i));
        _commit(_nsNoMeta, batch, i);
        EXPECT_EQ(0U, batch->newFieldNamesToBeInserted.size()) << i << ":" << batch->toBSON();
    }

    // When a bucket overflows, committing to the new overflow bucket should return the fields of
    // the first measurement as new fields.
    auto batch2 = _insertOneWithoutReopening(
        _opCtx,
        *_bucketCatalog,
        _nsNoMeta,
        _uuidNoMeta,
        BSON(_timeField << Date_t::now() << "a" << gTimeseriesBucketMaxCount));
    EXPECT_NE(oldId, batch2->bucketId) << batch2->toBSON();
    _commit(_nsNoMeta, batch2, 0);
    EXPECT_EQ(2U, batch2->newFieldNamesToBeInserted.size()) << batch2->toBSON();
    ASSERT(batch2->newFieldNamesToBeInserted.count(_timeField)) << batch2->toBSON();
    ASSERT(batch2->newFieldNamesToBeInserted.count("a")) << batch2->toBSON();
}

TEST_F(BucketCatalogTest, AbortBatchOnBucketWithPreparedCommit) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));
    EXPECT_EQ(batch1->measurements.size(), 1) << batch1->toBSON();
    EXPECT_EQ(batch1->numPreviouslyCommittedMeasurements, 0) << batch1->toBSON();

    // Insert before finish so there's a second batch live at the same time.
    auto batch2 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    EXPECT_NE(batch1, batch2) << batch1->toBSON() << batch2->toBSON();

    abort(*_bucketCatalog, batch2, {ErrorCodes::TimeseriesBucketCleared, ""});
    ASSERT(isWriteBatchFinished(*batch2));
    EXPECT_EQ(getWriteBatchStatus(*batch2), ErrorCodes::TimeseriesBucketCleared);

    finish(*_bucketCatalog, batch1);
    ASSERT(isWriteBatchFinished(*batch1));
    ASSERT_OK(getWriteBatchStatus(*batch1));
}

TEST_F(BucketCatalogTest, ClearNamespaceWithConcurrentWrites) {
    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    clear(*_bucketCatalog, _uuid1);

    ASSERT_NOT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));
    ASSERT(isWriteBatchFinished(*batch));
    EXPECT_EQ(getWriteBatchStatus(*batch), ErrorCodes::TimeseriesBucketCleared);

    batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));
    EXPECT_EQ(batch->measurements.size(), 1) << batch->toBSON();
    EXPECT_EQ(batch->numPreviouslyCommittedMeasurements, 0) << batch->toBSON();

    clear(*_bucketCatalog, _uuid1);

    // Even though bucket has been cleared, finish should still report success. Basically, in this
    // case we know that the write succeeded, so it must have happened before the namespace drop
    // operation got the collection lock. So the write did actually happen, but is has since been
    // removed, and that's fine for our purposes. The finish just records the result to the batch
    // and updates some statistics.
    finish(*_bucketCatalog, batch);
    ASSERT(isWriteBatchFinished(*batch));
    ASSERT_OK(getWriteBatchStatus(*batch));
}


TEST_F(BucketCatalogTest, ClearBucketWithPreparedBatchThrowsConflict) {
    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));
    EXPECT_EQ(batch->measurements.size(), 1) << batch->toBSON();
    EXPECT_EQ(batch->numPreviouslyCommittedMeasurements, 0) << batch->toBSON();

    ASSERT_THROWS(directWriteStart(_bucketCatalog->bucketStateRegistry, batch->bucketId),
                  WriteConflictException);

    abort(*_bucketCatalog, batch, {ErrorCodes::TimeseriesBucketCleared, ""});
    ASSERT(isWriteBatchFinished(*batch));
    EXPECT_EQ(getWriteBatchStatus(*batch), ErrorCodes::TimeseriesBucketCleared);
}

TEST_F(BucketCatalogTest, PrepareCommitOnClearedBucketWithAlreadyPreparedBatch) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));
    EXPECT_EQ(batch1->measurements.size(), 1) << batch1->toBSON();
    EXPECT_EQ(batch1->numPreviouslyCommittedMeasurements, 0) << batch1->toBSON();

    // Insert before clear so there's a second batch live at the same time.
    auto batch2 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    EXPECT_NE(batch1, batch2) << batch1->toBSON() << batch2->toBSON();
    EXPECT_EQ(batch1->bucketId, batch2->bucketId) << batch1->toBSON() << batch2->toBSON();

    // Now clear the bucket. Since there's a prepared batch it should conflict.
    clearBucketState(_bucketCatalog->bucketStateRegistry, batch1->bucketId);

    // Now try to prepare the second batch. Ensure it aborts the batch.
    ASSERT_NOT_OK(prepareCommit(*_bucketCatalog, batch2, _getCollator(_ns2)));
    ASSERT(isWriteBatchFinished(*batch2));
    EXPECT_EQ(getWriteBatchStatus(*batch2), ErrorCodes::TimeseriesBucketCleared);

    // Make sure we didn't clear the bucket state when we aborted the second batch.
    clear(*_bucketCatalog, _uuid1);

    // Make sure a subsequent insert, which opens a new bucket, doesn't corrupt the old bucket
    // state and prevent us from finishing the first batch.
    auto batch3 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    EXPECT_NE(batch1, batch3) << batch1->toBSON() << batch3->toBSON();
    EXPECT_NE(batch2, batch3) << batch2->toBSON() << batch3->toBSON();
    EXPECT_NE(batch1->bucketId, batch3->bucketId) << batch1->toBSON() << batch3->toBSON();
    // Clean up this batch
    abort(*_bucketCatalog, batch3, {ErrorCodes::TimeseriesBucketCleared, ""});

    // Make sure we can finish the cleanly prepared batch.
    finish(*_bucketCatalog, batch1);
    ASSERT(isWriteBatchFinished(*batch1));
    ASSERT_OK(getWriteBatchStatus(*batch1));
}

TEST_F(BucketCatalogTest, PrepareCommitOnAlreadyAbortedBatch) {
    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    abort(*_bucketCatalog, batch, {ErrorCodes::TimeseriesBucketCleared, ""});
    ASSERT(isWriteBatchFinished(*batch));
    EXPECT_EQ(getWriteBatchStatus(*batch), ErrorCodes::TimeseriesBucketCleared);

    ASSERT_NOT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));
    ASSERT(isWriteBatchFinished(*batch));
    EXPECT_EQ(getWriteBatchStatus(*batch), ErrorCodes::TimeseriesBucketCleared);
}

TEST_F(BucketCatalogTest, CannotConcurrentlyCommitBatchesForSameBucket) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    auto batch2 = _insertOneWithoutReopening(_makeOperationContext().second.get(),
                                             *_bucketCatalog,
                                             _ns1,
                                             _uuid1,
                                             BSON(_timeField << Date_t::now()));

    // Batch 2 will not be able to commit until batch 1 has finished.
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));

    {
        auto task = RunBackgroundTaskAndWaitForFailpoint{
            "hangTimeSeriesBatchPrepareWaitingForConflictingOperation", [&]() {
                ASSERT_OK(prepareCommit(*_bucketCatalog, batch2, _getCollator(_ns1)));
            }};

        // Finish the first batch.
        finish(*_bucketCatalog, batch1);
        ASSERT(isWriteBatchFinished(*batch1));
    }

    finish(*_bucketCatalog, batch2);
    ASSERT(isWriteBatchFinished(*batch2));
}

TEST_F(BucketCatalogTest, AbortingBatchEnsuresBucketIsEventuallyClosed) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    auto batch2 = _insertOneWithoutReopening(_makeOperationContext().second.get(),
                                             *_bucketCatalog,
                                             _ns1,
                                             _uuid1,
                                             BSON(_timeField << Date_t::now()));

    auto batch3 = _insertOneWithoutReopening(_makeOperationContext().second.get(),
                                             *_bucketCatalog,
                                             _ns1,
                                             _uuid1,
                                             BSON(_timeField << Date_t::now()));

    EXPECT_EQ(batch1->bucketId, batch2->bucketId) << batch1->toBSON() << batch2->toBSON();
    EXPECT_EQ(batch1->bucketId, batch3->bucketId) << batch1->toBSON() << batch3->toBSON();

    // Batch 2 will not be able to commit until batch 1 has finished.
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));

    {
        auto task = RunBackgroundTaskAndWaitForFailpoint{
            "hangTimeSeriesBatchPrepareWaitingForConflictingOperation", [&]() {
                ASSERT_NOT_OK(prepareCommit(*_bucketCatalog, batch2, _getCollator(_ns2)));
            }};

        // If we abort the third batch, it should abort the second one too, as it isn't prepared.
        // However, since the first batch is prepared, we can't abort it or clean up the bucket. We
        // can then finish the first batch, which will allow the second batch to proceed. It should
        // recognize it has been aborted and clean up the bucket.
        abort(*_bucketCatalog, batch3, Status{ErrorCodes::TimeseriesBucketCleared, "cleared"});
        finish(*_bucketCatalog, batch1);
        ASSERT(isWriteBatchFinished(*batch1));
    }
    // Wait for the batch 2 task to finish preparing commit. Since batch 1 finished, batch 2 should
    // be unblocked. Note that after aborting batch 3, batch 2 was not in a prepared state, so we
    // expect the prepareCommit() call to fail.
    ASSERT_NOT_OK(prepareCommit(*_bucketCatalog, batch2, _getCollator(_ns2)));
    ASSERT(isWriteBatchFinished(*batch2));

    // Make sure a new batch ends up in a new bucket.
    auto batch4 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    EXPECT_NE(batch2->bucketId, batch4->bucketId) << batch2->toBSON() << batch4->toBSON();
}

TEST_F(BucketCatalogTest, AbortingBatchEnsuresNewInsertsGoToNewBucket) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    auto batch2 = _insertOneWithoutReopening(_makeOperationContext().second.get(),
                                             *_bucketCatalog,
                                             _ns1,
                                             _uuid1,
                                             BSON(_timeField << Date_t::now()));

    // Batch 1 and 2 use the same bucket.
    EXPECT_EQ(batch1->bucketId, batch2->bucketId) << batch1->toBSON() << batch2->toBSON();
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));

    // Batch 1 will be in a prepared state now. Abort the second batch so that bucket 1 will be
    // closed after batch 1 finishes.
    abort(*_bucketCatalog, batch2, Status{ErrorCodes::TimeseriesBucketCleared, "cleared"});
    finish(*_bucketCatalog, batch1);
    ASSERT(isWriteBatchFinished(*batch1));
    ASSERT(isWriteBatchFinished(*batch2));

    // Ensure a batch started after batch 2 aborts, does not insert future measurements into the
    // aborted batch/bucket.
    auto batch3 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));
    EXPECT_NE(batch1->bucketId, batch3->bucketId) << batch1->toBSON() << batch3->toBSON();
}

TEST_F(BucketCatalogTest, DuplicateNewFieldNamesAcrossConcurrentBatches) {
    auto batch1 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << Date_t::now()));

    auto batch2 = _insertOneWithoutReopening(_makeOperationContext().second.get(),
                                             *_bucketCatalog,
                                             _ns1,
                                             _uuid1,
                                             BSON(_timeField << Date_t::now()));

    // Batch 2 is the first batch to commit the time field.
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch2, _getCollator(_ns2)));
    EXPECT_EQ(batch2->newFieldNamesToBeInserted.size(), 1) << batch2->toBSON();
    EXPECT_EQ(batch2->newFieldNamesToBeInserted.begin()->first, _timeField) << batch2->toBSON();
    finish(*_bucketCatalog, batch2);

    // Batch 1 was the first batch to insert the time field, but by commit time it was already
    // committed by batch 2.
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch1, _getCollator(_ns1)));
    ASSERT(batch1->newFieldNamesToBeInserted.empty()) << batch1->toBSON();
    finish(*_bucketCatalog, batch1);
}

TEST_F(BucketCatalogTest, SchemaChanges) {
    std::vector<BSONObj> docs = {
        ::mongo::fromjson(R"({a: 1})"),                                // 0
        ::mongo::fromjson(R"({a: true})"),                             // 1
        ::mongo::fromjson(R"({a: {}})"),                               // 2
        ::mongo::fromjson(R"({a: {b: 1}})"),                           // 3
        ::mongo::fromjson(R"({a: {b: true}})"),                        // 4
        ::mongo::fromjson(R"({a: {c: true}})"),                        // 5
        ::mongo::fromjson(R"({a: {d: true}})"),                        // 6
        ::mongo::fromjson(R"({a: {e: true}})"),                        // 7
        ::mongo::fromjson(R"({a: {f: true}})"),                        // 8
        ::mongo::fromjson(R"({a: {d: 1.0}})"),                         // 9
        ::mongo::fromjson(R"({b: 1.0})"),                              // 10
        ::mongo::fromjson(R"({c: {}})"),                               // 11
        ::mongo::fromjson(R"({a: 1.0, b: 2.0, c: 3.0})"),              // 12
        ::mongo::fromjson(R"({c: 1.0, b: 3.0, a: 2.0})"),              // 13
        ::mongo::fromjson(R"({b: 1.0, a: 3.0, c: 2.0})"),              // 14
        ::mongo::fromjson(R"({a: {b: [1.0, 2.0]}})"),                  // 15
        ::mongo::fromjson(R"({a: {b: [true, false]}})"),               // 16
        ::mongo::fromjson(R"({a: {b: [false, true, false, true]}})"),  // 17
        ::mongo::fromjson(R"({a: {b: [{a: true}, {b: false}]}})"),     // 18
        ::mongo::fromjson(R"({a: {b: [{b: true}, {a: false}]}})"),     // 19
        ::mongo::fromjson(R"({a: {b: [{a: 1.0}, {b: 2.0}]}})"),        // 20
        ::mongo::fromjson(R"({a: {b: [{}, {}, true, false]}})"),       // 21
    };

    _testMeasurementSchema({{docs[0]}, {docs[1]}, {docs[2], docs[3]}, {docs[4]}});
    _testMeasurementSchema({{docs[0]}, {docs[1]}, {docs[2], docs[4]}, {docs[3]}});
    _testMeasurementSchema({{docs[4], docs[5], docs[6], docs[7], docs[8]}, {docs[9]}});
    _testMeasurementSchema({{docs[4], docs[5], docs[6], docs[7], docs[8], docs[10]}});
    _testMeasurementSchema({{docs[10], docs[11]}, {docs[12]}});
    _testMeasurementSchema({{docs[12], docs[13], docs[14]}, {docs[15]}, {docs[16], docs[17]}});
    _testMeasurementSchema({{docs[18], docs[19]}, {docs[20], docs[21]}});
}

TEST_F(BucketCatalogTest, ReopenMalformedBucket) {
    unittest::ServerParameterGuard allowCorruptBucket("timeseriesDisableStrictBucketValidator",
                                                      true);

    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    ASSERT_OK(_reopenBucket(*autoColl, compressedBucketDoc));
    auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);

    auto& registry = _bucketCatalog->bucketStateRegistry;
    ASSERT_EQ(1, registry.bucketStates.size());
    const auto bucketId = registry.bucketStates.begin()->first;

    // Buckets are frozen when rejected by the validator.
    auto unfreezeBucket = [&]() -> void {
        registry.bucketStates[bucketId] = {BucketState::kNormal};
        EXPECT_EQ(registry.bucketStates.bucket_count(), 1);
        EXPECT_EQ(*std::get_if<BucketState>(&registry.bucketStates.find(bucketId)->second),
                  BucketState::kNormal);
    };

    {
        // Missing _id field.
        BSONObj missingIdObj = compressedBucketDoc.removeField("_id");
        ASSERT_NOT_OK(_reopenBucket(*autoColl, missingIdObj));
        EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToMalformedIdField.load());

        // Bad _id type.
        BSONObj badIdObj = compressedBucketDoc.addFields(BSON("_id" << 123));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, badIdObj));
        EXPECT_EQ(2, stats->numBucketReopeningsFailedDueToMalformedIdField.load());
    }

    {
        // Missing control field.
        BSONObj missingControlObj = compressedBucketDoc.removeField("control");
        ASSERT_NOT_OK(_reopenBucket(*autoColl, missingControlObj));
        EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();

        // Bad control type.
        BSONObj badControlObj = compressedBucketDoc.addFields(BSON("control" << BSONArray()));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, badControlObj));
        EXPECT_EQ(2, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();

        // Bad control.version type.
        BSONObj badVersionObj = compressedBucketDoc.addFields(BSON(
            "control" << BSON(
                "version" << BSONArray() << "min"
                          << BSON("time" << BSON("$date" << "2022-06-06T15:34:00.000Z")) << "max"
                          << BSON("time" << BSON("$date" << "2022-06-06T15:34:30.000Z")))));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, badVersionObj));
        EXPECT_EQ(3, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();

        // Bad control.min type.
        BSONObj badMinObj = compressedBucketDoc.addFields(BSON(
            "control" << BSON("version"
                              << 1 << "min" << 123 << "max"
                              << BSON("time" << BSON("$date" << "2022-06-06T15:34:30.000Z")))));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, badMinObj));
        EXPECT_EQ(4, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();

        // Bad control.max type.
        BSONObj badMaxObj = compressedBucketDoc.addFields(
            BSON("control" << BSON("version"
                                   << 1 << "min"
                                   << BSON("time" << BSON("$date" << "2022-06-06T15:34:00.000Z"))
                                   << "max" << 123)));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, badMaxObj));
        EXPECT_EQ(5, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();

        // Missing control.min.time.
        BSONObj missingMinTimeObj = compressedBucketDoc.addFields(BSON(
            "control" << BSON("version"
                              << 1 << "min" << BSON("abc" << 1) << "max"
                              << BSON("time" << BSON("$date" << "2022-06-06T15:34:30.000Z")))));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, missingMinTimeObj));
        EXPECT_EQ(6, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();

        // Missing control.max.time.
        BSONObj missingMaxTimeObj = compressedBucketDoc.addFields(
            BSON("control" << BSON("version"
                                   << 1 << "min"
                                   << BSON("time" << BSON("$date" << "2022-06-06T15:34:00.000Z"))
                                   << "max" << BSON("abc" << 1))));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, missingMaxTimeObj));
        EXPECT_EQ(7, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();
    }

    {
        // Missing data field.
        BSONObj missingDataObj = compressedBucketDoc.removeField("data");
        ASSERT_NOT_OK(_reopenBucket(*autoColl, missingDataObj));
        EXPECT_EQ(8, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();

        // Bad time field in the data field.
        BSONObj badTimeFieldInDataFieldObj =
            compressedBucketDoc.addFields(BSON("data" << BSON("time" << BSON("0" << 123))));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, badTimeFieldInDataFieldObj));
        EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToUncompressedTimeColumn.load());
        unfreezeBucket();

        // Bad data type.
        BSONObj badDataObj = compressedBucketDoc.addFields(BSON("data" << 123));
        ASSERT_NOT_OK(_reopenBucket(*autoColl, badDataObj));
        EXPECT_EQ(9, stats->numBucketReopeningsFailedDueToValidator.load());
        unfreezeBucket();
    }
}

TEST_F(BucketCatalogTest, ReopenMixedSchemaDataBucket) {
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"63091ca4050b7495eaef4581"},
            "control":{"version":1,
                       "min":{"_id":{"$oid":"63091c30138e9261fd70a903"},
                              "time":{"$date":"2022-08-26T19:19:00Z"},
                              "x":1},
                       "max":{"_id":{"$oid":"63091c30138e9261fd70a905"},
                       "time":{"$date":"2022-08-26T19:19:30Z"},
                       "x":{"y":"z"}}},
            "data":{"_id":{"0":{"$oid":"63091c30138e9261fd70a903"},
                           "1":{"$oid":"63091c30138e9261fd70a904"},
                           "2":{"$oid":"63091c30138e9261fd70a905"}},
                    "time":{"0":{"$date":"2022-08-26T19:19:30Z"},
                            "1":{"$date":"2022-08-26T19:19:30Z"},
                            "2":{"$date":"2022-08-26T19:19:30Z"}},
                    "x":{"0":1,"1":{"y":"z"},"2":"abc"}}})");

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);
    ASSERT_NOT_OK(_reopenBucket(*autoColl, compressedBucketDoc));

    auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);
    EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToSchemaGeneration.load());
}

TEST_F(BucketCatalogTest, ReopenClosedBuckets) {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);

    {
        // control.closed: true
        BSONObj closedBucket = ::mongo::fromjson(
            R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3},
                                   "closed": true},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
        BSONObj compressedClosedBucketDoc = _getCompressedBucketDoc(closedBucket);
        ASSERT_NOT_OK(_reopenBucket(*autoColl, compressedClosedBucketDoc));
        auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);
        EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToMarkedClosed.load());
        auto bucketStates = _bucketCatalog->bucketStateRegistry.bucketStates;
        ASSERT_EQ(1, bucketStates.size());
        ASSERT(isBucketStateFrozen(bucketStates.begin()->second));
    }
}

TEST_F(BucketCatalogTest, ReopenNotClosedBuckets) {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    {
        // control.closed: false
        BSONObj openBucket = ::mongo::fromjson(
            R"({"_id":{"$oid":"629e1e680958e279dc29a518"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3},
                                   "closed": false},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
        BSONObj compressedOpenBucketDoc = _getCompressedBucketDoc(openBucket);
        ASSERT_OK(_reopenBucket(*autoColl, compressedOpenBucketDoc));
        auto bucketStates = _bucketCatalog->bucketStateRegistry.bucketStates;
        ASSERT_EQ(1, bucketStates.size());
        ASSERT(std::holds_alternative<BucketState>(bucketStates.begin()->second));
        EXPECT_EQ(BucketState::kNormal, std::get<BucketState>(bucketStates.begin()->second));
    }

    {
        // No control.closed
        BSONObj openBucket = ::mongo::fromjson(
            R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
        BSONObj compressedOpenBucketDoc = _getCompressedBucketDoc(openBucket);
        ASSERT_OK(_reopenBucket(*autoColl, compressedOpenBucketDoc));
        auto bucketStates = _bucketCatalog->bucketStateRegistry.bucketStates;
        ASSERT_EQ(1, bucketStates.size());
        ASSERT(std::holds_alternative<BucketState>(bucketStates.begin()->second));
        EXPECT_EQ(BucketState::kNormal, std::get<BucketState>(bucketStates.begin()->second));
    }
}

TEST_F(BucketCatalogTest, ReopenCompressedBucketAndInsertCompatibleMeasurement) {
    // Bucket document to reopen.
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    auto memUsageBefore = getMemoryUsage(*_bucketCatalog);
    Status status = _reopenBucket(*autoColl, compressedBucketDoc);
    auto memUsageAfter = getMemoryUsage(*_bucketCatalog);
    ASSERT_OK(status);
    EXPECT_EQ(1, _getExecutionStat(_uuid1, kNumBucketsReopened));
    EXPECT_GT(memUsageAfter, memUsageBefore);

    // Insert a measurement that is compatible with the reopened bucket.
    auto batch = _insertOneWithoutReopening(
        _opCtx,
        *_bucketCatalog,
        _ns1,
        _uuid1,
        ::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:40.000Z"},
                                                     "a":-100,"b":100})"));

    EXPECT_EQ(0, _getExecutionStat(_uuid1, kNumSchemaChanges));

    ASSERT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));
    EXPECT_EQ(batch->measurements.size(), 1) << batch->toBSON();

    // The reopened bucket already contains three committed measurements.
    EXPECT_EQ(batch->numPreviouslyCommittedMeasurements, 3) << batch->toBSON();

    // Verify that the min and max is updated correctly when inserting new measurements.
    ASSERT_BSONOBJ_BINARY_EQ(batch->min, BSON("u" << BSON("a" << -100)));
    ASSERT_BSONOBJ_BINARY_EQ(
        batch->max,
        BSON("u" << BSON("time" << Date_t::fromMillisSinceEpoch(1654529680000) << "b" << 100)));

    finish(*_bucketCatalog, batch);
}

TEST_F(BucketCatalogTest, ReopenCompressedBucketAndInsertIncompatibleMeasurement) {
    // Bucket document to reopen.
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    auto memUsageBefore = getMemoryUsage(*_bucketCatalog);
    Status status = _reopenBucket(*autoColl, compressedBucketDoc);
    auto memUsageAfter = getMemoryUsage(*_bucketCatalog);
    ASSERT_OK(status);
    EXPECT_EQ(1, _getExecutionStat(_uuid1, kNumBucketsReopened));
    EXPECT_GT(memUsageAfter, memUsageBefore);

    // Insert a measurement that is incompatible with the reopened bucket.
    auto batch = _insertOneWithoutReopening(
        _opCtx,
        *_bucketCatalog,
        _ns1,
        _uuid1,
        ::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:40.000Z"},
                                                     "a":{},"b":{}})"));

    EXPECT_EQ(1, _getExecutionStat(_uuid1, kNumSchemaChanges));

    ASSERT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));
    EXPECT_EQ(batch->measurements.size(), 1) << batch->toBSON();

    // Since the reopened bucket was incompatible, we opened a new one.
    EXPECT_EQ(batch->numPreviouslyCommittedMeasurements, 0) << batch->toBSON();

    finish(*_bucketCatalog, batch);
}

TEST_F(BucketCatalogTest, RehydrateMalformedBucket) {
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);

    ASSERT_OK(_testRehydrateBucket(*autoColl, compressedBucketDoc));

    {
        // Missing _id field.
        BSONObj missingIdObj = compressedBucketDoc.removeField("_id");
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, missingIdObj));

        // Bad _id type.
        BSONObj badIdObj = compressedBucketDoc.addFields(BSON("_id" << 123));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, badIdObj));
    }

    {
        // Missing control field.
        BSONObj missingControlObj = compressedBucketDoc.removeField("control");
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, missingControlObj));

        // Bad control type.
        BSONObj badControlObj = compressedBucketDoc.addFields(BSON("control" << BSONArray()));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, badControlObj));

        // Bad control.version type.
        BSONObj badVersionObj = compressedBucketDoc.addFields(BSON(
            "control" << BSON(
                "version" << BSONArray() << "min"
                          << BSON("time" << BSON("$date" << "2022-06-06T15:34:00.000Z")) << "max"
                          << BSON("time" << BSON("$date" << "2022-06-06T15:34:30.000Z")))));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, badVersionObj));

        // Bad control.min type.
        BSONObj badMinObj = compressedBucketDoc.addFields(BSON(
            "control" << BSON("version"
                              << 1 << "min" << 123 << "max"
                              << BSON("time" << BSON("$date" << "2022-06-06T15:34:30.000Z")))));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, badMinObj));

        // Bad control.max type.
        BSONObj badMaxObj = compressedBucketDoc.addFields(
            BSON("control" << BSON("version"
                                   << 1 << "min"
                                   << BSON("time" << BSON("$date" << "2022-06-06T15:34:00.000Z"))
                                   << "max" << 123)));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, badMaxObj));

        // Missing control.min.time.
        BSONObj missingMinTimeObj = compressedBucketDoc.addFields(BSON(
            "control" << BSON("version"
                              << 1 << "min" << BSON("abc" << 1) << "max"
                              << BSON("time" << BSON("$date" << "2022-06-06T15:34:30.000Z")))));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, missingMinTimeObj));

        // Missing control.max.time.
        BSONObj missingMaxTimeObj = compressedBucketDoc.addFields(
            BSON("control" << BSON("version"
                                   << 1 << "min"
                                   << BSON("time" << BSON("$date" << "2022-06-06T15:34:00.000Z"))
                                   << "max" << BSON("abc" << 1))));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, missingMaxTimeObj));
    }

    {
        // Missing data field.
        BSONObj missingDataObj = compressedBucketDoc.removeField("data");
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, missingDataObj));

        // Bad time field in the data field.
        BSONObj badTimeFieldInDataFieldObj =
            compressedBucketDoc.addFields(BSON("data" << BSON("time" << BSON("0" << 123))));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, badTimeFieldInDataFieldObj));

        // Bad data type.
        BSONObj badDataObj = compressedBucketDoc.addFields(BSON("data" << 123));
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, badDataObj));
    }
}

TEST_F(BucketCatalogTest, RehydrateMixedSchemaDataBucket) {
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"63091ca4050b7495eaef4581"},
            "control":{"version":1,
                       "min":{"_id":{"$oid":"63091c30138e9261fd70a903"},
                              "time":{"$date":"2022-08-26T19:19:00Z"},
                              "x":1},
                       "max":{"_id":{"$oid":"63091c30138e9261fd70a905"},
                       "time":{"$date":"2022-08-26T19:19:30Z"},
                       "x":{"y":"z"}}},
            "data":{"_id":{"0":{"$oid":"63091c30138e9261fd70a903"},
                           "1":{"$oid":"63091c30138e9261fd70a904"},
                           "2":{"$oid":"63091c30138e9261fd70a905"}},
                    "time":{"0":{"$date":"2022-08-26T19:19:30Z"},
                            "1":{"$date":"2022-08-26T19:19:30Z"},
                            "2":{"$date":"2022-08-26T19:19:30Z"}},
                    "x":{"0":1,"1":{"y":"z"},"2":"abc"}}})");

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);
    ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, compressedBucketDoc));

    auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);
    EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToSchemaGeneration.load());
}

TEST_F(BucketCatalogTest, RehydrateClosedBuckets) {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);

    {
        // control.closed: true
        BSONObj closedBucket = ::mongo::fromjson(
            R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3},
                                   "closed": true},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
        BSONObj compressedClosedBucketDoc = _getCompressedBucketDoc(closedBucket);
        ASSERT_NOT_OK(_testRehydrateBucket(*autoColl, compressedClosedBucketDoc));
        auto bucketStates = _bucketCatalog->bucketStateRegistry.bucketStates;
        ASSERT_EQ(1, bucketStates.size());
        ASSERT(isBucketStateFrozen(bucketStates.begin()->second));
    }
}

TEST_F(BucketCatalogTest, RehydrateNotClosedBuckets) {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);

    {
        // control.closed: false
        BSONObj openBucket = ::mongo::fromjson(
            R"({"_id":{"$oid":"629e1e680958e279dc29a518"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3},
                                   "closed": false},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
        BSONObj compressedOpenBucketDoc = _getCompressedBucketDoc(openBucket);
        ASSERT_OK(_testRehydrateBucket(*autoColl, compressedOpenBucketDoc));
    }

    {
        // No control.closed
        BSONObj openBucket = ::mongo::fromjson(
            R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
        BSONObj compressedOpenBucketDoc = _getCompressedBucketDoc(openBucket);
        ASSERT_OK(_testRehydrateBucket(*autoColl, compressedOpenBucketDoc));
    }
}

TEST_F(BucketCatalogTest, ReopenBucketWithIncorrectEra) {
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);

    _bucketCatalog->bucketStateRegistry.currentEra = 1ul;
    ASSERT_NOT_OK(_reopenBucket(*autoColl, compressedBucketDoc, 0ul));
    auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);
    EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToEraMismatch.load());

    ASSERT_NOT_OK(_reopenBucket(*autoColl, compressedBucketDoc, boost::none, 0ul));
    EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToWriteConflict.load());
}

TEST_F(BucketCatalogTest, ReopeningFailedDueToHashCollision) {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);

    auto dummyUUID = UUID::parse("12345678-1234-4000-8000-000000000000");
    tracking::Context dummyTrackingContext{};
    auto incorrectMetadata = BSON(kBucketMetaFieldName << 1);
    auto invalidKey = BucketKey{dummyUUID.getValue(),
                                BucketMetadata{dummyTrackingContext,
                                               incorrectMetadata.firstElement(),
                                               std::string_view("incorrect field")}};

    ASSERT_NOT_OK(
        _reopenBucket(*autoColl, compressedBucketDoc, boost::none, boost::none, invalidKey));
    auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);
    EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToHashCollision.load());
}

TEST_F(BucketCatalogTest, ReopeningFailedDueToMarkedFrozen) {
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    ASSERT_OK(_reopenBucket(*autoColl, compressedBucketDoc));
    auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);

    auto& registry = _bucketCatalog->bucketStateRegistry;
    ASSERT_EQ(1, registry.bucketStates.size());
    const auto bucketId = registry.bucketStates.begin()->first;
    registry.bucketStates[bucketId] = {BucketState::kFrozen};

    ASSERT_NOT_OK(_reopenBucket(*autoColl, compressedBucketDoc.copy()));
    EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToMarkedFrozen.load());
}

TEST_F(BucketCatalogTest, ReopeningFailedDueToMinMaxCalculation) {
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"}},
                                   "max":{}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);

    const auto alwaysPassValidator =
        [](const BSONObj& document) -> std::pair<Collection::DocumentValidationResult, Status> {
        return {Collection::DocumentValidationResult{
                    Collection::SchemaValidationResult::kPass,
                    Collection::DocumentValidationResult::NonComplianceReason::kNone},
                Status::OK()};
    };
    ASSERT_NOT_OK(
        _reopenBucket(*autoColl,
                      compressedBucketDoc,
                      boost::none,
                      boost::none,
                      boost::none,
                      boost::optional<internal::BucketDocumentValidator>{alwaysPassValidator}));
    auto stats = internal::getCollectionExecutionStats(*_bucketCatalog, _uuid1);
    EXPECT_EQ(1, stats->numBucketReopeningsFailedDueToMinMaxCalculation.load());
}

using BucketCatalogTestDeathTest = BucketCatalogTest;
TEST_F(BucketCatalogTest, ReopeningFailedDueToCompression) {
    BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":2,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3},
                                   "count":3},
            "data":{"time":{"$binary":"CQBwO6c5gQEAAIANAAAAAAAAAAA=","$type":"07"},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"$binary":"AQAAAAAAAADwP5AtAAAACAAAAAA=","$type":"07"}}})");
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IX);
    BSONObj compressedBucketDoc = _getCompressedBucketDoc(bucketDoc);

    ASSERT_NOT_OK(_reopenBucket(*autoColl, bucketDoc));
}

TEST_F(BucketCatalogTest, ArchivingAndClosingUnderSideBucketCatalogMemoryPressure) {
    // Initialize the side bucket catalog.
    auto sideBucketCatalog =
        std::make_unique<BucketCatalog>(1, getTimeseriesSideBucketCatalogMemoryUsageThresholdBytes);

    // Create dummy bucket and populate bucket state registry.
    auto dummyUUID = UUID::gen();
    auto dummyBucketId = BucketId(dummyUUID, OID(), 0);
    auto dummyBucketKey =
        BucketKey(dummyUUID,
                  BucketMetadata(getTrackingContext(sideBucketCatalog->trackingContexts,
                                                    TrackingScope::kOpenBucketsById),
                                 BSONElement{},
                                 boost::none));
    sideBucketCatalog->bucketStateRegistry.bucketStates.emplace(dummyBucketId,
                                                                BucketState::kNormal);
    auto dummyBucket = std::make_unique<Bucket>(sideBucketCatalog->trackingContexts,
                                                dummyBucketId,
                                                dummyBucketKey,
                                                "time",
                                                Date_t(),
                                                sideBucketCatalog->bucketStateRegistry);

    // Create and populate stripe.
    auto& stripe = *sideBucketCatalog->stripes[0];
    stripe.openBucketsById.try_emplace(
        dummyBucketId,
        tracking::make_unique<Bucket>(getTrackingContext(sideBucketCatalog->trackingContexts,
                                                         TrackingScope::kOpenBucketsById),
                                      sideBucketCatalog->trackingContexts,
                                      dummyBucketId,
                                      dummyBucketKey,
                                      "time",
                                      Date_t(),
                                      sideBucketCatalog->bucketStateRegistry));
    stripe.openBucketsByKey[dummyBucketKey].emplace(dummyBucket.get());
    stripe.idleBuckets.push_front(dummyBucket.get());
    dummyBucket->idleListEntry = stripe.idleBuckets.begin();
    std::lock_guard stripeLock{stripe.mutex};

    // Create execution stats controller.
    auto collectionStats = std::make_shared<ExecutionStats>();
    auto statsController =
        ExecutionStatsController(collectionStats, sideBucketCatalog->globalExecutionStats);

    // Ensure we start out with no buckets archived or closed due to memory pressure.
    EXPECT_EQ(0, collectionStats->numBucketsArchivedDueToMemoryThreshold.load());
    EXPECT_EQ(0, collectionStats->numBucketsClosedDueToMemoryThreshold.load());
    EXPECT_EQ(
        0, sideBucketCatalog->globalExecutionStats.numBucketsArchivedDueToMemoryThreshold.load());
    EXPECT_EQ(0,
              sideBucketCatalog->globalExecutionStats.numBucketsClosedDueToMemoryThreshold.load());

    // Set the catalog memory usage to be above the memory usage threshold.
    auto& sideContext =
        getTrackingContext(sideBucketCatalog->trackingContexts, TrackingScope::kOpenBucketsById);
    sideContext.stats().bytesAllocated(getTimeseriesSideBucketCatalogMemoryUsageThresholdBytes() -
                                       getMemoryUsage(*sideBucketCatalog) + 1);

    // When we exceed the memory usage threshold we will first try to archive idle buckets to try
    // to get below the threshold. If this does not get us beneath the threshold, we will then try
    // to close archived buckets, until we hit the global expiry max count limit (or if we run out
    // of idle buckets in this stripe). Then, we try to close any archived buckets. In this
    // particular execution we should expect not to close any buckets, but we should archive one.
    internal::expireIdleBuckets(*sideBucketCatalog, stripe, stripeLock, dummyUUID, statsController);

    EXPECT_EQ(1, collectionStats->numBucketsArchivedDueToMemoryThreshold.load());
    EXPECT_EQ(
        1, sideBucketCatalog->globalExecutionStats.numBucketsArchivedDueToMemoryThreshold.load());
    EXPECT_EQ(0, collectionStats->numBucketsClosedDueToMemoryThreshold.load());
    EXPECT_EQ(0,
              sideBucketCatalog->globalExecutionStats.numBucketsClosedDueToMemoryThreshold.load());

    // Clears the list of idle buckets - usually this is done within the expire idle buckets
    // function, but that requires setting up more state with the bucket's idleListEntry. This gets
    // around that for testing purposes.
    stripe.idleBuckets.clear();

    // Set the memory usage to be back at the threshold. Now, when we run expire idle buckets again,
    // because there are no idle buckets left to archive, we will close the bucket that we
    // previously archived.
    sideContext.stats().bytesAllocated(getTimeseriesSideBucketCatalogMemoryUsageThresholdBytes() -
                                       getMemoryUsage(*sideBucketCatalog) + +1);
    internal::expireIdleBuckets(*sideBucketCatalog, stripe, stripeLock, dummyUUID, statsController);

    EXPECT_EQ(1, collectionStats->numBucketsArchivedDueToMemoryThreshold.load());
    EXPECT_EQ(
        1, sideBucketCatalog->globalExecutionStats.numBucketsArchivedDueToMemoryThreshold.load());
    EXPECT_EQ(1, collectionStats->numBucketsClosedDueToMemoryThreshold.load());
    EXPECT_EQ(1,
              sideBucketCatalog->globalExecutionStats.numBucketsClosedDueToMemoryThreshold.load());
}

TEST_F(BucketCatalogTest, GetCacheDerivedBucketMaxSize) {
    auto [effectiveMaxSize, cacheDerivedBucketMaxSize] = internal::getCacheDerivedBucketMaxSize(
        /*storageCacheSizeBytes=*/128 * 1000 * 1000, /*workloadCardinality=*/1000);
    EXPECT_EQ(effectiveMaxSize, 64 * 1000);
    EXPECT_EQ(cacheDerivedBucketMaxSize, 64 * 1000);

    std::tie(effectiveMaxSize, cacheDerivedBucketMaxSize) = internal::getCacheDerivedBucketMaxSize(
        /*storageCacheSizeBytes=*/0, /*workloadCardinality=*/1000);
    EXPECT_EQ(effectiveMaxSize, gTimeseriesBucketMinSize.load());
    EXPECT_EQ(cacheDerivedBucketMaxSize, gTimeseriesBucketMinSize.load());

    std::tie(effectiveMaxSize, cacheDerivedBucketMaxSize) = internal::getCacheDerivedBucketMaxSize(
        /*storageCacheSizeBytes=*/128 * 1000 * 1000, /*workloadCardinality=*/0);
    EXPECT_EQ(effectiveMaxSize, gTimeseriesBucketMaxSize);
    EXPECT_EQ(cacheDerivedBucketMaxSize, INT_MAX);
}

TEST_F(BucketCatalogTest, GetCacheDerivedBucketMaxSizeRespectsAbsoluteMax) {
    auto [effectiveMaxSize, cacheDerivedBucketMaxSize] = internal::getCacheDerivedBucketMaxSize(
        /*storageCacheSizeBytes=*/gTimeseriesBucketMaxSize * 10, /*workloadCardinality=*/1);
    EXPECT_EQ(effectiveMaxSize, gTimeseriesBucketMaxSize);
    EXPECT_EQ(cacheDerivedBucketMaxSize, gTimeseriesBucketMaxSize * 5);
}

TEST_F(BucketCatalogTest, GetCacheDerivedBucketMaxSizeRespectsAbsoluteMin) {
    auto [effectiveMaxSize, cacheDerivedBucketMaxSize] = internal::getCacheDerivedBucketMaxSize(
        /*storageCacheSizeBytes=*/1, /*workloadCardinality=*/1);
    EXPECT_EQ(effectiveMaxSize, gTimeseriesBucketMinSize.load());
    EXPECT_EQ(cacheDerivedBucketMaxSize, gTimeseriesBucketMinSize.load());
}

TEST_F(BucketCatalogTest, OIDCollisionIsHandledForFrozenBucket) {
    // Simplify this test by only using one stripe.
    FailPointEnableBlock failPoint("alwaysUseSameBucketCatalogStripe");
    auto time = Date_t::now();
    // Insert a measurement to create a bucket.
    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << time << _metaField << "A"));
    ASSERT(batch);

    auto doc = BSON(_timeField << time << _metaField << "B");
    // Get the batchedInsertContexts so that we can get the key signature for the BucketID - again,
    // to trigger a collision of our frozen bucketID with the bucketID of the bucket we will
    // allocate.
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {doc},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx = batchedInsertContexts[0];

    [[maybe_unused]] auto [currentOID, unusedTs] =
        internal::generateBucketOID(time, batchedInsertCtx.options);
    auto collidingOID = predictNextBucketOID(currentOID);
    BucketId collidingBucketId{_uuid1, collidingOID, batchedInsertCtx.key.signature()};

    // Mark the bucketID as frozen, which creates an entry for this bucketId in the bucket state
    // registry but not in the openBucketsById map. This simulates a bucket that was reopened, found
    // to be corrupted, and frozen during compression.
    freezeBucket(_bucketCatalog->bucketStateRegistry, collidingBucketId);
    ASSERT(!_bucketCatalog->stripes[0]->openBucketsById.contains(collidingBucketId));

    auto batch2 = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << time << _metaField << "B"));
    EXPECT_NE(collidingBucketId, batch2->bucketId) << batch2->toBSON();
    // There should be no id in the openBucketsById map for the bucketId - the frozen bucket did not
    // have an entry, and we should have erased the one we added when trying to allocate a new
    // bucket that ended up colliding with the existing entry in the bucket state registry.
    ASSERT(!_bucketCatalog->stripes[0]->openBucketsById.contains(collidingBucketId));
}

TEST_F(BucketCatalogTest, WriteConflictIfPrepareCommitOnClearedBucket) {
    auto time = Date_t::now();
    // Set up an insert to create a bucket.
    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << time << _metaField << "A"));
    ASSERT(batch);

    directWriteStart(_bucketCatalog->bucketStateRegistry, batch->bucketId);
    directWriteFinish(_bucketCatalog->bucketStateRegistry, batch->bucketId);

    // Preparing fails on a cleared bucket and aborts the batch.
    auto status = prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1));
    EXPECT_EQ(status.code(), ErrorCodes::TimeseriesBucketCleared);
}

TEST_F(BucketCatalogTest, WriteConflictIfDirectWriteOnPreparedBucket) {
    auto time = Date_t::now();

    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << time << _metaField << "A"));
    ASSERT_OK(prepareCommit(*_bucketCatalog, batch, _getCollator(_ns1)));

    // A direct write on a prepared bucket will throw a write conflict.
    ASSERT_THROWS_CODE(directWriteStart(_bucketCatalog->bucketStateRegistry, batch->bucketId),
                       DBException,
                       ErrorCodes::WriteConflict);
}

TEST_F(BucketCatalogTest, DirectWritesCanStack) {
    auto time = Date_t::now();
    // The batch can be used for both, as it is only used to obtain the bucketId.
    auto batch = _insertOneWithoutReopening(
        _opCtx, *_bucketCatalog, _ns1, _uuid1, BSON(_timeField << time << _metaField << "A"));

    directWriteStart(_bucketCatalog->bucketStateRegistry, batch->bucketId);
    directWriteStart(_bucketCatalog->bucketStateRegistry, batch->bucketId);

    // The status of the bucket will reflect both writes.
    auto bucketState = getBucketState(_bucketCatalog->bucketStateRegistry, batch->bucketId);
    ASSERT(bucketState);
    ASSERT(std::holds_alternative<int>(*bucketState));
    EXPECT_EQ(std::get<int>(*bucketState), 2);

    directWriteFinish(_bucketCatalog->bucketStateRegistry, batch->bucketId);
    directWriteFinish(_bucketCatalog->bucketStateRegistry, batch->bucketId);

    // Once both direct writes are finished, the bucket will transition to kCleared normally.
    bucketState = getBucketState(_bucketCatalog->bucketStateRegistry, batch->bucketId);
    ASSERT(bucketState);
    ASSERT(std::holds_alternative<BucketState>(*bucketState));
    EXPECT_EQ(std::get<BucketState>(*bucketState), BucketState::kCleared);
}

TEST_F(BucketCatalogTest, FindOpenBucketsEmptyCatalog) {
    auto dummyBucketKey =
        BucketKey(_uuid1,
                  BucketMetadata(getTrackingContext(_bucketCatalog->trackingContexts,
                                                    TrackingScope::kOpenBucketsByKey),
                                 BSONElement{},
                                 boost::none));

    ASSERT(_bucketCatalog->stripes[0]->openBucketsByKey.empty());
    ASSERT(internal::findOpenBuckets(
               *_bucketCatalog->stripes[0], WithLock::withoutLock(), dummyBucketKey)
               .empty());
}

TEST_F(BucketCatalogTest, FindOpenBucketsReturnsBucket) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    auto openBuckets =
        internal::findOpenBuckets(*_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                  WithLock::withoutLock(),
                                  batchedInsertCtx.key);
    ASSERT_EQ(1, openBuckets.size());
    EXPECT_EQ(&bucket, openBuckets[0]);
}

TEST_F(BucketCatalogTest, CheckBucketStateAndCleanupWithBucketWithDirectWrite) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    directWriteStart(_bucketCatalog->bucketStateRegistry, bucket.bucketId);

    // Ineligible for inserts. Remove from 'openBucketsByKey'.
    ASSERT(internal::isBucketStateEligibleForInsertsAndCleanup(
               *_bucketCatalog,
               *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
               WithLock::withoutLock(),
               &bucket) == internal::BucketStateForInsertAndCleanup::kInsertionConflict);
    ASSERT(_bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.empty());
}

TEST_F(BucketCatalogTest, CheckBucketStateAndCleanupWithClearedBucket) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    clear(*_bucketCatalog, bucket.bucketId.collectionUUID);

    // Ineligible for inserts. Remove from 'openBucketsByKey'.
    ASSERT(internal::isBucketStateEligibleForInsertsAndCleanup(
               *_bucketCatalog,
               *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
               WithLock::withoutLock(),
               &bucket) == internal::BucketStateForInsertAndCleanup::kInsertionConflict);
    ASSERT(_bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.empty());
}

TEST_F(BucketCatalogTest, CheckBucketStateAndCleanupWithFrozenBucket) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());
    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    freezeBucket(_bucketCatalog->bucketStateRegistry, bucket.bucketId);

    // Ineligible for inserts. Remove from 'openBucketsByKey'.
    ASSERT(internal::isBucketStateEligibleForInsertsAndCleanup(
               *_bucketCatalog,
               *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
               WithLock::withoutLock(),
               &bucket) == internal::BucketStateForInsertAndCleanup::kInsertionConflict);
    ASSERT(_bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.empty());
}

TEST_F(BucketCatalogTest, determineBucketRolloverForMeasurementNone) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);

    auto rolloverReason = determineBucketRolloverForMeasurement(*_bucketCatalog,
                                                                _measurement,
                                                                measurementTimestamp,
                                                                timeseriesOptions,
                                                                _stringDataComparatorUnused,
                                                                _storageCacheSizeBytes,
                                                                bucket,
                                                                batchedInsertCtx.stats);

    EXPECT_EQ(rolloverReason, RolloverReason::kNone);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);
}

TEST_F(BucketCatalogTest, determineBucketRolloverForMeasurementTimeForward) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);

    auto forwardTimestamp = bucket.minTime + Seconds(*timeseriesOptions.getBucketMaxSpanSeconds());
    auto timeForwardMeasurement = BSON(_timeField << forwardTimestamp << _metaField << _metaValue);
    auto rolloverReason = determineBucketRolloverForMeasurement(*_bucketCatalog,
                                                                timeForwardMeasurement,
                                                                forwardTimestamp,
                                                                timeseriesOptions,
                                                                _stringDataComparatorUnused,
                                                                _storageCacheSizeBytes,
                                                                bucket,
                                                                batchedInsertCtx.stats);

    EXPECT_EQ(rolloverReason, RolloverReason::kTimeForward);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kTimeForward);
}

TEST_F(BucketCatalogTest, determineBucketRolloverForMeasurementTimeBackward) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);

    auto backwardTimestamp = bucket.minTime - Seconds(1);
    auto timeBackwardMeasurement =
        BSON(_timeField << backwardTimestamp << _metaField << _metaValue);
    auto rolloverReason = determineBucketRolloverForMeasurement(*_bucketCatalog,
                                                                timeBackwardMeasurement,
                                                                backwardTimestamp,
                                                                timeseriesOptions,
                                                                _stringDataComparatorUnused,
                                                                _storageCacheSizeBytes,
                                                                bucket,
                                                                batchedInsertCtx.stats);

    EXPECT_EQ(rolloverReason, RolloverReason::kTimeBackward);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kTimeBackward);
}

TEST_F(BucketCatalogTest, determineBucketRolloverForMeasurementCount) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    bucket.numMeasurements = gTimeseriesBucketMaxCount;
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);

    auto rolloverReason = determineBucketRolloverForMeasurement(*_bucketCatalog,
                                                                _measurement,
                                                                measurementTimestamp,
                                                                timeseriesOptions,
                                                                _stringDataComparatorUnused,
                                                                _storageCacheSizeBytes,
                                                                bucket,
                                                                batchedInsertCtx.stats);

    EXPECT_EQ(rolloverReason, RolloverReason::kCount);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kCount);
}

TEST_F(BucketCatalogTest, determineBucketRolloverForMeasurementSize) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    bucket.size = gTimeseriesBucketMaxSize;
    bucket.numMeasurements = gTimeseriesBucketMinCount;
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);

    auto rolloverReason = determineBucketRolloverForMeasurement(*_bucketCatalog,
                                                                _measurement,
                                                                measurementTimestamp,
                                                                timeseriesOptions,
                                                                _stringDataComparatorUnused,
                                                                _storageCacheSizeBytes,
                                                                bucket,
                                                                batchedInsertCtx.stats);

    EXPECT_EQ(rolloverReason, RolloverReason::kSize);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kSize);
}

TEST_F(BucketCatalogTest, determineBucketRolloverForMeasurementCachePressure) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    bucket.size = gTimeseriesBucketMaxSize;
    bucket.numMeasurements = gTimeseriesBucketMinCount;
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);

    auto rolloverReason = determineBucketRolloverForMeasurement(*_bucketCatalog,
                                                                _measurement,
                                                                measurementTimestamp,
                                                                timeseriesOptions,
                                                                _stringDataComparatorUnused,
                                                                kLimitedStorageCacheSizeBytes,
                                                                bucket,
                                                                batchedInsertCtx.stats);

    EXPECT_EQ(rolloverReason, RolloverReason::kCachePressure);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kCachePressure);
}

TEST_F(BucketCatalogTest, determineBucketRolloverForMeasurementSchemaChange) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto measurementSchema1 =
        BSON(_timeField << Date_t::now() << _metaField << _metaValue << "metricField"
                        << "a");
    auto measurementSchema2 =
        BSON(_timeField << Date_t::now() << _metaField << _metaValue << "metricField" << 1);
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {measurementSchema1},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    auto updateStatus = bucket.schema.update(
        measurementSchema1, timeseriesOptions.getMetaField(), _stringDataComparatorUnused);
    invariant(updateStatus == Schema::UpdateStatus::Updated);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);

    auto rolloverReason = determineBucketRolloverForMeasurement(*_bucketCatalog,
                                                                measurementSchema2,
                                                                measurementTimestamp,
                                                                timeseriesOptions,
                                                                _stringDataComparatorUnused,
                                                                _storageCacheSizeBytes,
                                                                bucket,
                                                                batchedInsertCtx.stats);

    EXPECT_EQ(rolloverReason, RolloverReason::kSchemaChange);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kSchemaChange);
}

TEST_F(BucketCatalogTest, FindAndRolloverOpenBucketsOpen) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);
    auto bucketOpenedDueToMetadata = true;

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    AllowQueryBasedReopening allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
    auto potentialBuckets =
        findAndRolloverOpenBuckets(*_bucketCatalog,
                                   *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                   WithLock::withoutLock(),
                                   batchedInsertCtx.key,
                                   measurementTimestamp,
                                   Seconds(*batchedInsertCtx.options.getBucketMaxSpanSeconds()),
                                   allowQueryBasedReopening,
                                   bucketOpenedDueToMetadata);
    ASSERT(!bucketOpenedDueToMetadata);
    ASSERT_EQ(1, potentialBuckets.size());
    EXPECT_EQ(&bucket, potentialBuckets[0]);
    EXPECT_EQ(allowQueryBasedReopening, AllowQueryBasedReopening::kAllow);
}

TEST_F(BucketCatalogTest, FindAndRolloverOpenBucketsSoftClose) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);
    auto bucketOpenedDueToMetadata = true;

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    bucket.rolloverReason = RolloverReason::kTimeForward;
    AllowQueryBasedReopening allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
    auto potentialBuckets =
        findAndRolloverOpenBuckets(*_bucketCatalog,
                                   *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                   WithLock::withoutLock(),
                                   batchedInsertCtx.key,
                                   measurementTimestamp,
                                   Seconds(*batchedInsertCtx.options.getBucketMaxSpanSeconds()),
                                   allowQueryBasedReopening,
                                   bucketOpenedDueToMetadata);
    ASSERT(!bucketOpenedDueToMetadata);
    ASSERT_EQ(1, potentialBuckets.size());
    EXPECT_EQ(&bucket, potentialBuckets[0]);
    EXPECT_EQ(allowQueryBasedReopening, AllowQueryBasedReopening::kAllow);
}

TEST_F(BucketCatalogTest, FindAndRolloverOpenBucketsSoftCloseNotSelected) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);
    auto bucketOpenedDueToMetadata = true;

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    bucket.rolloverReason = RolloverReason::kTimeForward;
    AllowQueryBasedReopening allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
    auto potentialBuckets =
        findAndRolloverOpenBuckets(*_bucketCatalog,
                                   *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                   WithLock::withoutLock(),
                                   batchedInsertCtx.key,
                                   measurementTimestamp + Hours(2),
                                   Seconds(*batchedInsertCtx.options.getBucketMaxSpanSeconds()),
                                   allowQueryBasedReopening,
                                   bucketOpenedDueToMetadata);
    ASSERT(!bucketOpenedDueToMetadata);
    EXPECT_EQ(0, potentialBuckets.size());
    EXPECT_EQ(allowQueryBasedReopening, AllowQueryBasedReopening::kDisallow);
}

TEST_F(BucketCatalogTest, FindAndRolloverOpenBucketsArchive) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);
    auto bucketOpenedDueToMetadata = true;

    Bucket& bucket =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    bucket.rolloverReason = RolloverReason::kTimeBackward;
    AllowQueryBasedReopening allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
    auto potentialBuckets =
        findAndRolloverOpenBuckets(*_bucketCatalog,
                                   *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                   WithLock::withoutLock(),
                                   batchedInsertCtx.key,
                                   measurementTimestamp,
                                   Seconds(*batchedInsertCtx.options.getBucketMaxSpanSeconds()),
                                   allowQueryBasedReopening,
                                   bucketOpenedDueToMetadata);
    ASSERT(!bucketOpenedDueToMetadata);
    ASSERT_EQ(1, potentialBuckets.size());
    EXPECT_EQ(&bucket, potentialBuckets[0]);
    EXPECT_EQ(allowQueryBasedReopening, AllowQueryBasedReopening::kAllow);
}

TEST_F(BucketCatalogTest, FindAndRolloverOpenBucketsHardClose) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);
    std::vector<RolloverReason> allHardClosedRolloverReasons = {RolloverReason::kCount,
                                                                RolloverReason::kSchemaChange,
                                                                RolloverReason::kCachePressure,
                                                                RolloverReason::kSize};

    for (size_t i = 0; i < allHardClosedRolloverReasons.size(); i++) {
        auto bucketOpenedDueToMetadata = true;
        Bucket& bucket =
            internal::allocateBucket(*_bucketCatalog,
                                     *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                     WithLock::withoutLock(),
                                     batchedInsertCtx.key,
                                     batchedInsertCtx.options,
                                     measurementTimestamp,
                                     _stringDataComparatorUnused,
                                     batchedInsertCtx.stats);

        bucket.rolloverReason = allHardClosedRolloverReasons[i];
        AllowQueryBasedReopening allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
        auto potentialBuckets =
            findAndRolloverOpenBuckets(*_bucketCatalog,
                                       *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                       WithLock::withoutLock(),
                                       batchedInsertCtx.key,
                                       measurementTimestamp,
                                       Seconds(*batchedInsertCtx.options.getBucketMaxSpanSeconds()),
                                       allowQueryBasedReopening,
                                       bucketOpenedDueToMetadata);
        ASSERT(!bucketOpenedDueToMetadata);
        EXPECT_EQ(0, potentialBuckets.size());
        ASSERT(_bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.empty());
        EXPECT_EQ(allowQueryBasedReopening, AllowQueryBasedReopening::kDisallow);
    }
}

TEST_F(BucketCatalogTest, FindAndRolloverOpenBucketsUncommitted) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);
    std::vector<RolloverReason> allHardClosedRolloverReasons = {RolloverReason::kCount,
                                                                RolloverReason::kSchemaChange,
                                                                RolloverReason::kCachePressure,
                                                                RolloverReason::kSize};

    for (size_t i = 0; i < allHardClosedRolloverReasons.size(); i++) {
        auto bucketOpenedDueToMetadata = true;
        Bucket& bucket =
            internal::allocateBucket(*_bucketCatalog,
                                     *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                     WithLock::withoutLock(),
                                     batchedInsertCtx.key,
                                     batchedInsertCtx.options,
                                     measurementTimestamp,
                                     _stringDataComparatorUnused,
                                     batchedInsertCtx.stats);

        bucket.rolloverReason = allHardClosedRolloverReasons[i];
        std::shared_ptr<WriteBatch> batch;
        auto opId = 0;
        bucket.batches.emplace(opId, batch);
        AllowQueryBasedReopening allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
        auto potentialBuckets =
            findAndRolloverOpenBuckets(*_bucketCatalog,
                                       *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                       WithLock::withoutLock(),
                                       batchedInsertCtx.key,
                                       measurementTimestamp,
                                       Seconds(*batchedInsertCtx.options.getBucketMaxSpanSeconds()),
                                       allowQueryBasedReopening,
                                       bucketOpenedDueToMetadata);

        // No results returned. Do not close the bucket because of uncommitted batches.
        ASSERT(!bucketOpenedDueToMetadata);
        EXPECT_EQ(0, potentialBuckets.size());
        ASSERT(!_bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.empty());
        EXPECT_EQ(allowQueryBasedReopening, AllowQueryBasedReopening::kDisallow);
    }
}

TEST_F(BucketCatalogTest, FindAndRolloverOpenBucketsOrder) {
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {_measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);
    auto bucketOpenedDueToMetadata = true;

    Bucket& bucket1 =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);
    bucket1.rolloverReason = RolloverReason::kTimeBackward;

    Bucket& bucket2 =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    AllowQueryBasedReopening allowQueryBasedReopening = AllowQueryBasedReopening::kAllow;
    auto potentialBuckets =
        findAndRolloverOpenBuckets(*_bucketCatalog,
                                   *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                   WithLock::withoutLock(),
                                   batchedInsertCtx.key,
                                   measurementTimestamp,
                                   Seconds(*batchedInsertCtx.options.getBucketMaxSpanSeconds()),
                                   allowQueryBasedReopening,
                                   bucketOpenedDueToMetadata);
    ASSERT(!bucketOpenedDueToMetadata);
    ASSERT_EQ(2, potentialBuckets.size());
    EXPECT_EQ(&bucket1, potentialBuckets[0]);
    EXPECT_EQ(&bucket2, potentialBuckets[1]);
    EXPECT_EQ(allowQueryBasedReopening, AllowQueryBasedReopening::kAllow);
}

TEST_F(BucketCatalogTest, GetEligibleBucketAllocateBucket) {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;
    auto measurement = BSON(_timeField << Date_t::now() << _metaField << _metaValue);
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<timeseries::bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    ASSERT(_bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.empty());
    ASSERT(_bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsById.empty());

    {
        std::unique_lock<std::mutex> stripeLock(
            _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->mutex);
        bool bucketOpenedDueToMetadata = true;
        auto& bucket = getEligibleBucket(_opCtx,
                                         *_bucketCatalog,
                                         *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                         stripeLock,
                                         bucketsColl.get(),
                                         measurement,
                                         batchedInsertCtx.key,
                                         measurementTimestamp,
                                         batchedInsertCtx.options,
                                         bucketsColl->getDefaultCollator(),
                                         _storageCacheSizeBytes,
                                         _compressBucketFuncUnused,
                                         AllowQueryBasedReopening::kAllow,
                                         batchedInsertCtx.stats,
                                         bucketOpenedDueToMetadata);
        EXPECT_EQ(0, bucket.size);
        EXPECT_EQ(RolloverReason::kNone, bucket.rolloverReason);
        EXPECT_EQ(1,
                  _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.size());
        EXPECT_EQ(1,
                  _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsById.size());
        ASSERT(bucketOpenedDueToMetadata);
    }
}

TEST_F(BucketCatalogTest, GetEligibleBucketOpenBucket) {
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;
    auto measurement = BSON(_timeField << Date_t::now() << _metaField << _metaValue);
    auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    std::vector<timeseries::bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(*_bucketCatalog,
                                                                            _uuid1,
                                                                            timeseriesOptions,
                                                                            {measurement},
                                                                            /*startIndex=*/0,
                                                                            /*numDocsToStage=*/1,
                                                                            /*indices=*/{},
                                                                            errorsAndIndices);
    ASSERT(errorsAndIndices.empty());

    auto batchedInsertCtx = batchedInsertContexts[0];
    auto measurementTimestamp = std::get<1>(batchedInsertCtx.measurementsTimesAndIndices[0]);

    Bucket& bucketAllocated =
        internal::allocateBucket(*_bucketCatalog,
                                 *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                                 WithLock::withoutLock(),
                                 batchedInsertCtx.key,
                                 batchedInsertCtx.options,
                                 measurementTimestamp,
                                 _stringDataComparatorUnused,
                                 batchedInsertCtx.stats);

    EXPECT_EQ(1, _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.size());
    EXPECT_EQ(1, _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsById.size());

    {
        std::unique_lock<std::mutex> stripeLock(
            _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->mutex);
        bool bucketOpenedDueToMetadata = true;
        auto& bucketFound =
            getEligibleBucket(_opCtx,
                              *_bucketCatalog,
                              *_bucketCatalog->stripes[batchedInsertCtx.stripeNumber],
                              stripeLock,
                              bucketsColl.get(),
                              measurement,
                              batchedInsertCtx.key,
                              measurementTimestamp,
                              batchedInsertCtx.options,
                              bucketsColl->getDefaultCollator(),
                              _storageCacheSizeBytes,
                              _compressBucketFuncUnused,
                              AllowQueryBasedReopening::kAllow,
                              batchedInsertCtx.stats,
                              bucketOpenedDueToMetadata);
        EXPECT_EQ(&bucketAllocated, &bucketFound);
        EXPECT_EQ(RolloverReason::kNone, bucketFound.rolloverReason);
        EXPECT_EQ(1,
                  _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsByKey.size());
        EXPECT_EQ(1,
                  _bucketCatalog->stripes[batchedInsertCtx.stripeNumber]->openBucketsById.size());
        ASSERT(!bucketOpenedDueToMetadata);
    }
}


TEST_F(BucketCatalogTest, BuildBatchedInsertContextsOneBatchNoMetafield) {
    std::vector<BSONObj> userMeasurementsBatch{
        BSON(_timeField << Date_t::fromMillisSinceEpoch(5) << "x" << 1),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(4) << "x" << 2),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(2) << "x" << 3),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(3) << "x" << 4),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(1) << "x" << 5)};

    std::vector<size_t> correctIndexOrder{4, 2, 3, 1, 0};
    stdx::unordered_set<size_t> expectedIndicesWithErrors;

    // Test in a collection with a meta field.
    _testBuildBatchedInsertContextWithoutMetaFieldInCollWithMetaField(
        _ns1, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);

    // Test in a collection without a meta field.
    _testBuildBatchedInsertContextWithoutMetaFieldInCollWithoutMetaField(
        _nsNoMeta, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);
}

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsOneBatchWithMetafield) {
    // Test with all possible BSONTypes.
    std::vector<BSONType> allBSONTypes = _getFlattenedVector(std::vector<std::vector<BSONType>>{
        _stringComponentBSONTypes, _nonStringComponentVariableBSONTypes, _constantBSONTypes});
    for (BSONType type : allBSONTypes) {
        _testBuildBatchedInsertContextOneBatchWithSameMetaFieldType(type);
    }
}

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsMultipleBatchesWithMetafield) {
    // Test with BSONTypes that aren't constant (so we create distinct batches).
    // BSONTypes that have a std::string_view component.
    for (BSONType type : _stringComponentBSONTypes) {
        _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
            type, std::vector<std::string_view>{_metaValue, _metaValue2, _metaValue3});
    }

    // Test with BSONTypes that don't have a std::string_view type metaValue.
    _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType::timestamp,
        std::vector<Timestamp>{Timestamp(1, 2), Timestamp(2, 3), Timestamp(3, 4)});
    StatusWith<Date_t> date1 = dateFromISOString("2022-06-06T15:34:00.000Z");
    StatusWith<Date_t> date2 = dateFromISOString("2022-06-06T16:34:00.000Z");
    StatusWith<Date_t> date3 = dateFromISOString("2022-06-06T17:34:00.000Z");
    ASSERT(date1.isOK() && date2.isOK() && date3.isOK());
    _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType::date, std::vector<Date_t>{date1.getValue(), date2.getValue(), date3.getValue()});
    _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType::numberInt, std::vector<int>{365, 10, 4});
    _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType::numberLong,
        std::vector<long long>{0x0123456789aacdeff, 0x0fedcba987654321, 0x0123456789abcdefll});
    _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType::numberDecimal,
        std::vector<Decimal128>{Decimal128("0.490"), Decimal128("0.30"), Decimal128("1.50")});
    _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType::numberDouble, std::vector<double>{1.5, 1.4, 1.3});
    _testBuildBatchedInsertContextMultipleBatchesWithSameMetaFieldType(
        BSONType::oid,
        std::vector<OID>{OID("00000000ff00000000000002"),
                         OID("000000000000000000000002"),
                         OID("0000000000fff00000000002")});
    // We don't include bool because it only has two distinct meta values when this test requires 3.
    // We don't include BinDataType because we don't have a constructor for
    // std::vector<BinDataType>.
    // We make up for this missing coverage for both BinDataType and Bool in the
    // BuildBatchedInsertContextsMultipleBatchesWithDifferentMetafieldTypes1/2 unit tests.
}

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsMultipleBatchesWithDifferentMetafieldTypes1) {
    std::vector<BSONObj> userMeasurementsBatch{
        _generateMeasurement(BSONType::oid, Date_t::fromMillisSinceEpoch(113)).obj(),
        _generateMeasurement(BSONType::code, Date_t::fromMillisSinceEpoch(105)).obj(),
        _generateMeasurement(BSONType::code, Date_t::fromMillisSinceEpoch(107)).obj(),
        _generateMeasurement(
            BSON(_metaField << BSONDBRef(_metaValue2, OID("dbdbdbdbdbdbdbdbdbdbdbdb"))),
            Date_t::fromMillisSinceEpoch(103))
            .obj(),
        _generateMeasurement(BSONType::oid, Date_t::fromMillisSinceEpoch(104)).obj(),
        _generateMeasurement(BSON(_metaField << _metaValue3), Date_t::fromMillisSinceEpoch(102))
            .obj(),
        _generateMeasurement(BSONType::eoo, Date_t::fromMillisSinceEpoch(109)).obj(),
        _generateMeasurement(BSONType::string, Date_t::fromMillisSinceEpoch(108)).obj(),
        _generateMeasurement(BSONType::string, Date_t::fromMillisSinceEpoch(111)).obj(),
        _generateMeasurement(BSONType::binData, Date_t::fromMillisSinceEpoch(204)).obj(),
        _generateMeasurement(BSON(_metaField << BSONCode(_metaValue2)),
                             Date_t::fromMillisSinceEpoch(200))
            .obj(),
        _generateMeasurement(BSON(_metaField << _metaValue3), Date_t::fromMillisSinceEpoch(101))
            .obj(),
        _generateMeasurement(BSON(_metaField << _metaValue3), Date_t::fromMillisSinceEpoch(121))
            .obj(),
        _generateMeasurement(BSONType::string, Date_t::fromMillisSinceEpoch(65)).obj(),
        _generateMeasurement(
            BSON(_metaField << BSONDBRef(_metaValue2, OID("dbdbdbdbdbdbdbdbdbdbdbdb"))),
            Date_t::fromMillisSinceEpoch(400))
            .obj(),
        _generateMeasurement(BSONType::minKey, Date_t::fromMillisSinceEpoch(250)).obj(),
        _generateMeasurement(BSONType::eoo, Date_t::fromMillisSinceEpoch(108)).obj(),
        _generateMeasurement(BSONType::maxKey, Date_t::fromMillisSinceEpoch(231)).obj(),
        _generateMeasurement(BSONType::eoo, Date_t::fromMillisSinceEpoch(107)).obj(),
        _generateMeasurement(BSON(_metaField << BSONBinData("", 1, BinDataGeneral)),
                             Date_t::fromMillisSinceEpoch(204))
            .obj(),
    };
    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>
        metaFieldMetadataToCorrectIndexOrderMap;
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[0])), /* for jstOID */
        std::initializer_list<size_t>{4, 0});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[1])), /* for Code (_metaValue) */
        std::initializer_list<size_t>{1, 2});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[10])), /* for Code (_metaValue2) */
        std::initializer_list<size_t>{10});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[6])), /* for EOO */
        std::initializer_list<size_t>{18, 16, 6});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[3])), /* for DBRef (_metaValue2) */
        std::initializer_list<size_t>{3, 14});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[7])), /* for String (_metaValue) */
        std::initializer_list<size_t>{13, 7, 8});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[5])), /* for String (_metaValue3) */
        std::initializer_list<size_t>{11, 5, 12});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[9])), /* for BinData (0) */
        std::initializer_list<size_t>{9});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[19])), /* for BinData (1) */
        std::initializer_list<size_t>{19});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[15])), /* for MinKey */
        std::initializer_list<size_t>{15});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[17])), /* for MaxKey */
        std::initializer_list<size_t>{17});
    stdx::unordered_set<size_t> expectedIndicesWithErrors;
    _testBuildBatchedInsertContextWithMetaField(
        userMeasurementsBatch, metaFieldMetadataToCorrectIndexOrderMap, expectedIndicesWithErrors);
}

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsMultipleBatchesWithDifferentMetafieldTypes2) {
    std::vector<BSONObj> userMeasurementsBatch{
        _generateMeasurement(BSON(_metaField << BSONSymbol(_metaValue2)),
                             Date_t::fromMillisSinceEpoch(382))
            .obj(),
        _generateMeasurement(BSON(_metaField << BSONCodeWScope(_metaValue2, BSON("x" << 1))),
                             Date_t::fromMillisSinceEpoch(493))
            .obj(),
        _generateMeasurement(BSONType::object, Date_t::fromMillisSinceEpoch(212)).obj(),
        _generateMeasurement(BSON(_metaField << BSONSymbol(_metaValue2)),
                             Date_t::fromMillisSinceEpoch(284))
            .obj(),
        _generateMeasurement(BSON(_metaField << BSONCodeWScope(_metaValue2, BSON("x" << 1))),
                             Date_t::fromMillisSinceEpoch(958))
            .obj(),
        _generateMeasurement(BSONType::object, Date_t::fromMillisSinceEpoch(103)).obj(),
        _generateMeasurement(BSON(_metaField << BSON("0" << _metaValue2)),
                             Date_t::fromMillisSinceEpoch(492))
            .obj(),
        _generateMeasurement(BSONType::object, Date_t::fromMillisSinceEpoch(365)).obj(),
        _generateMeasurement(BSONType::null, Date_t::fromMillisSinceEpoch(590)).obj(),
        _generateMeasurement(BSONType::array, Date_t::fromMillisSinceEpoch(204)).obj(),
        _generateMeasurement(BSONType::null, Date_t::fromMillisSinceEpoch(58)).obj(),
        _generateMeasurement(BSON(_metaField << BSONCodeWScope(_metaValue3, BSON("x" << 1))),
                             Date_t::fromMillisSinceEpoch(93))
            .obj(),
        _generateMeasurement(BSON(_metaField << BSONCodeWScope(_metaValue3, BSON("x" << 1))),
                             Date_t::fromMillisSinceEpoch(304))
            .obj(),
        _generateMeasurement(BSONType::null, Date_t::fromMillisSinceEpoch(384)).obj(),
        _generateMeasurement(BSONType::codeWScope, Date_t::fromMillisSinceEpoch(888)).obj(),
        _generateMeasurement(BSONType::array, Date_t::fromMillisSinceEpoch(764)).obj(),
        _generateMeasurement(BSONType::array, Date_t::fromMillisSinceEpoch(593)).obj(),
    };

    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>
        metaFieldMetadataToCorrectIndexOrderMap;
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[0])), /* for Symbol */
        std::initializer_list<size_t>{3, 0});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[1])), /* for CodeWScope (_metaValue2) */
        std::initializer_list<size_t>{1, 4});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[14])), /* for CodeWScope (_metaValue) */
        std::initializer_list<size_t>{14});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[11])), /* for CodeWScope (_metaValue3) */
        std::initializer_list<size_t>{11, 12});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[2])), /* for Object (_metaValue) */
        std::initializer_list<size_t>{5, 2, 7});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[6])), /* for Object (_metaValue2) */
        std::initializer_list<size_t>{6});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[8])), /* for jstNULL */
        std::initializer_list<size_t>{10, 13, 8});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[9])), /* for Array */
        std::initializer_list<size_t>{9, 16, 15});
    stdx::unordered_set<size_t> expectedIndicesWithErrors;
    _testBuildBatchedInsertContextWithMetaField(
        userMeasurementsBatch, metaFieldMetadataToCorrectIndexOrderMap, expectedIndicesWithErrors);
}

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsMultipleBatchesWithDifferentMetafieldTypes3) {
    std::vector<BSONObj> userMeasurementsBatch{
        _generateMeasurement(BSONType::date, Date_t::fromMillisSinceEpoch(113)).obj(),
        _generateMeasurement(BSONType::regEx, Date_t::fromMillisSinceEpoch(105)).obj(),
        _generateMeasurement(BSONType::regEx, Date_t::fromMillisSinceEpoch(107)).obj(),
        _generateMeasurement(BSONType::undefined, Date_t::fromMillisSinceEpoch(103)).obj(),
        _generateMeasurement(BSON(_metaField << true), Date_t::fromMillisSinceEpoch(104)).obj(),
        _generateMeasurement(BSON(_metaField << true), Date_t::fromMillisSinceEpoch(102)).obj(),
        _generateMeasurement(BSON(_metaField << false), Date_t::fromMillisSinceEpoch(104)).obj(),
        _generateMeasurement(BSON(_metaField << false), Date_t::fromMillisSinceEpoch(102)).obj(),
        _generateMeasurement(BSONType::undefined, Date_t::fromMillisSinceEpoch(102)).obj(),
        _generateMeasurement(BSONType::eoo, Date_t::fromMillisSinceEpoch(109)).obj(),
        _generateMeasurement(BSONType::numberInt, Date_t::fromMillisSinceEpoch(108)).obj(),
        _generateMeasurement(BSONType::numberInt, Date_t::fromMillisSinceEpoch(111)).obj(),
        _generateMeasurement(BSON(_metaField << 2.3), Date_t::fromMillisSinceEpoch(204)).obj(),
        _generateMeasurement(BSONType::numberLong, Date_t::fromMillisSinceEpoch(200)).obj(),
        _generateMeasurement(BSON(_metaField << 2.1), Date_t::fromMillisSinceEpoch(101)).obj(),
        _generateMeasurement(BSON(_metaField << 2.3), Date_t::fromMillisSinceEpoch(121)).obj(),
        _generateMeasurement(BSONType::date, Date_t::fromMillisSinceEpoch(65)).obj(),
        _generateMeasurement(BSON(_metaField << Decimal128("0.4")),
                             Date_t::fromMillisSinceEpoch(400))
            .obj(),
        _generateMeasurement(BSON(_metaField << Decimal128("0.3")),
                             Date_t::fromMillisSinceEpoch(400))
            .obj(),
        _generateMeasurement(BSONType::regEx, Date_t::fromMillisSinceEpoch(108)).obj(),
        _generateMeasurement(BSONType::timestamp, Date_t::fromMillisSinceEpoch(231)).obj(),
        _generateMeasurement(BSONType::eoo, Date_t::fromMillisSinceEpoch(107)).obj(),
    };
    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>
        metaFieldMetadataToCorrectIndexOrderMap;
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[0])), /* for Date */
        std::initializer_list<size_t>{16, 0});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[1])), /* for RegEx */
        std::initializer_list<size_t>{1, 2, 19});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[3])), /* for Undefined  */
        std::initializer_list<size_t>{8, 3});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[4])), /* for Bool (true) */
        std::initializer_list<size_t>{5, 4});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[6])), /* for Bool (false) */
        std::initializer_list<size_t>{7, 6});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[9])), /* for EOO  */
        std::initializer_list<size_t>{21, 9});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[10])), /* for NumberInt */
        std::initializer_list<size_t>{10, 11});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[12])), /* for NumberDouble (2.3) */
        std::initializer_list<size_t>{15, 12});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[13])), /* for NumberLong */
        std::initializer_list<size_t>{13});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[14])), /* for NumberDouble (2.1) */
        std::initializer_list<size_t>{14});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[17])), /* for NumberDecimal (0.4) */
        std::initializer_list<size_t>{17});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[18])), /* for NumberDecimal (0.3) */
        std::initializer_list<size_t>{18});
    metaFieldMetadataToCorrectIndexOrderMap.try_emplace(
        *(getBucketMetadata(userMeasurementsBatch[20])), /* for bsonTimestamp */
        std::initializer_list<size_t>{20});
    stdx::unordered_set<size_t> expectedIndicesWithErrors;
    _testBuildBatchedInsertContextWithMetaField(
        userMeasurementsBatch, metaFieldMetadataToCorrectIndexOrderMap, expectedIndicesWithErrors);
}

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsNoMetaReportsMalformedMeasurements) {
    std::vector<BSONObj> userMeasurementsBatch{
        BSON("x" << 1),  // Malformed measurement, missing time field
        BSON(_timeField << Date_t::fromMillisSinceEpoch(4) << "x" << 2),
        BSON("x" << 3),  // Malformed measurement, missing time field
        BSON(_timeField << Date_t::fromMillisSinceEpoch(3) << "x" << 4),
        BSON("x" << 5),  // Malformed measurement, missing time field
    };
    std::vector<size_t> correctIndexOrder{3, 1};
    stdx::unordered_set<size_t> expectedIndicesWithErrors{0, 2, 4};

    // Test in a collection with a meta field.
    _testBuildBatchedInsertContextWithoutMetaFieldInCollWithMetaField(
        _ns1, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);

    // Test in a collection without a meta field.
    _testBuildBatchedInsertContextWithoutMetaFieldInCollWithoutMetaField(
        _nsNoMeta, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);
}

TEST_F(BucketCatalogTest,
       BuildBatchedInsertContextsWithConstantBSONTypeMetaReportsMalformedMeasurements) {
    for (BSONType type : _constantBSONTypes) {
        std::vector<BSONObj> emptyMetaValues{};
        _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(type, emptyMetaValues);
    }
}

TEST_F(BucketCatalogTest,
       BuildBatchedInsertContextsWithNonConstantBSONTypeMetaReportsMalformedMeasurements) {
    // For non-string component meta field types, we directly have to declare two meta values.
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::timestamp,
        std::vector<BSONObj>{BSON(_metaField << Timestamp(1, 2)),
                             BSON(_metaField << Timestamp(2, 3))});
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::numberInt, std::vector<BSONObj>{BSON(_metaField << 1), BSON(_metaField << 2)});
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::numberLong,
        std::vector<BSONObj>{BSON(_metaField << 0x0123456789abcdefll),
                             BSON(_metaField << 0x0123456789abcdeell)});
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::numberDecimal,
        std::vector<BSONObj>{BSON(_metaField << Decimal128("1.45")),
                             BSON(_metaField << Decimal128("0.987"))});
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::numberDouble,
        std::vector<BSONObj>{BSON(_metaField << 1.4), BSON(_metaField << 8.6)});
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::oid,
        std::vector<BSONObj>{BSON(_metaField << OID("649f0704230f18da067519c4")),
                             BSON(_metaField << OID("64a33d9cdf56a62781061048"))});
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::boolean,
        std::vector<BSONObj>{BSON(_metaField << true), BSON(_metaField << false)});
    _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(
        BSONType::binData,
        std::vector<BSONObj>{BSON(_metaField << BSONBinData("", 0, BinDataGeneral)),
                             BSON(_metaField << BSONBinData("\x69\xb7", 2, BinDataGeneral))});

    // For string component meta field types, we can don't need to directly declare the values; we
    // can just use two different strings.
    for (BSONType type : _stringComponentBSONTypes) {
        std::vector<BSONObj> stringMetaValues{BSON(_metaField << _metaValue),
                                              BSON(_metaField << _metaValue2)};
        _testBuildBatchedInsertContextWithMalformedMeasurementsWithMetaField(type,
                                                                             stringMetaValues);
    }
}

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsAllMeasurementsErrorNoMeta) {
    std::vector<BSONObj> userMeasurementsBatch{
        BSON("x" << 2),  // Malformed measurement, missing time field
        BSON("x" << 3),  // Malformed measurement, missing time field
    };
    std::vector<size_t> correctIndexOrder;
    stdx::unordered_set<size_t> expectedIndicesWithErrors{0, 1};

    // Test in a collection with a meta field.
    _testBuildBatchedInsertContextWithoutMetaFieldInCollWithMetaField(
        _ns1, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);

    // Test in a collection without a meta field.
    _testBuildBatchedInsertContextWithoutMetaFieldInCollWithoutMetaField(
        _nsNoMeta, userMeasurementsBatch, correctIndexOrder, expectedIndicesWithErrors);
};

TEST_F(BucketCatalogTest, BuildBatchedInsertContextsAllMeasurementsErrorWithMeta) {
    std::vector<BSONObj> userMeasurementsBatch{
        BSON(_metaField << _metaValue << "x" << 2),  // Malformed measurement, missing time field
        BSON(_metaField << _metaValue << "x" << 3),  // Malformed measurement, missing time field
    };
    stdx::unordered_map<bucket_catalog::BucketMetadata, std::vector<size_t>>
        metaFieldMetadataToCorrectIndexOrderMap;
    stdx::unordered_set<size_t> expectedIndicesWithErrors{0, 1};
    _testBuildBatchedInsertContextWithMetaField(
        userMeasurementsBatch, metaFieldMetadataToCorrectIndexOrderMap, expectedIndicesWithErrors);
};

TEST_F(BucketCatalogTest, StageInsertBatchFillsUpSingleBucketWithMetaField) {
    std::vector<BSONObj> batchOfMeasurementsTimeseriesBucketMaxCount =
        _generateMeasurementsWithRolloverReason({.reason = bucket_catalog::RolloverReason::kNone});
    std::vector<size_t> numWriteBatches{1};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsTimeseriesBucketMaxCount, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchFillsUpSingleBucketWithoutMetaField) {
    std::vector<BSONObj> batchOfMeasurementsTimeseriesBucketMaxCountNoMetaField =
        _generateMeasurementsWithRolloverReason(
            {.reason = bucket_catalog::RolloverReason::kNone, .metaValueType = boost::none});
    std::vector<size_t> numWriteBatches{1};

    // Inserting a batch of measurements without meta field values into a collection without a
    // meta field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsTimeseriesBucketMaxCountNoMetaField,
        numWriteBatches);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsTimeseriesBucketMaxCountNoMetaField, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonCountWithMetaField) {
    auto batchOfMeasurementsWithCount = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(2 * gTimeseriesBucketMaxCount)});

    // batchOfMeasurements will be 2 * gTimeseriesBucketMaxCount measurements with all the
    // measurements having the same meta field and time, which means we should have two buckets.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchWithMetaField(_ns1, _uuid1, batchOfMeasurementsWithCount, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonCountWithoutMetaField) {
    auto batchOfMeasurementsWithCountNoMetaField = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(2 * gTimeseriesBucketMaxCount),
         .metaValueType = boost::none});

    // batchOfMeasurements will be 2 * gTimeseriesBucketMaxCount measurements with all the
    // measurements having the same meta field and time, which means we should have two buckets.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta, _uuidNoMeta, batchOfMeasurementsWithCountNoMetaField, numWriteBatches);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithCountNoMetaField, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonTimeForwardWithMetaField) {
    // Max bucket size with only the last measurement having kTimeForward.
    auto batchOfMeasurementsWithTimeForwardAtEnd = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kTimeForward});

    // The last measurement in batchOfMeasurementsWithTimeForwardAtEnd will have a timestamp outside
    // of the bucket range encompassing the previous measurements, which means that this
    // measurement will be in a different bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithTimeForwardAtEnd, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonTimeForwardWithoutMetaField) {
    // Max bucket size with measurements[1:gTimeseriesBucketMaxCount] having kTimeForward.
    auto batchOfMeasurementsWithTimeForwardAfterFirstMeasurementNoMetaField =
        _generateMeasurementsWithRolloverReason(
            {.reason = bucket_catalog::RolloverReason::kTimeForward,
             .idxWithDiffMeasurement = 1,
             .metaValueType = boost::none});

    // The last measurement in batchOfMeasurementsWithTimeForwardAtEnd will have a timestamp outside
    // of the bucket range encompassing the previous measurements, which means that this
    // measurement will be in a different bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithTimeForwardAfterFirstMeasurementNoMetaField,
        numWriteBatches);

    // 50 measurements with measurements[25:50] having kTimeForward.
    auto batchOfMeasurementsWithTimeForwardInMiddle = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kTimeForward,
         .numMeasurements = 50,
         .idxWithDiffMeasurement = 25,
         .metaValueType = boost::none});

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithTimeForwardInMiddle, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonSchemaChangeWithMetaField) {
    // Testing fix of mixed schema detection when using large measurements
    auto batchOfMeasurementsWithSchemaChangeAtEnd = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kSchemaChange,
         .numMeasurements = 3,      // staying below bucket mincount to keep bucket open
         .extraPayload = 130000});  // exceeding bucket size to exercise large path

    // The last measurement in batchOfMeasurementsWithSchemaChangeAtEnd will have a int rather than
    // a string for field "deathGrips", which means this measurement will be in a different
    // bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithSchemaChangeAtEnd, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchChecksSchemaChangeWithLargeMeasurements) {
    // Max bucket size with only the last measurement having kSchemaChange.
    auto batchOfMeasurementsWithSchemaChangeAtEnd = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kSchemaChange});

    // The last measurement in batchOfMeasurementsWithSchemaChangeAtEnd will have a int rather than
    // a string for field "deathGrips", which means this measurement will be in a different
    // bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithSchemaChangeAtEnd, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonSchemaChangeWithoutMetaField) {
    // Max bucket size with measurements[1:gTimeseriesBucketMaxCount] having kSchemaChange.
    auto batchOfMeasurementsWithSchemaChangeAfterFirstMeasurementNoMetaField =
        _generateMeasurementsWithRolloverReason(
            {.reason = bucket_catalog::RolloverReason::kSchemaChange,
             .idxWithDiffMeasurement = 1,
             .metaValueType = boost::none});

    // The last measurement in batchOfMeasurementsWithSchemaChangeAtEnd will have a int rather than
    // a string for field "deathGrips", which means this measurement will be in a different
    // bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithSchemaChangeAfterFirstMeasurementNoMetaField,
        numWriteBatches);

    // 50 measurements with measurements[25:50] having kSchemaChange.
    auto batchOfMeasurementsWithTimeForwardInMiddle = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kSchemaChange,
         .numMeasurements = 50,
         .idxWithDiffMeasurement = 25,
         .metaValueType = boost::none});

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithTimeForwardInMiddle, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonSizeWithMetaField) {
    auto batchOfMeasurementsWithSize =
        _generateMeasurementsWithRolloverReason({.reason = bucket_catalog::RolloverReason::kSize});

    // The last measurement will exceed the size that the bucket can store, which will mean it
    // should be in a different bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchWithMetaField(_ns1, _uuid1, batchOfMeasurementsWithSize, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonSizeWithoutMetaField) {
    auto batchOfMeasurementsWithSizeNoMetaField = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kSize, .metaValueType = boost::none});

    // The last measurement will exceed the size that the bucket can store, which will mean it
    // should be in a different bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta, _uuidNoMeta, batchOfMeasurementsWithSizeNoMetaField, numWriteBatches);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithSizeNoMetaField, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonCachePressureWithMetaField) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;

    std::vector<BSONObj> batchOfMeasurementsWithCachePressure =
        _generateMeasurementsWithRolloverReason(
            {.reason = bucket_catalog::RolloverReason::kCachePressure});

    // The last measurement will exceed the size that the bucket can store. Coupled with the lowered
    // cache size, we will trigger kCachePressure, so the measurement will be in a different bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithCachePressure, numWriteBatches);

    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonCachePressureWithoutMetaField) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;
    std::vector<BSONObj> batchOfMeasurementsWithCachePressureNoMetaField =
        _generateMeasurementsWithRolloverReason(
            {.reason = bucket_catalog::RolloverReason::kCachePressure,
             .metaValueType = boost::none});

    // The last measurement will exceed the size that the bucket can store. Coupled with the lowered
    // cache size, we will trigger kCachePressure, so the measurement will be in a different bucket.
    std::vector<size_t> numWriteBatches{2};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta, _uuidNoMeta, batchOfMeasurementsWithCachePressureNoMetaField, numWriteBatches);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        _ns1, _uuid1, batchOfMeasurementsWithCachePressureNoMetaField, numWriteBatches);

    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverMixed) {
    std::vector<BSONObj> batchOfMeasurements =
        _generateMeasurementsWithRolloverReason({.reason = bucket_catalog::RolloverReason::kNone,
                                                 .numMeasurements = 50,
                                                 .timeValue = Date_t::now()});

    auto batchOfMeasurementsWithCount = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(2 * gTimeseriesBucketMaxCount),
         .timeValue = Date_t::now() + Seconds(1)});

    auto batchOfMeasurementsWithTimeForward = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kTimeForward,
         .numMeasurements = 50,
         .idxWithDiffMeasurement = 25,
         .timeValue = Date_t::now() + Seconds(2)});

    std::vector<BSONObj> mixedRolloverReasonsMeasurements = _getFlattenedVector(
        std::vector<std::vector<BSONObj>>({batchOfMeasurements,
                                           batchOfMeasurementsWithCount,
                                           batchOfMeasurementsWithTimeForward}));
    EXPECT_EQ(mixedRolloverReasonsMeasurements.size(),
              batchOfMeasurements.size() + batchOfMeasurementsWithCount.size() +
                  batchOfMeasurementsWithTimeForward.size());

    // The first bucket will consist of all 50 measurements from batchOfMeasurements.
    // We will then insert gTimeseriesBucketMaxCount - 50 measurements from
    // batchOfMeasurementsWithCountA before rolling over due to kCount.
    // We will create a second bucket that will have the gTimeseriesBucketMaxCount measurements
    // from batchOfMeasurementsWithCount, and then roll over due to kCount.
    // We will then create a third bucket that will have the last 50 measurements from
    // batchOfMeasurementsWithCount.
    // We will then insert 25 measurements from batchOfMeasurementsWithTimeForward into the third
    // bucket before encountering kTimeForward and add the remaining 25 measurements into a fourth
    // bucket.
    std::vector<size_t> numWriteBatches{4};

    // Test in a collection without a meta field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta, _uuidNoMeta, mixedRolloverReasonsMeasurements, numWriteBatches);

    // Test in a collection with a meta field.
    _testStageInsertBatchWithMetaField(
        _ns1, _uuid1, mixedRolloverReasonsMeasurements, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverMixedWithNoMeta) {
    auto batchOfMeasurementsWithSize =
        _generateMeasurementsWithRolloverReason({.reason = bucket_catalog::RolloverReason::kSize,
                                                 .timeValue = Date_t::now(),
                                                 .metaValueType = boost::none});

    std::vector<BSONObj> batchOfMeasurements =
        _generateMeasurementsWithRolloverReason({.reason = bucket_catalog::RolloverReason::kNone,
                                                 .numMeasurements = 50,
                                                 .timeValue = Date_t::now() + Seconds(1),
                                                 .metaValueType = boost::none});

    auto batchOfMeasurementsWithSchemaChange = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kSchemaChange,
         .timeValue = Date_t::now() + Seconds(2),
         .metaValueType = boost::none});

    std::vector<BSONObj> mixedRolloverReasonsMeasurements =
        _getFlattenedVector(std::vector<std::vector<BSONObj>>{
            batchOfMeasurementsWithSize, batchOfMeasurements, batchOfMeasurementsWithSchemaChange});
    EXPECT_EQ(mixedRolloverReasonsMeasurements.size(),
              batchOfMeasurementsWithSize.size() + batchOfMeasurements.size() +
                  batchOfMeasurementsWithSchemaChange.size());

    // The first bucket will consist of 124 measurements before we rollover due to kSize from
    // batchOfMeasurementsWithSize.
    // The second bucket will consist of one measurement from batchOfMeasurementsWithSize with
    // the 50 measurements from batchOfMeasurements. We will then insert
    // gTimeseriesBucketMaxCount - 50 - 1 measurements from batchOfMeasurementsWithSchemaChange
    // into this second bucket, and rollover due to kCount. The third bucket will be created and
    // we will insert the measurements
    // batchOfMeasurementsWithSchemaChange[gTimeseriesBucketMaxCount - 50 -
    // 1:gTimeseriesBucketMaxCount-1].
    // Finally, the fourth bucket created to insert the last measurement
    // batchOfMeasurementsWithSchemaChange due to kSchemaChange.
    std::vector<size_t> numWriteBatches{4};

    // Test in a collection without a meta field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta, _uuidNoMeta, mixedRolloverReasonsMeasurements, numWriteBatches);

    // Test in collection with a meta field.
    _testStageInsertBatchWithoutMetaFieldInCollWithMetaField(
        _ns1, _uuid1, mixedRolloverReasonsMeasurements, numWriteBatches);
}

TEST_F(BucketCatalogTest, StageInsertBatchHandlesRolloverReasonMixedWithCachePressure) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;

    auto batchOfMeasurements =
        _generateMeasurementsWithRolloverReason({.reason = bucket_catalog::RolloverReason::kNone,
                                                 .numMeasurements = 10,
                                                 .timeValue = Date_t::now()});

    std::vector<BSONObj> batchOfMeasurementsWithTimeForward =
        _generateMeasurementsWithRolloverReason(
            {.reason = bucket_catalog::RolloverReason::kTimeForward,
             .numMeasurements = 10,
             .idxWithDiffMeasurement = 5,
             .timeValue = Date_t::now() + Seconds(1)});

    auto batchOfMeasurementsWithCachePressure = _generateMeasurementsWithRolloverReason(
        {.reason = bucket_catalog::RolloverReason::kCachePressure,
         .timeValue = Date_t::now() + Seconds(2)});

    std::vector<BSONObj> mixedRolloverReasonsMeasurements = _getFlattenedVector(
        std::vector<std::vector<BSONObj>>{batchOfMeasurements,
                                          batchOfMeasurementsWithTimeForward,
                                          batchOfMeasurementsWithCachePressure});
    EXPECT_EQ(mixedRolloverReasonsMeasurements.size(),
              batchOfMeasurements.size() + batchOfMeasurementsWithTimeForward.size() +
                  batchOfMeasurementsWithCachePressure.size());

    // The first bucket will consist of 10 measurements from batchOfMeasurements. We will then
    // insert 5 measurements from batchOfMeasurementsWithTimeForward until we rollover due to
    // kTimeForward.
    // The second bucket will consist of the remaining 5 measurements from
    // batchOfMeasurementsWithTimeForward. We will then insert 4 measurements from
    // batchOfMeasurementsWithCachePressure into the second bucket and will rollover due to
    // kCachePressure.
    // We will insert the last measurement from batchOfMeasurementsWithCachePressure into a
    // third bucket.
    std::vector<size_t> numWriteBatches{3};

    // Test in a collection without a meta field.
    _testStageInsertBatchInCollWithoutMetaField(
        _nsNoMeta, _uuidNoMeta, mixedRolloverReasonsMeasurements, numWriteBatches);

    // Test in collection with a meta field.
    _testStageInsertBatchWithMetaField(
        _ns1, _uuid1, mixedRolloverReasonsMeasurements, numWriteBatches);

    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketFillsUpSingleBucketWithMetaField) {
    std::vector<BSONObj> batchOfMeasurementsTimeseriesBucketMaxCount =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kNone});
    std::vector<size_t> currBatchedInsertContextsIndex{0};
    std::vector<size_t> numMeasurementsInWriteBatch{static_cast<size_t>(gTimeseriesBucketMaxCount)};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsTimeseriesBucketMaxCount,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketFillsUpSingleBucketWithoutMetaField) {
    std::vector<BSONObj> batchOfMeasurementsTimeseriesBucketMaxCount =
        _generateMeasurementsWithRolloverReason(
            {.reason = RolloverReason::kNone, .metaValueType = boost::none});
    std::vector<size_t> curBatchedInsertContextsIndex{0};
    std::vector<size_t> numMeasurementsInWriteBatch{static_cast<size_t>(gTimeseriesBucketMaxCount)};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsTimeseriesBucketMaxCount,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsTimeseriesBucketMaxCount,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketHandlesRolloverCountWithMetaField) {
    // batchOfMeasurements will be 2 * gTimeseriesBucketMaxCount measurements with all the
    // measurements having the same meta field and time, which means we should have two buckets.
    std::vector<BSONObj> batchOfMeasurementsWithCount = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(2 * gTimeseriesBucketMaxCount)});
    std::vector<size_t> numMeasurementsInWriteBatch{static_cast<size_t>(gTimeseriesBucketMaxCount),
                                                    static_cast<size_t>(gTimeseriesBucketMaxCount)};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithCount,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketHandlesRolloverCountWithoutMetaField) {
    // batchOfMeasurements will be 2 * gTimeseriesBucketMaxCount measurements with all the
    // measurements having the same meta field and time, which means we should have two buckets.
    std::vector<BSONObj> batchOfMeasurementsWithCount = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(2 * gTimeseriesBucketMaxCount),
         .metaValueType = boost::none});
    std::vector<size_t> numMeasurementsInWriteBatch{static_cast<size_t>(gTimeseriesBucketMaxCount),
                                                    static_cast<size_t>(gTimeseriesBucketMaxCount)};
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  batchOfMeasurementsWithCount,
                                                                  currBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithCount,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketHandlesRolloverTimeForwardWithMetaField) {
    // The last measurement in batchOfMeasurementsWithTimeForwardAtEnd will have a timestamp outside
    // of the bucket range encompassing the previous measurements, which means that this
    // measurement will be in a different bucket.
    // Max bucket count with only the last measurement having kTimeForward.
    std::vector<BSONObj> batchOfMeasurementsWithTimeForwardAtEnd =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kTimeForward});

    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};
    std::vector<size_t> numMeasurementsInWriteBatchAtEnd{
        static_cast<size_t>(gTimeseriesBucketMaxCount - 1), 1};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithTimeForwardAtEnd,
                                                         currBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatchAtEnd,
                                                         /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketHandlesRolloverTimeForwardWithoutMetaField) {
    // Max bucket size with measurements[1:gTimeseriesBucketMaxCount] having kTimeForward.
    auto batchOfMeasurementsWithTimeForwardAfterFirstMeasurement =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kTimeForward,
                                                 .idxWithDiffMeasurement = 1,
                                                 .metaValueType = boost::none});
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};
    std::vector<size_t> numMeasurementsInWriteBatchAfterFirstMeasurement{
        1, static_cast<size_t>(gTimeseriesBucketMaxCount - 1)};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithTimeForwardAfterFirstMeasurement,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchAfterFirstMeasurement,
        /*numBatchedInsertContexts=*/1);

    // 50 measurements with measurements[25:50] having kTimeForward.
    std::vector<size_t> numMeasurementsInWriteBatchInMiddle{25, 25};
    auto batchOfMeasurementsWithTimeForwardInMiddle =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kTimeForward,
                                                 .numMeasurements = 50,
                                                 .idxWithDiffMeasurement = 25,
                                                 .metaValueType = boost::none});

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithTimeForwardInMiddle,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchInMiddle,
        /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketHandlesRolloverSchemaChangeWithMetaField) {
    // The last measurement in batchOfMeasurementsWithSchemaChangeAtEnd will have a int rather
    // than a string for field "deathGrips", which means this measurement will be in a different
    // bucket.
    // Max bucket count with only the last measurement having kSchemaChange.
    auto batchOfMeasurementsWithSchemaChangeAtEnd =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSchemaChange});

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};
    std::vector<size_t> numMeasurementsInWriteBatchAtEnd{
        static_cast<size_t>(gTimeseriesBucketMaxCount - 1), 1};
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithSchemaChangeAtEnd,
                                                         currBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatchAtEnd,
                                                         /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketHandlesRolloverSchemaChangeWithoutMetaField) {
    // Max bucket count with measurements[1:gTimeseriesBucketMaxCount] having kSchemaChange.
    auto batchOfMeasurementsWithSchemaChangeAfterFirstMeasurement =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSchemaChange,
                                                 .idxWithDiffMeasurement = 1,
                                                 .metaValueType = boost::none});
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};
    std::vector<size_t> numMeasurementsInWriteBatchAfterFirstMeasurement{
        1, static_cast<size_t>(gTimeseriesBucketMaxCount - 1)};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithSchemaChangeAfterFirstMeasurement,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchAfterFirstMeasurement,
        /*numBatchedInsertContexts=*/1);

    // 50 measurements with measurements[25:50] having kSchemaChange.
    auto batchOfMeasurementsWithTimeForwardInMiddle =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSchemaChange,
                                                 .numMeasurements = 50,
                                                 .idxWithDiffMeasurement = 25,
                                                 .metaValueType = boost::none});
    std::vector<size_t> numMeasurementsInWriteBatchInMiddle{25, 25};

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithTimeForwardInMiddle,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchInMiddle,
        /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketHandlesRolloverSizeWithMetaField) {
    // The last measurement will exceed the size that the bucket can store. We will trigger kSize,
    // so the measurement will be in a different bucket.
    std::vector<BSONObj> batchOfMeasurementsWithSize =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSize});
    std::vector<size_t> numMeasurementsInWriteBatch{124, 1};
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithSize,
                                                         currBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketHandlesRolloverSizeWithoutMetaField) {
    // The last measurement will exceed the size that the bucket can store. We will trigger kSize,
    // so the measurement will be in a different bucket.
    std::vector<BSONObj> batchOfMeasurementsWithSize = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kSize, .metaValueType = boost::none});
    std::vector<size_t> numMeasurementsInWriteBatch{124, 1};
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  batchOfMeasurementsWithSize,
                                                                  currBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithSize,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketHandlesRolloverCachePressureWithMetaField) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;

    // The last measurement will exceed the size that the bucket can store. Coupled with the
    // lowered cache size, we will trigger kCachePressure, so the measurement will be in a
    // different bucket.
    std::vector<BSONObj> batchOfMeasurementsWithCachePressure =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kCachePressure});
    std::vector<size_t> numMeasurementsInWriteBatch{2, 2};
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithCachePressure,
                                                         currBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1);

    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketHandlesRolloverCachePressureWithoutMetaField) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;

    // The last measurement will exceed the size that the bucket can store. Coupled with the
    // lowered cache size, we will trigger kCachePressure, so the measurement will be in a
    // different bucket.
    std::vector<size_t> numMeasurementsInWriteBatch{3, 1};
    std::vector<size_t> currBatchedInsertContextsIndex{0, 0};
    std::vector<BSONObj> batchOfMeasurementsWithCachePressure =
        _generateMeasurementsWithRolloverReason(
            {.reason = RolloverReason::kCachePressure, .metaValueType = boost::none});

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithCachePressure,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithCachePressure,
        currBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);

    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketHandlesRolloverMixed) {
    auto batchOfMeasurementsWithCount = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(2 * gTimeseriesBucketMaxCount),
         .timeValue = Date_t::now()});

    auto batchOfMeasurementsWithSchemaChange =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSchemaChange,
                                                 .numMeasurements = 50,
                                                 .idxWithDiffMeasurement = 25,
                                                 .timeValue = Date_t::now() + Seconds(1)});

    // Generating measurements with kSchema change will require us to add an additional
    // Seconds(1) to all subsequent measurement vectors because we ensure the measurements with
    // schema change are at the end of the measurements vector by adding Seconds(1) to the time
    // field of those measurements.
    std::vector<BSONObj> batchOfMeasurements = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .timeValue = Date_t::now() + Seconds(3)});

    std::vector<BSONObj> mixedRolloverReasonsMeasurements =
        _getFlattenedVector(std::vector<std::vector<BSONObj>>({batchOfMeasurementsWithCount,
                                                               batchOfMeasurementsWithSchemaChange,
                                                               batchOfMeasurements}));
    EXPECT_EQ(mixedRolloverReasonsMeasurements.size(),
              batchOfMeasurementsWithCount.size() + batchOfMeasurementsWithSchemaChange.size() +
                  batchOfMeasurements.size());

    std::vector<size_t> numWriteBatches{5};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0, 0, 0, 0};

    // We first fill up two buckets with gTimeseriesBucketMaxCount measurements due to the
    // batchOfMeasurementsWithCount.
    // We then fill up a third bucket with 25 measurements before encountering a
    // kSchemaChange in batchOfMeasurementsWithSchemaChange.
    // We then fill up a fourth bucket with the rest of the 25 measurements from
    // batchOfMeasurementsWithSchemaChange and the measurements from batchOfMeasurements.
    // Because batchOfMeasurements has gTimeseriesBucketMaxCount measurements, we write
    // gTimeseriesBucketMaxCount - 25 measurements before rolling over due to count and opening
    // a fifth bucket to insert the last 25 measurements.
    //
    // Note that the testing behavior is a bit different from stageInsertBatch (in
    // _testStageInsertBatchIntoEligibleBucket, as soon as we encounter a RolloverReason, we
    // rollover) and we would expect the third bucket to be reopened and written to with the
    // last 25 measurements in batchOfMeasurements in stageInsertBatch.
    std::vector<size_t> numMeasurementsInWriteBatch{static_cast<size_t>(gTimeseriesBucketMaxCount),
                                                    static_cast<size_t>(gTimeseriesBucketMaxCount),
                                                    25,
                                                    static_cast<size_t>(gTimeseriesBucketMaxCount),
                                                    25};

    // Test in a collection without a meta field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  mixedRolloverReasonsMeasurements,
                                                                  curBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1);

    // Test in a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         mixedRolloverReasonsMeasurements,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketHandlesRolloverMixedWithNoMeta) {
    auto batchOfMeasurementsWithSize =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSize,
                                                 .timeValue = Date_t::now(),
                                                 .metaValueType = boost::none});

    std::vector<BSONObj> batchOfMeasurements =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kNone,
                                                 .numMeasurements = 50,
                                                 .timeValue = Date_t::now() + Seconds(1),
                                                 .metaValueType = boost::none});

    auto batchOfMeasurementsWithTimeForward =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kTimeForward,
                                                 .idxWithDiffMeasurement = 1,
                                                 .timeValue = Date_t::now() + Seconds(2),
                                                 .metaValueType = boost::none});

    std::vector<BSONObj> mixedRolloverReasonsMeasurements =
        _getFlattenedVector(std::vector<std::vector<BSONObj>>{
            batchOfMeasurementsWithSize, batchOfMeasurements, batchOfMeasurementsWithTimeForward});
    EXPECT_EQ(mixedRolloverReasonsMeasurements.size(),
              batchOfMeasurementsWithSize.size() + batchOfMeasurements.size() +
                  batchOfMeasurementsWithTimeForward.size());

    std::vector<size_t> numWriteBatches{3};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0, 0};

    // We will insert the first 124 measurements from batchOfMeasurementsWithSize into our first
    // bucket until we encounter the last measurement making us rollover due to size.
    // We write this last measurement from batchOfMeasurementsWithSize into the second bucket,
    // and then write all of the measurements from batchOfMeasurements into the second bucket.
    // We then insert the first measurement from batchOfMeasurementsWithTimeForward into the
    // second bucket. We then encounter kTimeForward and create a third bucket to write the
    // remaining gTimeseriesBucketMaxCount - 1 measurements from
    // batchOfMeasurementsWithTimeForward.
    std::vector<size_t> numMeasurementsInWriteBatch{
        124, 52, static_cast<size_t>(gTimeseriesBucketMaxCount - 1)};

    // Test in collection without a meta field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  mixedRolloverReasonsMeasurements,
                                                                  curBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1);

    // Test in collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        mixedRolloverReasonsMeasurements,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleBucketHandlesRolloverMixedWithCachePressure) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;

    auto batchOfMeasurementsWithSchemaChange =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSchemaChange,
                                                 .numMeasurements = 10,
                                                 .idxWithDiffMeasurement = 1,
                                                 .timeValue = Date_t::now()});

    // Generating measurements with kSchema change will require us to add an additional
    // Seconds(1) to all subsequent measurement vectors because we ensure the measurements with
    // schema change are at the end of the measurements vector by adding Seconds(1) to the time
    // field of those measurements.
    auto batchOfMeasurementsWithCachePressure = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kCachePressure, .timeValue = Date_t::now() + Seconds(2)});

    auto batchOfMeasurements =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kNone,
                                                 .numMeasurements = 10,
                                                 .timeValue = Date_t::now() + Seconds(3)});

    std::vector<BSONObj> mixedRolloverReasonsMeasurements =
        _getFlattenedVector(std::vector<std::vector<BSONObj>>{batchOfMeasurementsWithSchemaChange,
                                                              batchOfMeasurementsWithCachePressure,
                                                              batchOfMeasurements});
    EXPECT_EQ(mixedRolloverReasonsMeasurements.size(),
              batchOfMeasurementsWithSchemaChange.size() +
                  batchOfMeasurementsWithCachePressure.size() + batchOfMeasurements.size());

    std::vector<size_t> numWriteBatches{3};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0, 0};

    // The first bucket will consist of one  measurement from
    // batchOfMeasurementsWithSchemaChange. We will then rollover due to kSchemaChange. The
    // second bucket will consist of the remaining 9 measurements from
    // batchOfMeasurementsWithSchemaChange. We will then insert two measurements from
    // batchOfMeasurementsWithCachePressure into the second bucket and will rollover due to
    // kCachePressure.
    // We will insert the last two measurements from batchOfMeasurementsWithCachePressure into a
    // third bucket. Finally, we insert all 10 measurements from batchOfMeasurements into the
    // third bucket.
    std::vector<size_t> numMeasurementsInWriteBatch{1, 11, 12};

    // Test in collection without a meta field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  mixedRolloverReasonsMeasurements,
                                                                  curBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1);

    // Test in collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         mixedRolloverReasonsMeasurements,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1);


    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(BucketCatalogTest, BucketMetadataNormalization) {
    _testBucketMetadataFieldOrdering(BSON("a" << 1 << "b" << 1), BSON("a" << 1 << "b" << 1));
    _testBucketMetadataFieldOrdering(BSON("b" << 1 << "a" << 1), BSON("a" << 1 << "b" << 1));
    _testBucketMetadataFieldOrdering(BSON("nested" << BSON("a" << 1 << "b" << 1)),
                                     BSON("nested" << BSON("a" << 1 << "b" << 1)));
    _testBucketMetadataFieldOrdering(BSON("nested" << BSON("b" << 1 << "a" << 1)),
                                     BSON("nested" << BSON("a" << 1 << "b" << 1)));
}


TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketFillsUpSingleBucketWithMetaField) {
    std::vector<BSONObj> batchOfMeasurementsTimeseriesBucketMaxCount =
        _generateMeasurementsWithRolloverReason(
            {.reason = RolloverReason::kNone,
             .numMeasurements = static_cast<size_t>(gTimeseriesBucketMaxCount - 1)});
    std::vector<size_t> curBatchedInsertContextsIndex{0};
    std::vector<size_t> numMeasurementsInWriteBatch{
        static_cast<size_t>(gTimeseriesBucketMaxCount - 1)};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.push_back(std::make_pair(measurement1Vec, RolloverReason::kNone));
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);

    // Inserting a batch of measurements with meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsTimeseriesBucketMaxCount,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1,
        buckets);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketFillsUpSingleBucketWithoutMeta) {
    std::vector<BSONObj> batchOfMeasurementsOne = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .numMeasurements = 1, .metaValueType = boost::none});
    std::vector<size_t> curBatchedInsertContextsIndex{0};
    std::vector<size_t> numMeasurementsInWriteBatch{1};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.push_back(
        std::make_pair(measurementTimeseriesBucketMaxCountMinus1Vec, RolloverReason::kNone));
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_nsNoMeta, _uuidNoMeta, measurementsAndRolloverReason);

    // Inserting a batch of measurements without meta field values into a collection without a
    // meta field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  batchOfMeasurementsOne,
                                                                  curBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1,
                                                                  buckets);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    buckets = _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsOne,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1,
        buckets);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesCountWithMetaField) {
    std::vector<BSONObj> batchOfMeasurementsWithCount = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(2 * gTimeseriesBucketMaxCount)});
    std::vector<size_t> numMeasurementsInWriteBatch{
        static_cast<size_t>(gTimeseriesBucketMaxCount - 1),
        static_cast<size_t>(gTimeseriesBucketMaxCount - 2),
        3};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0, 0};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(measurement1Vec, RolloverReason::kSchemaChange),
         std::make_pair(measurement2Vec, RolloverReason::kSchemaChange),
         std::make_pair(measurement5Vec, RolloverReason::kSchemaChange)});
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);

    // Inserting a batch of measurements with meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithCount,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1,
                                                         buckets);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesCountWithoutMetaField) {
    std::vector<BSONObj> batchOfMeasurementsWithCount = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kCount,
         .numMeasurements = static_cast<size_t>(gTimeseriesBucketMaxCount + 1),
         .metaValueType = boost::none});
    std::vector<size_t> numMeasurementsInWriteBatch{
        0, static_cast<size_t>(gTimeseriesBucketMaxCount - 5), 6};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0, 0};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(measurementTimeseriesBucketMaxCountVec, RolloverReason::kCount),
         std::make_pair(measurement5Vec, RolloverReason::kSchemaChange),
         std::make_pair(measurement1Vec, RolloverReason::kSchemaChange)});
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_nsNoMeta, _uuidNoMeta, measurementsAndRolloverReason);

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  batchOfMeasurementsWithCount,
                                                                  curBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1,
                                                                  buckets);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    buckets = _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithCount,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1,
        buckets);
}

TEST_F(BucketCatalogTest,
       StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesTimeForwardWithMetaField) {
    // The last measurement in batchOfMeasurementsWithTimeForwardAtEnd will have a timestamp outside
    // of the bucket range encompassing the previous measurements, which means that this
    // measurement will be in a different bucket.
    std::vector<BSONObj> batchOfMeasurementsWithTimeForwardAtEnd =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kTimeForward,
                                                 .numMeasurements = 12,
                                                 .idxWithDiffMeasurement = 11,
                                                 .timeValue = Date_t::fromMillisSinceEpoch(100)});
    std::vector<size_t> numMeasurementsInWriteBatch{1, 10, 1};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0, 0};

    auto nonTimeForwardBucketVec1 = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone,
         .numMeasurements = static_cast<size_t>(gTimeseriesBucketMaxCount - 1),
         .timeValue = (Date_t::fromMillisSinceEpoch(100))});
    auto nonTimeForwardBucketVec2 =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kNone,
                                                 .numMeasurements = 5,
                                                 .timeValue = (Date_t::fromMillisSinceEpoch(100))});
    auto timeForwardBucketVec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone,
         .numMeasurements = 1,
         .timeValue = (Date_t::fromMillisSinceEpoch(100) + Hours(2))});

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(nonTimeForwardBucketVec1, RolloverReason::kSchemaChange),
         std::make_pair(nonTimeForwardBucketVec2, RolloverReason::kSchemaChange),
         std::make_pair(timeForwardBucketVec, RolloverReason::kSchemaChange)});
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);

    // Inserting a batch of measurements with meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithTimeForwardAtEnd,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1,
                                                         buckets);
}

TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesTimeForwardWithoutMetaField) {
    // Max bucket size with measurements[1:gTimeseriesBucketMaxCount] having kTimeForward.
    auto batchOfMeasurementsWithTimeForwardAfterFirstMeasurement =
        _generateMeasurementsWithRolloverReason(
            {.reason = RolloverReason::kTimeForward,
             .numMeasurements = static_cast<size_t>(gTimeseriesBucketMaxCount),
             .idxWithDiffMeasurement = 1,
             .timeValue = Date_t::fromMillisSinceEpoch(100),
             .metaValueType = boost::none});
    std::vector<size_t> numMeasurementsInWriteBatchAfterFirstMeasurement{
        1, static_cast<size_t>(gTimeseriesBucketMaxCount - 1)};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};

    auto nonTimeForwardBucketVec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone,
         .numMeasurements = static_cast<size_t>(gTimeseriesBucketMaxCount - 1),
         .timeValue = (Date_t::fromMillisSinceEpoch(100))});
    auto timeForwardBucketVec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone,
         .numMeasurements = 1,
         .timeValue = (Date_t::fromMillisSinceEpoch(100) + Hours(2))});
    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(nonTimeForwardBucketVec, RolloverReason::kSchemaChange),
         std::make_pair(timeForwardBucketVec, RolloverReason::kSchemaChange)});
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_nsNoMeta, _uuidNoMeta, measurementsAndRolloverReason);

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithTimeForwardAfterFirstMeasurement,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchAfterFirstMeasurement,
        /*numBatchedInsertContexts=*/1,
        buckets);

    // 50 measurements with measurements[25:50] having kTimeForward.
    std::vector<size_t> numMeasurementsInWriteBatchInMiddle{25, 25};
    auto batchOfMeasurementsWithTimeForwardInMiddle =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kTimeForward,
                                                 .numMeasurements = 50,
                                                 .idxWithDiffMeasurement = 25,
                                                 .timeValue = Date_t::fromMillisSinceEpoch(100),
                                                 .metaValueType = boost::none});

    nonTimeForwardBucketVec =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kNone,
                                                 .numMeasurements = 50,
                                                 .timeValue = (Date_t::fromMillisSinceEpoch(100))});
    timeForwardBucketVec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone,
         .numMeasurements = static_cast<size_t>(gTimeseriesBucketMaxCount - 50),
         .timeValue = (Date_t::fromMillisSinceEpoch(100) + Hours(2))});
    measurementsAndRolloverReason.clear();
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(nonTimeForwardBucketVec, RolloverReason::kSchemaChange),
         std::make_pair(timeForwardBucketVec, RolloverReason::kSchemaChange)});
    buckets = _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithTimeForwardInMiddle,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchInMiddle,
        /*numBatchedInsertContexts=*/1,
        buckets);
}

TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesRolloverSchemaChangeWithMetaField) {
    Date_t timeValue = Date_t::now();
    // Max bucket size with only the last measurement having kSchemaChange.
    auto batchOfMeasurementsWithSchemaChangeAtEnd = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kSchemaChange, .timeValue = timeValue});

    // The last measurement in batchOfMeasurementsWithSchemaChangeAtEnd will have a int rather
    // than a string for field "deathGrips", which means this measurement will be in a different
    // bucket.
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};
    std::vector<size_t> numMeasurementsInWriteBatchAtEnd{
        static_cast<size_t>(gTimeseriesBucketMaxCount - 1), 1};

    auto nonSchemaChangeBucketVec = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kNone, .numMeasurements = 1, .timeValue = timeValue});
    std::vector<BSONObj> schemaChangeVec;
    for (size_t i = 0; i < static_cast<size_t>(gTimeseriesBucketMaxCount - 2); i++) {
        schemaChangeVec.emplace_back(
            BSON(_timeField << timeValue << _metaField << _metaValue << "deathGrips" << 100));
    }
    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(nonSchemaChangeBucketVec, RolloverReason::kSchemaChange),
         std::make_pair(schemaChangeVec, RolloverReason::kSchemaChange)});
    [[maybe_unused]] absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithSchemaChangeAtEnd,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatchAtEnd,
                                                         /*numBatchedInsertContexts=*/1,
                                                         buckets);
}

TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesRolloverSchemaChangeWithoutMetaField) {
    Date_t timeValue = Date_t::now();
    // The first measurement in batchOfMeasurementsWithSchemaChangeAtEnd will have a int rather
    // than a string for field "deathGrips", which means this measurement will be in a different
    // bucket.
    // Max bucket size with measurements[1:gTimeseriesBucketMaxCount] having kSchemaChange.
    auto batchOfMeasurementsWithSchemaChangeAfterFirstMeasurement =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSchemaChange,
                                                 .idxWithDiffMeasurement = 1,
                                                 .timeValue = timeValue,
                                                 .metaValueType = boost::none});


    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};
    std::vector<size_t> numMeasurementsInWriteBatchAfterFirstMeasurement{
        1, static_cast<size_t>(gTimeseriesBucketMaxCount - 1)};

    auto nonSchemaChangeBucketVec =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kNone,
                                                 .numMeasurements = 50,
                                                 .timeValue = timeValue,
                                                 .metaValueType = boost::none});
    std::vector<BSONObj> schemaChangeVec{BSON(_timeField << timeValue << "deathGrips" << 100)};
    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;

    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(nonSchemaChangeBucketVec, RolloverReason::kSchemaChange),
         std::make_pair(schemaChangeVec, RolloverReason::kSchemaChange)});
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_nsNoMeta, _uuidNoMeta, measurementsAndRolloverReason);

    // Inserting a batch of measurements without meta field values into a collection without a
    // meta field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithSchemaChangeAfterFirstMeasurement,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchAfterFirstMeasurement,
        /*numBatchedInsertContexts=*/1);
    // 50 measurements with measurements [25:50] having kSchemaChange.
    auto batchOfMeasurementsWithTimeForwardInMiddle =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSchemaChange,
                                                 .numMeasurements = 50,
                                                 .idxWithDiffMeasurement = 25,
                                                 .metaValueType = boost::none});

    schemaChangeVec.clear();
    for (size_t i = 0; i < static_cast<size_t>(gTimeseriesBucketMaxCount - 25); i++) {
        schemaChangeVec.emplace_back(BSON(_timeField << timeValue << "deathGrips" << 100));
    }
    measurementsAndRolloverReason.clear();
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(nonSchemaChangeBucketVec, RolloverReason::kSchemaChange),
         std::make_pair(schemaChangeVec, RolloverReason::kSchemaChange)});
    buckets = _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);
    std::vector<size_t> numMeasurementsInWriteBatchInMiddle{25, 25};

    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithTimeForwardInMiddle,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatchInMiddle,
        /*numBatchedInsertContexts=*/1,
        buckets);
}

TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesRolloverSizeWithMetaField) {
    // The last measurement will exceed the size that the bucket can store. We will trigger kSize,
    // so the measurement will be in a different bucket.
    std::vector<BSONObj> batchOfMeasurementsWithSize =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kSize});
    std::vector<size_t> numMeasurementsInWriteBatch{124, 1};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(measurement4Vec, RolloverReason::kSchemaChange),
         std::make_pair(measurement1Vec, RolloverReason::kSchemaChange)});
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);

    // Inserting a batch of measurements with meta field values into a collection with a meta field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithSize,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1,
                                                         buckets);
}

TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesRolloverSizeWithoutMetaField) {
    // The last measurement will exceed the size that the bucket can store. We will trigger kSize,
    // so the measurement will be in a different bucket.
    std::vector<BSONObj> batchOfMeasurementsWithSize = _generateMeasurementsWithRolloverReason(
        {.reason = RolloverReason::kSize, .metaValueType = boost::none});
    std::vector<size_t> numMeasurementsInWriteBatch{124, 1};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {std::make_pair(measurement2Vec, RolloverReason::kSchemaChange),
         std::make_pair(measurement5Vec, RolloverReason::kSchemaChange)});
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_nsNoMeta, _uuidNoMeta, measurementsAndRolloverReason);

    // Inserting a batch of measurements without meta field values into a collection without a
    // meta field
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(_nsNoMeta,
                                                                  _uuidNoMeta,
                                                                  batchOfMeasurementsWithSize,
                                                                  curBatchedInsertContextsIndex,
                                                                  numMeasurementsInWriteBatch,
                                                                  /*numBatchedInsertContexts=*/1,
                                                                  buckets);

    buckets = _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);
    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithSize,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1,
        buckets);
}

TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesRolloverCachePressureWithMetaField) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;

    //  We will trigger kCachePressure due to the size of the measurements stored and the lowered
    //  storageCacheSizeBytes.
    std::vector<BSONObj> batchOfMeasurementsWithCachePressure =
        _generateMeasurementsWithRolloverReason({.reason = RolloverReason::kCachePressure});
    std::vector<size_t> numMeasurementsInWriteBatch{2, 2};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {
            std::make_pair(measurement1Vec, RolloverReason::kSchemaChange),
            std::make_pair(measurement1Vec, RolloverReason::kSchemaChange),
        });
    absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);

    // Inserting a batch of measurements with meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithMetaField(_ns1,
                                                         _uuid1,
                                                         batchOfMeasurementsWithCachePressure,
                                                         curBatchedInsertContextsIndex,
                                                         numMeasurementsInWriteBatch,
                                                         /*numBatchedInsertContexts=*/1,
                                                         buckets);

    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(
    BucketCatalogTest,
    StageInsertBatchIntoEligibleBucketWithPartiallyFilledBucketHandlesRolloverCachePressureWithoutMetaField) {
    // Artificially lower _storageCacheSizeBytes so we can simulate kCachePressure.
    _storageCacheSizeBytes = kLimitedStorageCacheSizeBytes;

    // We will trigger kCachePressure due to the size of the measurements stored and the lowered
    // storageCacheSizeBytes.
    std::vector<BSONObj> batchOfMeasurementsWithCachePressure =
        _generateMeasurementsWithRolloverReason(
            {.reason = RolloverReason::kCachePressure, .metaValueType = boost::none});
    std::vector<size_t> numMeasurementsInWriteBatch{2, 2};
    std::vector<size_t> curBatchedInsertContextsIndex{0, 0};

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> measurementsAndRolloverReason;
    measurementsAndRolloverReason.insert(
        measurementsAndRolloverReason.end(),
        {
            std::make_pair(measurement1Vec, RolloverReason::kSchemaChange),
            std::make_pair(measurement1Vec, RolloverReason::kSchemaChange),
        });
    [[maybe_unused]] absl::InlinedVector<Bucket*, 8> buckets =
        _generateBucketsWithMeasurements(_nsNoMeta, _uuidNoMeta, measurementsAndRolloverReason);

    // Inserting a batch of measurements without meta field values into a collection without a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketInCollWithoutMetaField(
        _nsNoMeta,
        _uuidNoMeta,
        batchOfMeasurementsWithCachePressure,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1,
        buckets);

    buckets = _generateBucketsWithMeasurements(_ns1, _uuid1, measurementsAndRolloverReason);
    // Inserting a batch of measurements without meta field values into a collection with a meta
    // field.
    _testStageInsertBatchIntoEligibleBucketWithoutMetaFieldInCollWithMetaField(
        _ns1,
        _uuid1,
        batchOfMeasurementsWithCachePressure,
        curBatchedInsertContextsIndex,
        numMeasurementsInWriteBatch,
        /*numBatchedInsertContexts=*/1,
        buckets);

    // Reset _storageCacheSizeBytes back to a representative value.
    _storageCacheSizeBytes = kDefaultStorageCacheSizeBytes;
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleMetaSortedBucketSameWindow) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    const std::vector<BSONObj> measurements{
        BSON(_timeField << windowStart << _metaField << _metaValue << "v" << 1),
        BSON(_timeField << (windowStart + Minutes{10}) << _metaField << _metaValue << "v" << 2),
        BSON(_timeField << (windowStart + Minutes{59}) << _metaField << _metaValue << "v" << 3),
    };

    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = buildBatchedInsertContexts(*_bucketCatalog,
                                                            _uuid1,
                                                            tsOptions,
                                                            measurements,
                                                            /*startIndex=*/0,
                                                            measurements.size(),
                                                            /*indices=*/{},
                                                            errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(batchedInsertContexts.size(), 1U);

    auto& batch = batchedInsertContexts[0];
    const auto [timePartition, timeIndex] = storage::getTimePartitionAndIndex(windowStart);
    const PartitionedId partitionedId(
        _uuid1,
        storage::PartitionedBucketId(timePartition, batch.key.signature(), timeIndex, 0),
        batch.key.signature());
    MetaSortedBucket bucket(_bucketCatalog->trackingContexts,
                            partitionedId,
                            batch.key,
                            tsOptions.getTimeField(),
                            windowStart,
                            _bucketCatalog->bucketStateRegistry);

    size_t curPosition = 0;
    auto writeBatch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                                   _opCtx->getOpID(),
                                                                   _getCollator(_ns1),
                                                                   batch,
                                                                   WithLock::withoutLock(),
                                                                   _storageCacheSizeBytes,
                                                                   bucket,
                                                                   curPosition);

    ASSERT_TRUE(writeBatch);
    EXPECT_EQ(writeBatch->partitionedId, partitionedId);
    EXPECT_EQ(curPosition, measurements.size());
    EXPECT_EQ(bucket.numMeasurements, measurements.size());
    EXPECT_EQ(writeBatch->measurements.size(), measurements.size());
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kNone);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleMetaSortedBucketFixedWindowRollover) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t window10Start = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    // 10:59 and 11:00 are only 1 minute apart, but cross the fixed 1-hour window boundary.
    const Date_t beforeBoundary = window10Start + Minutes{59};
    const Date_t afterBoundary = window10Start + Hours{1};
    const std::vector<BSONObj> forwardMeasurements{
        BSON(_timeField << beforeBoundary << _metaField << _metaValue << "v" << 1),
        BSON(_timeField << afterBoundary << _metaField << _metaValue << "v" << 2),
    };

    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto forwardContexts = buildBatchedInsertContexts(*_bucketCatalog,
                                                      _uuid1,
                                                      tsOptions,
                                                      forwardMeasurements,
                                                      /*startIndex=*/0,
                                                      forwardMeasurements.size(),
                                                      /*indices=*/{},
                                                      errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(forwardContexts.size(), 1U);

    auto& forwardBatch = forwardContexts[0];
    const auto [timePartition, timeIndex] = storage::getTimePartitionAndIndex(beforeBoundary);
    const PartitionedId partitionedId(
        _uuid1,
        storage::PartitionedBucketId(timePartition, forwardBatch.key.signature(), timeIndex, 0),
        forwardBatch.key.signature());
    MetaSortedBucket bucket(_bucketCatalog->trackingContexts,
                            partitionedId,
                            forwardBatch.key,
                            tsOptions.getTimeField(),
                            window10Start,
                            _bucketCatalog->bucketStateRegistry);

    size_t curPosition = 0;
    auto writeBatch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                                   _opCtx->getOpID(),
                                                                   _getCollator(_ns1),
                                                                   forwardBatch,
                                                                   WithLock::withoutLock(),
                                                                   _storageCacheSizeBytes,
                                                                   bucket,
                                                                   curPosition);

    ASSERT_TRUE(writeBatch);
    EXPECT_EQ(curPosition, 1U);
    EXPECT_EQ(bucket.numMeasurements, 1U);
    EXPECT_EQ(writeBatch->measurements.size(), 1U);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kTimeForward);

    // A measurement in an earlier window should trigger kTimeBackward without staging anything.
    bucket.rolloverReason = RolloverReason::kNone;
    const Date_t earlierWindow = window10Start - Minutes{1};
    const std::vector<BSONObj> backwardMeasurements{
        BSON(_timeField << earlierWindow << _metaField << _metaValue << "v" << 3),
    };
    auto backwardContexts = buildBatchedInsertContexts(*_bucketCatalog,
                                                       _uuid1,
                                                       tsOptions,
                                                       backwardMeasurements,
                                                       /*startIndex=*/0,
                                                       backwardMeasurements.size(),
                                                       /*indices=*/{},
                                                       errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(backwardContexts.size(), 1U);

    size_t backwardPosition = 0;
    auto backwardWriteBatch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                                           _opCtx->getOpID(),
                                                                           _getCollator(_ns1),
                                                                           backwardContexts[0],
                                                                           WithLock::withoutLock(),
                                                                           _storageCacheSizeBytes,
                                                                           bucket,
                                                                           backwardPosition);

    EXPECT_FALSE(backwardWriteBatch);
    EXPECT_EQ(backwardPosition, 0U);
    EXPECT_EQ(bucket.numMeasurements, 1U);
    EXPECT_EQ(bucket.rolloverReason, RolloverReason::kTimeBackward);
}

TEST_F(BucketCatalogTest, StageInsertBatchIntoEligibleMetaSortedBucketNonTimeRollover) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    const auto [timePartition, timeIndex] = storage::getTimePartitionAndIndex(windowStart);

    // Schema change within the same window triggers kSchemaChange.
    {
        const std::vector<BSONObj> measurements{
            BSON(_timeField << windowStart << _metaField << _metaValue << "v" << 1),
            BSON(_timeField << windowStart << _metaField << _metaValue << "v" << 2),
            BSON(_timeField << windowStart << _metaField << _metaValue << "v" << "str"),
        };
        std::vector<WriteStageErrorAndIndex> errorsAndIndices;
        auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                                   _uuid1,
                                                   tsOptions,
                                                   measurements,
                                                   /*startIndex=*/0,
                                                   measurements.size(),
                                                   /*indices=*/{},
                                                   errorsAndIndices);
        ASSERT_TRUE(errorsAndIndices.empty());
        ASSERT_EQ(contexts.size(), 1U);

        auto& batch = contexts[0];
        const PartitionedId partitionedId(
            _uuid1,
            storage::PartitionedBucketId(timePartition, batch.key.signature(), timeIndex, 0),
            batch.key.signature());
        MetaSortedBucket bucket(_bucketCatalog->trackingContexts,
                                partitionedId,
                                batch.key,
                                tsOptions.getTimeField(),
                                windowStart,
                                _bucketCatalog->bucketStateRegistry);

        size_t curPosition = 0;
        auto writeBatch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                                       _opCtx->getOpID(),
                                                                       _getCollator(_ns1),
                                                                       batch,
                                                                       WithLock::withoutLock(),
                                                                       _storageCacheSizeBytes,
                                                                       bucket,
                                                                       curPosition);

        ASSERT_TRUE(writeBatch);
        EXPECT_EQ(curPosition, 2U);
        EXPECT_EQ(bucket.numMeasurements, 2U);
        EXPECT_EQ(bucket.rolloverReason, RolloverReason::kSchemaChange);
    }

    // Exceeding gTimeseriesBucketMaxCount within the same window triggers kCount.
    {
        const size_t maxCount = static_cast<size_t>(gTimeseriesBucketMaxCount);
        std::vector<BSONObj> measurements;
        measurements.reserve(maxCount + 1);
        for (size_t i = 0; i < maxCount + 1; ++i) {
            measurements.push_back(
                BSON(_timeField << windowStart << _metaField << _metaValue << "v" << 1));
        }

        std::vector<WriteStageErrorAndIndex> errorsAndIndices;
        auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                                   _uuid1,
                                                   tsOptions,
                                                   measurements,
                                                   /*startIndex=*/0,
                                                   measurements.size(),
                                                   /*indices=*/{},
                                                   errorsAndIndices);
        ASSERT_TRUE(errorsAndIndices.empty());
        ASSERT_EQ(contexts.size(), 1U);

        auto& batch = contexts[0];
        const PartitionedId partitionedId(
            _uuid1,
            storage::PartitionedBucketId(timePartition, batch.key.signature(), timeIndex, 1),
            batch.key.signature());
        MetaSortedBucket bucket(_bucketCatalog->trackingContexts,
                                partitionedId,
                                batch.key,
                                tsOptions.getTimeField(),
                                windowStart,
                                _bucketCatalog->bucketStateRegistry);

        size_t curPosition = 0;
        auto writeBatch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                                       _opCtx->getOpID(),
                                                                       _getCollator(_ns1),
                                                                       batch,
                                                                       WithLock::withoutLock(),
                                                                       _storageCacheSizeBytes,
                                                                       bucket,
                                                                       curPosition);

        ASSERT_TRUE(writeBatch);
        EXPECT_EQ(curPosition, maxCount);
        EXPECT_EQ(bucket.numMeasurements, maxCount);
        EXPECT_EQ(bucket.rolloverReason, RolloverReason::kCount);
    }
}

// Builds the BatchedInsertContext for a single measurement at 'time' with the given meta value.
// The context holds a reference to the timeseries options, so the macro keeps them alive in
// NAME##Options.
// Returned by value; the contexts keep stripe/key/stats needed by the meta-sorted staging calls.
#define META_SORTED_TEST_CTX(NAME, NS, TIME, META)                              \
    std::vector<WriteStageErrorAndIndex> NAME##Errors;                          \
    const auto NAME##Options = _getTimeseriesOptions(NS);                       \
    const std::vector<BSONObj> NAME##Measurements{                              \
        BSON(_timeField << (TIME) << _metaField << (META) << "v" << 1)};        \
    auto NAME##Contexts = buildBatchedInsertContexts(*_bucketCatalog,           \
                                                     _uuid1,                    \
                                                     NAME##Options,             \
                                                     NAME##Measurements,        \
                                                     /*startIndex=*/0,          \
                                                     NAME##Measurements.size(), \
                                                     /*indices=*/{},            \
                                                     NAME##Errors);             \
    ASSERT_TRUE(NAME##Errors.empty());                                          \
    ASSERT_EQ(NAME##Contexts.size(), 1U);                                       \
    auto& NAME = NAME##Contexts[0];                                             \
    [[maybe_unused]] auto& NAME##Stripe = *_bucketCatalog->stripes[NAME.stripeNumber];

TEST_F(BucketCatalogTest, AllocateMetaSortedBucketRegistersInCatalog) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart + Minutes{5}, _metaValue);

    auto& bucket = _allocateMetaSortedBucket(ctx, windowStart + Minutes{5});

    EXPECT_EQ(bucket.minTime, windowStart);
    EXPECT_EQ(bucket.partitionedId.collectionUUID, _uuid1);
    EXPECT_EQ(bucket.partitionedId.id.getCounter(), 0U);
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.contains(bucket.partitionedId));
    ASSERT_TRUE(ctxStripe.openMetaSortedBucketsByKey.contains(ctx.key));
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsByKey.at(ctx.key).contains(&bucket));

    // The bucket is tracked in the state registry and is eligible for inserts.
    auto state = materializeAndGetBucketState(_bucketCatalog->bucketStateRegistry, &bucket);
    ASSERT_TRUE(state.has_value());
    EXPECT_FALSE(conflictsWithInsertions(*state));

    // The regular bucket maps (the feature-flag-off path) are untouched.
    EXPECT_TRUE(ctxStripe.openBucketsById.empty());
    EXPECT_TRUE(ctxStripe.openBucketsByKey.empty());
    EXPECT_TRUE(ctxStripe.idleBuckets.empty());
}

TEST_F(BucketCatalogTest, AllocateMetaSortedBucketSameWindowGetsDistinctIds) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& first = _allocateMetaSortedBucket(ctx, windowStart);
    auto& second = _allocateMetaSortedBucket(ctx, windowStart);

    EXPECT_NE(&first, &second);
    EXPECT_NE(first.partitionedId, second.partitionedId);
    EXPECT_EQ(second.partitionedId.id.getCounter(), first.partitionedId.id.getCounter() + 1);
    // Each bucket is tracked separately in the state registry.
    EXPECT_NE(first.bucketId, second.bucketId);
    EXPECT_TRUE(materializeAndGetBucketState(_bucketCatalog->bucketStateRegistry, &first));
    EXPECT_TRUE(materializeAndGetBucketState(_bucketCatalog->bucketStateRegistry, &second));
    EXPECT_EQ(internal::findOpenBuckets(
                  internal::MetaSortedTag{}, ctxStripe, WithLock::withoutLock(), ctx.key)
                  .size(),
              2U);
}

TEST_F(BucketCatalogTest, AllocateMetaSortedBucketRetriesPastRejectedIds) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto freezeNthNextId = [&](uint32_t n) {
        const auto next = _bucketCatalog->partitionedBucketIdAllocator.allocateBucketId(
            _uuid1, windowStart, ctx.key.metadata.toBSON());
        const storage::PartitionedBucketId id(next.getTimePartition(),
                                              next.getMetaIndex(),
                                              next.getTimeIndex(),
                                              next.getCounter() + n);
        freezeBucket(_bucketCatalog->bucketStateRegistry,
                     toBucketId(PartitionedId{_uuid1, id, ctx.key.signature()}));
        return id;
    };

    // The registry rejects the next two ids, so allocation moves on to the third.
    freezeNthNextId(0);
    freezeNthNextId(1);
    auto& bucket = _allocateMetaSortedBucket(ctx, windowStart);
    EXPECT_EQ(bucket.partitionedId.id.getCounter(), 2U);
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 1U);
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsByKey.at(ctx.key).size(), 1U);
}

TEST_F(BucketCatalogTest, AllocateMetaSortedBucketFailsAfterMaxRetries) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    const auto first = _bucketCatalog->partitionedBucketIdAllocator.allocateBucketId(
        _uuid1, windowStart, ctx.key.metadata.toBSON());
    for (int i = 0; i < gTimeseriesInsertMaxRetriesOnDuplicates.load(); ++i) {
        const storage::PartitionedBucketId id(first.getTimePartition(),
                                              first.getMetaIndex(),
                                              first.getTimeIndex(),
                                              first.getCounter() + i);
        freezeBucket(_bucketCatalog->bucketStateRegistry,
                     toBucketId(PartitionedId{_uuid1, id, ctx.key.signature()}));
    }

    ASSERT_THROWS_CODE(_allocateMetaSortedBucket(ctx, windowStart), DBException, 14092300);
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.empty());
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsByKey.empty());
}

TEST_F(BucketCatalogTest, FindOpenMetaSortedBuckets) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx1, _ns1, windowStart, _metaValue);
    META_SORTED_TEST_CTX(ctx2, _ns1, windowStart, _metaValue2);

    EXPECT_TRUE(internal::findOpenBuckets(
                    internal::MetaSortedTag{}, ctx1Stripe, WithLock::withoutLock(), ctx1.key)
                    .empty());

    auto& bucket = _allocateMetaSortedBucket(ctx1, windowStart);

    auto found = internal::findOpenBuckets(
        internal::MetaSortedTag{}, ctx1Stripe, WithLock::withoutLock(), ctx1.key);
    ASSERT_EQ(found.size(), 1U);
    EXPECT_EQ(found[0], &bucket);
    // A different series does not find it, and regular bucket lookup does not either.
    EXPECT_TRUE(internal::findOpenBuckets(
                    internal::MetaSortedTag{}, ctx2Stripe, WithLock::withoutLock(), ctx2.key)
                    .empty());
    EXPECT_TRUE(internal::findOpenBuckets(ctx1Stripe, WithLock::withoutLock(), ctx1.key).empty());
}

TEST_F(BucketCatalogTest, RemoveMetaSortedBucket) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& first = _allocateMetaSortedBucket(ctx, windowStart);
    auto& second = _allocateMetaSortedBucket(ctx, windowStart);
    const auto firstId = first.partitionedId;
    const auto firstBucketId = first.bucketId;
    const auto secondId = second.partitionedId;

    internal::removeBucket(*_bucketCatalog, ctxStripe, WithLock::withoutLock(), first, ctx.stats);

    // The key's set survives while another bucket remains, and registry state is dropped only for
    // the removed bucket.
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(firstId));
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.contains(secondId));
    ASSERT_TRUE(ctxStripe.openMetaSortedBucketsByKey.contains(ctx.key));
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsByKey.at(ctx.key).size(), 1U);
    EXPECT_FALSE(getBucketState(_bucketCatalog->bucketStateRegistry, firstBucketId));
    EXPECT_TRUE(materializeAndGetBucketState(_bucketCatalog->bucketStateRegistry, &second));

    internal::removeBucket(*_bucketCatalog, ctxStripe, WithLock::withoutLock(), second, ctx.stats);
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.empty());
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsByKey.contains(ctx.key));
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketReusesOpenBucketInWindow) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& first = _getEligibleMetaSortedBucket(ctx, windowStart + Minutes{1});
    EXPECT_EQ(&_getEligibleMetaSortedBucket(ctx, windowStart + Minutes{30}), &first);
    EXPECT_EQ(&_getEligibleMetaSortedBucket(ctx, windowStart + Minutes{59}), &first);
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 1U);

    // A measurement in the next hourly window gets its own bucket; the first stays open.
    auto& next = _getEligibleMetaSortedBucket(ctx, windowStart + Hours{1});
    EXPECT_NE(&next, &first);
    EXPECT_EQ(next.partitionedId.id.getTimeIndex(), first.partitionedId.id.getTimeIndex() + 1);
    EXPECT_EQ(next.minTime, windowStart + Hours{1});
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 2U);
    EXPECT_EQ(&_getEligibleMetaSortedBucket(ctx, windowStart + Minutes{2}), &first);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketSkipsIneligibleBuckets) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    // A bucket marked for rollover is closed and replaced.
    auto& first = _getEligibleMetaSortedBucket(ctx, windowStart);
    const auto firstId = first.partitionedId;
    first.rolloverReason = RolloverReason::kCount;
    auto& second = _getEligibleMetaSortedBucket(ctx, windowStart);
    const auto secondId = second.partitionedId;
    EXPECT_NE(secondId, firstId);
    EXPECT_EQ(secondId.id.getCounter(), 1U);
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(firstId));
    EXPECT_EQ(&_getEligibleMetaSortedBucket(ctx, windowStart), &second);

    // A bucket that the registry reports as cleared is removed and replaced.
    clearBucketState(_bucketCatalog->bucketStateRegistry, second.bucketId);
    auto& third = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_NE(third.partitionedId, secondId);
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(secondId));
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketRollsOverMarkedBuckets) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    // With nothing uncommitted, a marked bucket is removed from the catalog entirely, even when
    // the measurement is for a different window, so that it does not leak.
    auto& idle = _getEligibleMetaSortedBucket(ctx, windowStart);
    const auto idleId = idle.partitionedId;
    const auto idleBucketId = idle.bucketId;
    idle.rolloverReason = RolloverReason::kSize;
    auto& other = _getEligibleMetaSortedBucket(ctx, windowStart + Hours{2});
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(idleId));
    EXPECT_FALSE(getBucketState(_bucketCatalog->bucketStateRegistry, idleBucketId));
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.contains(other.partitionedId));

    // With an outstanding batch, the bucket must stay until the batch finishes. It is only
    // marked, and a new bucket is used for the next measurement.
    auto& busy = _getEligibleMetaSortedBucket(ctx, windowStart);
    size_t curPosition = 0;
    auto writeBatch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                                   _opCtx->getOpID(),
                                                                   _getCollator(_ns1),
                                                                   ctx,
                                                                   WithLock::withoutLock(),
                                                                   _storageCacheSizeBytes,
                                                                   busy,
                                                                   curPosition);
    ASSERT_TRUE(writeBatch);
    ASSERT_FALSE(busy.batches.empty());
    const auto busyId = busy.partitionedId;
    busy.rolloverReason = RolloverReason::kCount;

    auto& replacement = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_NE(replacement.partitionedId, busyId);
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.contains(busyId));
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.at(busyId)->rolloverReason,
              RolloverReason::kCount);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketCleansUpConflictingBucketsInAnyWindow) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& otherWindow = _getEligibleMetaSortedBucket(ctx, windowStart + Hours{3});
    const auto otherWindowId = otherWindow.partitionedId;
    freezeBucket(_bucketCatalog->bucketStateRegistry, otherWindow.bucketId);

    // A measurement for a different window still cleans up the conflicting bucket, as it does for
    // regular buckets.
    auto& bucket = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_NE(bucket.partitionedId, otherWindowId);
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(otherWindowId));
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 1U);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketCleansUpConflictingRolloverMarkedBuckets) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    // A bucket that is both marked for a soft close and in a conflicting state is aborted once,
    // not removed a second time by the rollover.
    auto& marked = _getEligibleMetaSortedBucket(ctx, windowStart);
    const auto markedId = marked.partitionedId;
    marked.rolloverReason = RolloverReason::kTimeForward;
    freezeBucket(_bucketCatalog->bucketStateRegistry, marked.bucketId);

    auto& replacement = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_NE(replacement.partitionedId, markedId);
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(markedId));
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 1U);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketKeepsConflictingBucketWithPreparedBatch) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& busy = _getEligibleMetaSortedBucket(ctx, windowStart);
    const auto busyId = busy.partitionedId;
    const auto busyBucketId = busy.bucketId;
    size_t curPosition = 0;
    auto writeBatch = internal::stageInsertBatchIntoEligibleBucket(*_bucketCatalog,
                                                                   _opCtx->getOpID(),
                                                                   _getCollator(_ns1),
                                                                   ctx,
                                                                   WithLock::withoutLock(),
                                                                   _storageCacheSizeBytes,
                                                                   busy,
                                                                   curPosition);
    ASSERT_TRUE(writeBatch);
    // Prepare the batch by hand: preparing meta-sorted batches is not implemented yet.
    busy.batches.clear();
    busy.preparedBatch = writeBatch;
    freezeBucket(_bucketCatalog->bucketStateRegistry, busyBucketId);

    // The bucket cannot be removed while a batch is prepared, so it stays in the catalog, and a
    // new bucket is used for the next measurement.
    auto& replacement = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_NE(replacement.partitionedId, busyId);
    ASSERT_TRUE(ctxStripe.openMetaSortedBucketsById.contains(busyId));
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.at(busyId)->preparedBatch);

    // Let go of the prepared batch so that the bucket is not left with an outstanding batch.
    ctxStripe.openMetaSortedBucketsById.at(busyId)->preparedBatch.reset();
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketSeparatesSeries) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx1, _ns1, windowStart, _metaValue);
    META_SORTED_TEST_CTX(ctx2, _ns1, windowStart, _metaValue2);

    auto& bucket1 = _getEligibleMetaSortedBucket(ctx1, windowStart);
    auto& bucket2 = _getEligibleMetaSortedBucket(ctx2, windowStart);
    EXPECT_NE(&bucket1, &bucket2);
    EXPECT_NE(bucket1.partitionedId.id.getMetaIndex(), bucket2.partitionedId.id.getMetaIndex());
}

TEST(BucketIdentifiersTest, ToBucketIdEncodesPartitionedId) {
    const auto uuid = UUID::gen();
    const BucketKey::Signature signature = 0xABCD1234;
    const storage::PartitionedBucketId id(/*timePartition=*/1, /*metaIdx=*/2, /*timeIdx=*/3, 4);
    const PartitionedId partitionedId(uuid, id, signature);

    const auto bucketId = toBucketId(partitionedId);
    EXPECT_EQ(bucketId.collectionUUID, uuid);
    EXPECT_EQ(bucketId.keySignature, signature);
    // The packed 64-bit id is stored big-endian in the first 8 bytes; the remaining 4 are zero.
    EXPECT_EQ(bucketId.oid.toString(), fmt::format("{:016x}00000000", id.getValue()));

    // Deterministic, and sensitive to every component of the id and to the signature.
    EXPECT_EQ(toBucketId(partitionedId), bucketId);
    EXPECT_NE(toBucketId(PartitionedId(uuid, {1, 2, 3, 5}, signature)), bucketId);
    EXPECT_NE(toBucketId(PartitionedId(uuid, {1, 2, 4, 4}, signature)), bucketId);
    EXPECT_NE(toBucketId(PartitionedId(uuid, {1, 3, 3, 4}, signature)), bucketId);
    EXPECT_NE(toBucketId(PartitionedId(uuid, {2, 2, 3, 4}, signature)), bucketId);
    EXPECT_NE(toBucketId(PartitionedId(uuid, id, signature + 1)), bucketId);
    EXPECT_NE(toBucketId(PartitionedId(UUID::gen(), id, signature)), bucketId);
}

TEST_F(BucketCatalogTest, MetaSortedBucketActiveBucketStats) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    EXPECT_EQ(_getExecutionStat(_uuid1, kNumActiveBuckets), 0);
    auto& first = _allocateMetaSortedBucket(ctx, windowStart);
    auto& second = _allocateMetaSortedBucket(ctx, windowStart);
    EXPECT_EQ(_getExecutionStat(_uuid1, kNumActiveBuckets), 2);

    internal::removeBucket(*_bucketCatalog, ctxStripe, WithLock::withoutLock(), first, ctx.stats);
    EXPECT_EQ(_getExecutionStat(_uuid1, kNumActiveBuckets), 1);
    internal::removeBucket(*_bucketCatalog, ctxStripe, WithLock::withoutLock(), second, ctx.stats);
    EXPECT_EQ(_getExecutionStat(_uuid1, kNumActiveBuckets), 0);

    // The regular-bucket open counters are never touched by meta-sorted buckets.
    EXPECT_EQ(ctxStripe.numOpenBucketsByIdCount.load(), 0);
    EXPECT_EQ(ctxStripe.numOpenBucketsByKeyCount.load(), 0);
}

TEST_F(BucketCatalogTest, MetaSortedBucketFailedAllocationDoesNotChangeActiveBucketStats) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    const auto first = _bucketCatalog->partitionedBucketIdAllocator.allocateBucketId(
        _uuid1, windowStart, ctx.key.metadata.toBSON());
    for (int i = 0; i < gTimeseriesInsertMaxRetriesOnDuplicates.load(); ++i) {
        const storage::PartitionedBucketId id(first.getTimePartition(),
                                              first.getMetaIndex(),
                                              first.getTimeIndex(),
                                              first.getCounter() + i);
        freezeBucket(_bucketCatalog->bucketStateRegistry,
                     toBucketId(PartitionedId{_uuid1, id, ctx.key.signature()}));
    }
    ASSERT_THROWS_CODE(_allocateMetaSortedBucket(ctx, windowStart), DBException, 14092300);
    EXPECT_EQ(_getExecutionStat(_uuid1, kNumActiveBuckets), 0);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketRolloverReasonsCloseBucketsAndUpdateStats) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    // Every rollover action closes a meta-sorted bucket, since there is no archiving. A reason
    // with a rollover stat increments that stat once.
    const std::vector<std::pair<RolloverReason, boost::optional<std::string_view>>> cases{
        {RolloverReason::kCount, kNumClosedDueToCount},
        {RolloverReason::kSize, kNumClosedDueToSize},
        {RolloverReason::kSchemaChange, kNumSchemaChanges},
        {RolloverReason::kCachePressure, kNumClosedDueToCachePressure},
        {RolloverReason::kTimeForward, kNumClosedDueToTimeForward},
        {RolloverReason::kTimeBackward, boost::none},
    };
    auto& initial = _getEligibleMetaSortedBucket(ctx, windowStart);
    auto* current = &initial;
    for (const auto& [reason, statName] : cases) {
        const auto markedId = current->partitionedId;
        const auto statBefore = statName ? _getExecutionStat(_uuid1, *statName) : 0;
        current->rolloverReason = reason;

        current = &_getEligibleMetaSortedBucket(ctx, windowStart);

        EXPECT_NE(current->partitionedId, markedId) << static_cast<int>(reason);
        EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(markedId))
            << static_cast<int>(reason);
        EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 1U) << static_cast<int>(reason);
        EXPECT_EQ(_getExecutionStat(_uuid1, kNumActiveBuckets), 1) << static_cast<int>(reason);
        if (statName) {
            EXPECT_EQ(_getExecutionStat(_uuid1, *statName), statBefore + 1)
                << static_cast<int>(reason);
        }
    }
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketSkipsFrozenAndDirectWriteBuckets) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& frozen = _getEligibleMetaSortedBucket(ctx, windowStart);
    const auto frozenId = frozen.partitionedId;
    freezeBucket(_bucketCatalog->bucketStateRegistry, frozen.bucketId);
    auto& directWrite = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_NE(directWrite.partitionedId, frozenId);

    const auto directWriteId = directWrite.partitionedId;
    directWriteStart(_bucketCatalog->bucketStateRegistry, directWrite.bucketId);
    auto& usable = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_NE(usable.partitionedId, frozenId);
    EXPECT_NE(usable.partitionedId, directWriteId);

    // Buckets in a conflicting state are aborted and removed, so only the usable one is left.
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(frozenId));
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(directWriteId));
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 1U);
    // The usable bucket is returned from now on.
    EXPECT_EQ(&_getEligibleMetaSortedBucket(ctx, windowStart), &usable);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketWithSeveralEligibleBucketsDoesNotAllocate) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& first = _allocateMetaSortedBucket(ctx, windowStart);
    auto& second = _allocateMetaSortedBucket(ctx, windowStart);
    // The iteration order is unspecified, so either bucket may be returned, but none is added.
    auto& chosen = _getEligibleMetaSortedBucket(ctx, windowStart);
    EXPECT_TRUE(&chosen == &first || &chosen == &second);
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 2U);

    // With one of the two marked for rollover, the other is the only candidate and the marked one
    // is closed.
    const auto markedId = first.partitionedId;
    const auto otherId = second.partitionedId;
    first.rolloverReason = RolloverReason::kCount;
    EXPECT_EQ(_getEligibleMetaSortedBucket(ctx, windowStart).partitionedId, otherId);
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(markedId));
    EXPECT_EQ(ctxStripe.openMetaSortedBucketsById.size(), 1U);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketAcrossPartitionAndCollectionBoundaries) {
    // The last hour of one weekly time partition and the first hour of the next.
    const Date_t lastHour =
        Date_t::fromMillisSinceEpoch(Milliseconds{Hours{7 * 24 - 1}}.count() + 30 * 60 * 1000);
    const Date_t nextPartition = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{7 * 24}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, lastHour, _metaValue);

    auto& before = _getEligibleMetaSortedBucket(ctx, ctx.key, lastHour);
    auto& after = _getEligibleMetaSortedBucket(ctx, ctx.key, nextPartition);
    EXPECT_NE(&before, &after);
    EXPECT_EQ(before.partitionedId.id.getTimePartition(), 0U);
    EXPECT_EQ(before.partitionedId.id.getTimeIndex(), 167U);
    EXPECT_EQ(after.partitionedId.id.getTimePartition(), 1U);
    EXPECT_EQ(after.partitionedId.id.getTimeIndex(), 0U);
    EXPECT_EQ(after.minTime, nextPartition);
    EXPECT_EQ(&_getEligibleMetaSortedBucket(ctx, ctx.key, lastHour), &before);

    // The same metadata in another collection never shares a bucket.
    const BucketKey otherCollectionKey(UUID::gen(), ctx.key.metadata);
    auto& otherCollection = _getEligibleMetaSortedBucket(ctx, otherCollectionKey, lastHour);
    EXPECT_NE(&otherCollection, &before);
    EXPECT_EQ(otherCollection.partitionedId.collectionUUID, otherCollectionKey.collectionUUID);
}

TEST_F(BucketCatalogTest, CloseOpenMetaSortedBucketTolerantOfFrozenAndDirectWriteStates) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    // Same post-conditions as closing a regular bucket: a frozen bucket, or one with an untracked
    // direct write in flight, may leave state behind in the registry.
    auto& frozen = _allocateMetaSortedBucket(ctx, windowStart);
    const auto frozenId = frozen.partitionedId;
    const auto frozenBucketId = frozen.bucketId;
    freezeBucket(_bucketCatalog->bucketStateRegistry, frozenBucketId);
    internal::closeOpenBucket(
        *_bucketCatalog, ctxStripe, WithLock::withoutLock(), frozen, ctx.stats);
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(frozenId));
    EXPECT_TRUE(getBucketState(_bucketCatalog->bucketStateRegistry, frozenBucketId));

    auto& directWrite = _allocateMetaSortedBucket(ctx, windowStart);
    const auto directWriteId = directWrite.partitionedId;
    directWriteStart(_bucketCatalog->bucketStateRegistry, directWrite.bucketId);
    internal::closeOpenBucket(
        *_bucketCatalog, ctxStripe, WithLock::withoutLock(), directWrite, ctx.stats);
    EXPECT_FALSE(ctxStripe.openMetaSortedBucketsById.contains(directWriteId));
    EXPECT_TRUE(ctxStripe.openMetaSortedBucketsById.empty());
}

TEST_F(BucketCatalogTest, RemoveMetaSortedBucketUnlinksFromIdleList) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);

    auto& bucket = _allocateMetaSortedBucket(ctx, windowStart);
    // Nothing marks meta-sorted buckets idle today, but if something does, removal must not leave
    // a dangling pointer behind in the idle list.
    internal::markBucketIdle(ctxStripe, WithLock::withoutLock(), bucket);
    ASSERT_EQ(ctxStripe.idleBuckets.size(), 1U);

    internal::removeBucket(*_bucketCatalog, ctxStripe, WithLock::withoutLock(), bucket, ctx.stats);
    EXPECT_TRUE(ctxStripe.idleBuckets.empty());
    EXPECT_EQ(ctxStripe.numIdleBucketsCount.load(), 0);
}

TEST_F(BucketCatalogTest, GetEligibleMetaSortedBucketReportsOpenedDueToMetadata) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    META_SORTED_TEST_CTX(ctx, _ns1, windowStart, _metaValue);
    auto get = [&](Date_t time) {
        bool opened = true;
        getEligibleMetaSortedBucket(*_bucketCatalog,
                                    ctxStripe,
                                    WithLock::withoutLock(),
                                    ctx.key,
                                    time,
                                    ctx.options,
                                    _getCollator(_ns1),
                                    ctx.stats,
                                    opened);
        return opened;
    };

    // No open bucket for the series yet.
    EXPECT_TRUE(get(windowStart));
    // An open bucket for the series exists, even when it is for a different window.
    EXPECT_FALSE(get(windowStart + Minutes{5}));
    EXPECT_FALSE(get(windowStart + Hours{1}));
}


#undef META_SORTED_TEST_CTX

TEST_F(BucketCatalogTest, PrepareAndFinishMetaSortedBatches) {
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    MetaSortedBucket* bucket = nullptr;

    // The first batch is an insert: nothing is committed yet.
    auto batch1 = _stageMetaSortedBatch({windowStart, windowStart + Minutes{10}}, bucket);
    ASSERT_EQ(bucket->batches.size(), 1U);
    const int32_t sizeBeforeCommit = bucket->size;

    prepareMetaSortedCommit(*_bucketCatalog, batch1, _getCollator(_ns1));
    ASSERT_EQ(bucket->preparedBatch, batch1);
    ASSERT_TRUE(bucket->batches.empty());
    ASSERT_EQ(batch1->numPreviouslyCommittedMeasurements, 0U);
    ASSERT_FALSE(batch1->min.isEmpty());
    ASSERT_FALSE(batch1->max.isEmpty());
    ASSERT_FALSE(isWriteBatchFinished(*batch1));

    // The write path records the compressed size delta before the batch is finished.
    batch1->sizes.uncommittedVerifiedSize = 100;
    finishMetaSorted(*_bucketCatalog, batch1);
    ASSERT_FALSE(bucket->preparedBatch);
    ASSERT_EQ(bucket->numCommittedMeasurements, 2U);
    ASSERT_EQ(bucket->size, sizeBeforeCommit - batch1->sizes.uncommittedMeasurementEstimate + 100);
    ASSERT_TRUE(isWriteBatchFinished(*batch1));
    ASSERT_OK(getWriteBatchStatus(*batch1));

    // A later batch for the same bucket sees the committed measurements, so it is an update.
    auto batch2 = _stageMetaSortedBatch({windowStart + Minutes{20}}, bucket);
    prepareMetaSortedCommit(*_bucketCatalog, batch2, _getCollator(_ns1));
    ASSERT_EQ(batch2->numPreviouslyCommittedMeasurements, 2U);
    ASSERT_EQ(bucket->preparedBatch, batch2);

    finishMetaSorted(*_bucketCatalog, batch2);
    ASSERT_FALSE(bucket->preparedBatch);
    ASSERT_EQ(bucket->numCommittedMeasurements, 3U);
    ASSERT_TRUE(isWriteBatchFinished(*batch2));

    // A bucket marked for rollover is removed from the catalog once its last batch commits.
    auto& stripe =
        *_bucketCatalog->stripes[internal::getStripeNumber(*_bucketCatalog, batch2->bucketId)];
    const auto partitionedId = batch2->partitionedId;
    auto batch3 = _stageMetaSortedBatch({windowStart + Minutes{30}}, bucket);
    prepareMetaSortedCommit(*_bucketCatalog, batch3, _getCollator(_ns1));
    bucket->rolloverReason = RolloverReason::kCount;
    const auto closedDueToCountBefore = _getExecutionStat(_uuid1, kNumClosedDueToCount);
    const auto activeBucketsBefore = _getExecutionStat(_uuid1, kNumActiveBuckets);
    finishMetaSorted(*_bucketCatalog, batch3);
    ASSERT_TRUE(isWriteBatchFinished(*batch3));
    {
        std::lock_guard lk{stripe.mutex};
        ASSERT_FALSE(stripe.openMetaSortedBucketsById.contains(partitionedId));
    }
    // Closing through rollover() records the rollover reason, as the classic finish() does.
    ASSERT_EQ(_getExecutionStat(_uuid1, kNumClosedDueToCount), closedDueToCountBefore + 1);
    ASSERT_EQ(_getExecutionStat(_uuid1, kNumActiveBuckets), activeBucketsBefore - 1);
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsSimpleOneFullBucket) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<BSONObj> userBatch;
    for (auto i = 0; i < gTimeseriesBucketMaxCount; i++) {
        userBatch.emplace_back(BSON(_timeField << Date_t::now() << _metaField << _metaValue));
    }

    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_ns1),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/true,
                                                  _compressBucketFuncUnused,
                                                  userBatch,
                                                  /*startIndex=*/0,
                                                  /*numDocsToStage=*/userBatch.size(),
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    EXPECT_TRUE(swWriteBatches.isOK());
    EXPECT_TRUE(errorsAndIndices.empty());

    auto& writeBatches = swWriteBatches.getValue();
    EXPECT_EQ(writeBatches.size(), 1);

    for (size_t i = 0; i < writeBatches.size(); i++) {
        EXPECT_EQ(writeBatches[i]->isReopened, false);
        EXPECT_EQ(writeBatches[i]->bucketIsSortedByTime, true);
        EXPECT_EQ(writeBatches[i]->opId, _opCtx->getOpID());
    }
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsMultipleBucketsOneMeta) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<BSONObj> userBatch;
    for (auto i = 0; i < 2 * gTimeseriesBucketMaxCount; i++) {
        userBatch.emplace_back(BSON(_timeField << Date_t::now() << _metaField << _metaValue));
    }
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_ns1),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/true,
                                                  _compressBucketFuncUnused,
                                                  userBatch,
                                                  /*startIndex=*/0,
                                                  /*numDocsToStage=*/userBatch.size(),
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    EXPECT_TRUE(swWriteBatches.isOK());
    EXPECT_TRUE(errorsAndIndices.empty());

    auto& writeBatches = swWriteBatches.getValue();
    EXPECT_EQ(writeBatches.size(), 2);

    for (size_t i = 0; i < writeBatches.size(); i++) {
        EXPECT_EQ(writeBatches[i]->isReopened, false);
        EXPECT_EQ(writeBatches[i]->bucketIsSortedByTime, true);
        EXPECT_EQ(writeBatches[i]->opId, _opCtx->getOpID());
    }
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsMultipleBucketsMultipleMetas) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<BSONObj> userBatch;
    for (auto i = 0; i < gTimeseriesBucketMaxCount; i++) {
        userBatch.emplace_back(BSON(_timeField << Date_t::now() << _metaField << _metaValue));
    }
    for (auto i = 0; i < gTimeseriesBucketMaxCount; i++) {
        userBatch.emplace_back(BSON(_timeField << Date_t::now() << _metaField << "m"));
    }
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_ns1),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/true,
                                                  _compressBucketFuncUnused,
                                                  userBatch,
                                                  /*startIndex=*/0,
                                                  /*numDocsToStage=*/userBatch.size(),
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    EXPECT_TRUE(swWriteBatches.isOK());
    EXPECT_TRUE(errorsAndIndices.empty());

    auto& writeBatches = swWriteBatches.getValue();
    EXPECT_EQ(writeBatches.size(), 2);

    for (size_t i = 0; i < writeBatches.size(); i++) {
        EXPECT_EQ(writeBatches[i]->isReopened, false);
        EXPECT_EQ(writeBatches[i]->bucketIsSortedByTime, true);
        EXPECT_EQ(writeBatches[i]->opId, _opCtx->getOpID());
    }
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsMultipleBucketsMultipleMetasInterleaved) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<BSONObj> userBatch;
    for (auto i = 0; i < 2 * gTimeseriesBucketMaxCount; i++) {
        userBatch.emplace_back(BSON(_timeField << Date_t::now() << _metaField
                                               << (i % 2 == 0 ? _metaValue : _metaValue2)));
    }
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_ns1),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/true,
                                                  _compressBucketFuncUnused,
                                                  userBatch,
                                                  /*startIndex=*/0,
                                                  /*numDocsToStage=*/userBatch.size(),
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    EXPECT_TRUE(swWriteBatches.isOK());
    EXPECT_TRUE(errorsAndIndices.empty());

    auto& writeBatches = swWriteBatches.getValue();
    EXPECT_EQ(writeBatches.size(), 2);

    for (size_t i = 0; i < writeBatches.size(); i++) {
        EXPECT_EQ(writeBatches[i]->isReopened, false);
        EXPECT_EQ(writeBatches[i]->bucketIsSortedByTime, true);
        EXPECT_EQ(writeBatches[i]->opId, _opCtx->getOpID());
    }
}

TEST_F(BucketCatalogTest, PrepareInsertsBadMeasurementsAll) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    std::vector<BSONObj> userMeasurementsBatch{
        BSON(_metaField << _metaValue << "x" << 2),  // Malformed measurement, missing time field
        BSON(_metaField << _metaValue << "x" << 3),  // Malformed measurement, missing time field
    };

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_ns1),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/true,
                                                  _compressBucketFuncUnused,
                                                  userMeasurementsBatch,
                                                  /*startIndex=*/0,
                                                  /*numDocsToStage=*/userMeasurementsBatch.size(),
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    EXPECT_FALSE(swWriteBatches.isOK());
    EXPECT_EQ(errorsAndIndices.size(), 2);
}

TEST_F(BucketCatalogTest, PrepareInsertsBadMeasurementsSome) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    std::vector<BSONObj> userMeasurementsBatch{
        BSON(_metaField << _metaValue << "x" << 2),  // Malformed measurement, missing time field
        BSON(_timeField << Date_t::fromMillisSinceEpoch(5) << _metaField << _metaValue << "x" << 3),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(2) << _metaField << _metaValue << "x" << 3),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(3) << _metaField << _metaValue2 << "x"
                        << 3),
        BSON(_metaField << _metaValue2 << "x" << 3),  // Malformed measurement, missing time field
        BSON(_timeField << Date_t::fromMillisSinceEpoch(9) << _metaField << _metaValue2 << "x"
                        << 3),
    };

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_ns1),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/true,
                                                  _compressBucketFuncUnused,
                                                  userMeasurementsBatch,
                                                  /*startIndex=*/0,
                                                  /*numDocsToStage=*/userMeasurementsBatch.size(),
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    EXPECT_FALSE(swWriteBatches.isOK());
    ASSERT_EQ(errorsAndIndices.size(), 2);

    EXPECT_EQ(errorsAndIndices[0].index, 0);
    EXPECT_EQ(errorsAndIndices[1].index, 4);
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsRespectsStartIndexNoMeta) {
    auto tsOptions = _getTimeseriesOptions(_nsNoMeta);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    std::vector<BSONObj> originalUserBatch{
        BSON(_timeField << Date_t::fromMillisSinceEpoch(2)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(0)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(1)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(3)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(5)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(4)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(6)),
    };

    stdx::unordered_set<size_t> expectedIndices = {2, 3, 4, 5, 6};
    size_t startIndex = 2;
    size_t numDocsToStage = 5;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_nsNoMeta),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/false,
                                                  _compressBucketFuncUnused,
                                                  originalUserBatch,
                                                  /*startIndex=*/startIndex,
                                                  /*numDocsToStage=*/numDocsToStage,
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);
    ASSERT_OK(swWriteBatches);
    auto writeBatches = swWriteBatches.getValue();
    ASSERT_EQ(writeBatches.size(), 1);

    auto writeBatch = writeBatches.front();
    EXPECT_EQ(writeBatch->measurements.size(), numDocsToStage);
    EXPECT_EQ(stdx::unordered_set<size_t>(writeBatch->userBatchIndices.begin(),
                                          writeBatch->userBatchIndices.end()),
              expectedIndices);
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsRespectsStartIndexWithMeta) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    std::vector<BSONObj> originalUserBatch{
        BSON(_metaField << _metaValue << _timeField << Date_t::fromMillisSinceEpoch(2)),
        BSON(_metaField << _metaValue2 << _timeField << Date_t::fromMillisSinceEpoch(0)),
        BSON(_metaField << _metaValue2 << _timeField << Date_t::fromMillisSinceEpoch(1)),
        BSON(_metaField << _metaValue << _timeField << Date_t::fromMillisSinceEpoch(3)),
        BSON(_metaField << _metaValue2 << _timeField << Date_t::fromMillisSinceEpoch(5)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(4)),
        BSON(_metaField << _metaValue << _timeField << Date_t::fromMillisSinceEpoch(6)),
    };

    stdx::unordered_set<size_t> expectedIndices = {2, 3, 4, 5, 6};
    size_t startIndex = 2;
    size_t numDocsToStage = 5;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_nsNoMeta),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/false,
                                                  _compressBucketFuncUnused,
                                                  originalUserBatch,
                                                  /*startIndex=*/startIndex,
                                                  /*numDocsToStage=*/numDocsToStage,
                                                  /*indices=*/{},
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);
    ASSERT_OK(swWriteBatches);
    auto writeBatches = swWriteBatches.getValue();
    EXPECT_EQ(writeBatches.size(), 3);

    stdx::unordered_set<size_t> actualIndices;
    for (auto& batch : writeBatches) {
        for (auto index : batch->userBatchIndices) {
            actualIndices.insert(index);
        }
    }

    EXPECT_EQ(actualIndices, expectedIndices);
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsRespectsDocsToRetryNoMeta) {
    auto tsOptions = _getTimeseriesOptions(_nsNoMeta);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    std::vector<BSONObj> originalUserBatch{
        BSON(_timeField << Date_t::fromMillisSinceEpoch(2)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(0)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(1)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(3)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(5)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(4)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(6)),
    };

    std::vector<size_t> docsToRetry = {0, 2, 4};

    // These should be ignored when docsToRetry is specified.
    size_t startIndex = 2;
    size_t numDocsToStage = 5;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_nsNoMeta),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/false,
                                                  _compressBucketFuncUnused,
                                                  originalUserBatch,
                                                  /*startIndex=*/startIndex,
                                                  /*numDocsToStage=*/numDocsToStage,
                                                  /*indices=*/docsToRetry,
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    ASSERT_OK(swWriteBatches);
    auto writeBatches = swWriteBatches.getValue();
    ASSERT_EQ(writeBatches.size(), 1);

    auto writeBatch = writeBatches.front();
    EXPECT_EQ(writeBatch->measurements.size(), docsToRetry.size());
    EXPECT_EQ(stdx::unordered_set<size_t>(writeBatch->userBatchIndices.begin(),
                                          writeBatch->userBatchIndices.end()),
              stdx::unordered_set<size_t>(docsToRetry.begin(), docsToRetry.end()));
}

TEST_F(BucketCatalogTest, PrepareInsertsToBucketsRespectsDocsToRetryWithMeta) {
    auto tsOptions = _getTimeseriesOptions(_ns1);
    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    std::vector<BSONObj> originalUserBatch{
        BSON(_metaField << _metaValue << _timeField << Date_t::fromMillisSinceEpoch(2)),
        BSON(_metaField << _metaValue2 << _timeField << Date_t::fromMillisSinceEpoch(0)),
        BSON(_metaField << _metaValue2 << _timeField << Date_t::fromMillisSinceEpoch(1)),
        BSON(_metaField << _metaValue << _timeField << Date_t::fromMillisSinceEpoch(3)),
        BSON(_metaField << _metaValue2 << _timeField << Date_t::fromMillisSinceEpoch(5)),
        BSON(_timeField << Date_t::fromMillisSinceEpoch(4)),
        BSON(_metaField << _metaValue << _timeField << Date_t::fromMillisSinceEpoch(6)),
    };

    std::vector<size_t> docsToRetry = {0, 2, 4, 5};

    // These should be ignored when docsToRetry is specified.
    size_t startIndex = 2;
    size_t numDocsToStage = 5;

    auto swWriteBatches = prepareInsertsToBuckets(_opCtx,
                                                  *_bucketCatalog,
                                                  bucketsColl.get(),
                                                  tsOptions,
                                                  _opCtx->getOpID(),
                                                  _getCollator(_nsNoMeta),
                                                  _getStorageCacheSizeBytes(),
                                                  /*earlyReturnOnError=*/false,
                                                  _compressBucketFuncUnused,
                                                  originalUserBatch,
                                                  /*startIndex=*/startIndex,
                                                  /*numDocsToStage=*/numDocsToStage,
                                                  /*indices=*/docsToRetry,
                                                  AllowQueryBasedReopening::kAllow,
                                                  errorsAndIndices);

    ASSERT_OK(swWriteBatches);
    auto writeBatches = swWriteBatches.getValue();
    EXPECT_EQ(writeBatches.size(), 3);

    stdx::unordered_set<size_t> actualIndices;
    for (auto& batch : writeBatches) {
        for (auto index : batch->userBatchIndices) {
            actualIndices.insert(index);
        }
    }

    EXPECT_EQ(actualIndices, stdx::unordered_set<size_t>(docsToRetry.begin(), docsToRetry.end()));
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithoutAnyBuckets) {
    PotentialBucketOptions bucketOptions;
    _testCreateOrderedPotentialBucketsVector(bucketOptions);
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithOneSoftClosedBucketSimple) {
    PotentialBucketOptions bucketOptions;
    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> softClosedSimpleVec;
    softClosedSimpleVec.push_back(std::make_pair(measurement1Vec, RolloverReason::kTimeForward));
    absl::InlinedVector<Bucket*, 8> softClosedSimpleBucket =
        _generateBucketsWithMeasurements(_ns1, _uuid1, softClosedSimpleVec);
    bucketOptions.kSoftClosedBuckets = softClosedSimpleBucket;
    _testCreateOrderedPotentialBucketsVector(bucketOptions);
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithOneArchivedBucketSimple) {
    PotentialBucketOptions bucketOptions;
    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> archiveSimpleVec;
    archiveSimpleVec.push_back(std::make_pair(measurement1Vec, RolloverReason::kTimeBackward));
    absl::InlinedVector<Bucket*, 8> archiveSimpleBucket =
        _generateBucketsWithMeasurements(_ns1, _uuid1, archiveSimpleVec);
    bucketOptions.kArchivedBuckets = archiveSimpleBucket;
    _testCreateOrderedPotentialBucketsVector(bucketOptions);
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithoutNoneBucketSimple) {
    PotentialBucketOptions bucketOptions;
    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> softClosedSimpleVec;
    softClosedSimpleVec.push_back(std::make_pair(measurement1Vec, RolloverReason::kTimeForward));
    absl::InlinedVector<Bucket*, 8> softClosedSimpleBucket =
        _generateBucketsWithMeasurements(_ns1, _uuid1, softClosedSimpleVec);
    bucketOptions.kSoftClosedBuckets = softClosedSimpleBucket;

    std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> archiveSimpleVec;
    archiveSimpleVec.push_back(std::make_pair(measurement1Vec, RolloverReason::kTimeBackward));
    absl::InlinedVector<Bucket*, 8> archiveSimpleBucket =
        _generateBucketsWithMeasurements(_ns1, _uuid1, archiveSimpleVec);
    bucketOptions.kSoftClosedBuckets = softClosedSimpleBucket;
    bucketOptions.kArchivedBuckets = archiveSimpleBucket;
    _testCreateOrderedPotentialBucketsVector(bucketOptions);
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithOnlySoftClosedBuckets) {
    // Test with only setting kSoftClosedBucket.
    for (size_t i = 0; i < allMeasurementVecs.size(); i++) {
        PotentialBucketOptions bucketOptionsWithEmptyArchive;
        std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> softClosedVec =
            _getMeasurementRolloverReasonVec(allMeasurementVecs[i], RolloverReason::kTimeForward);
        absl::InlinedVector<Bucket*, 8> softClosedBucket =
            _generateBucketsWithMeasurements(_ns1, _uuid1, softClosedVec);
        bucketOptionsWithEmptyArchive.kSoftClosedBuckets = softClosedBucket;
        _testCreateOrderedPotentialBucketsVector(bucketOptionsWithEmptyArchive);
    }
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithOnlyArchivedBuckets) {
    // Test with only setting kArchivedBuckets.
    for (size_t i = 0; i < allMeasurementVecs.size(); i++) {
        PotentialBucketOptions bucketOptionsWithEmptySoftClosed;
        std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> archivedVec =
            _getMeasurementRolloverReasonVec(allMeasurementVecs[i], RolloverReason::kTimeBackward);
        absl::InlinedVector<Bucket*, 8> archivedBucket =
            _generateBucketsWithMeasurements(_ns1, _uuid1, archivedVec);
        bucketOptionsWithEmptySoftClosed.kArchivedBuckets = archivedBucket;
        _testCreateOrderedPotentialBucketsVector(bucketOptionsWithEmptySoftClosed);
    }
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithoutNoneBucket) {
    std::vector<absl::InlinedVector<Bucket*, 8>> softClosedBuckets;
    std::vector<absl::InlinedVector<Bucket*, 8>> archiveClosedBuckets;

    // Initialize buckets.
    for (size_t i = 0; i < allMeasurementVecs.size(); i++) {
        softClosedBuckets.push_back(_generateBucketsWithMeasurements(
            _ns1,
            _uuid1,
            _getMeasurementRolloverReasonVec(allMeasurementVecs[i], RolloverReason::kTimeForward)));
        archiveClosedBuckets.push_back(_generateBucketsWithMeasurements(
            _ns1,
            _uuid1,
            _getMeasurementRolloverReasonVec(allMeasurementVecs[i],
                                             RolloverReason::kTimeBackward)));
    }

    for (size_t i = 0; i < allMeasurementVecs.size(); i++) {
        PotentialBucketOptions bucketOptions;
        bucketOptions.kSoftClosedBuckets = softClosedBuckets[i];

        for (size_t j = 0; j < allMeasurementVecs.size(); j++) {
            bucketOptions.kArchivedBuckets = archiveClosedBuckets[j];
            _testCreateOrderedPotentialBucketsVector(bucketOptions);
        }
    }
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithOnlyNoneBucket) {
    // The sorted1 vec contains all the potential sizes of measurement vectors [1, 2, 3, 4, 5,
    // kBucketMaxCount] we created in the fixture.
    for (size_t i = 0; i < sorted1.size(); i++) {
        PotentialBucketOptions bucketOptions;
        std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> kNoneVec;
        kNoneVec.push_back(std::make_pair(sorted1[i], RolloverReason::kNone));
        absl::InlinedVector<Bucket*, 8> kNoneBucket =
            _generateBucketsWithMeasurements(_ns1, _uuid1, kNoneVec);
        bucketOptions.kNoneBucket = kNoneBucket[0];
        _testCreateOrderedPotentialBucketsVector(bucketOptions);

        // We will invariant if we have > 1 uncleared, kNone bucket. So we have to set the
        // RolloverReason for the next kNone open bucket we create.
        kNoneBucket[0]->rolloverReason = RolloverReason::kTimeForward;
    }
}

TEST_F(BucketCatalogTest, CreateOrderedPotentialBucketsVectorWithNoneBucket) {
    std::vector<absl::InlinedVector<Bucket*, 8>> softClosedBuckets;
    std::vector<absl::InlinedVector<Bucket*, 8>> archiveClosedBuckets;
    std::vector<Bucket*> kNoneBuckets;

    // Initialize buckets.
    for (size_t i = 0; i < allMeasurementVecs.size(); i++) {
        softClosedBuckets.push_back(_generateBucketsWithMeasurements(
            _ns1,
            _uuid1,
            _getMeasurementRolloverReasonVec(allMeasurementVecs[i], RolloverReason::kTimeForward)));
        archiveClosedBuckets.push_back(_generateBucketsWithMeasurements(
            _ns1,
            _uuid1,
            _getMeasurementRolloverReasonVec(allMeasurementVecs[i],
                                             RolloverReason::kTimeBackward)));
    }
    for (size_t i = 0; i < sorted1.size(); i++) {
        std::vector<std::pair<std::vector<BSONObj>, RolloverReason>> kNoneVec;
        kNoneVec.push_back(std::make_pair(sorted1[i], RolloverReason::kTimeForward));
        kNoneBuckets.push_back(_generateBucketsWithMeasurements(_ns1, _uuid1, kNoneVec)[0]);
    }

    for (size_t i = 0; i < allMeasurementVecs.size(); i++) {
        PotentialBucketOptions bucketOptions;
        bucketOptions.kSoftClosedBuckets = softClosedBuckets[i];
        for (size_t j = 0; j < allMeasurementVecs.size(); j++) {
            bucketOptions.kArchivedBuckets = archiveClosedBuckets[j];
            for (size_t k = 0; k < sorted1.size(); k++) {
                kNoneBuckets[k]->rolloverReason = RolloverReason::kNone;
                bucketOptions.kNoneBucket = kNoneBuckets[k];
                _testCreateOrderedPotentialBucketsVector(bucketOptions);

                // We will invariant if we have > 1 uncleared, kNone bucket. So we have to set
                // the RolloverReason for the next kNone open bucket we create.
                kNoneBuckets[k]->rolloverReason = RolloverReason::kTimeForward;
            }
        }
    }
}

TEST_F(BucketCatalogTest, ExecutionStatsNumActiveBucketsSentinel) {
    auto stats = internal::getOrInitializeExecutionStats(*_bucketCatalog, _uuid1);
    auto collStatsVec = internal::releaseExecutionStatsFromBucketCatalog(
        *_bucketCatalog, std::span<const UUID>(&_uuid1, 1));
    ASSERT_EQ(collStatsVec.size(), 1);

    auto& collStats = *collStatsVec[0];
    auto& globalStats = _bucketCatalog->globalExecutionStats;

    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), 0);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 0);

    // Set an initial value for the stats.
    stats.incNumActiveBuckets(5);
    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), 5);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 5);

    // Removing collection's 'numActiveBuckets' should also set it to the sentinel value.
    constexpr long long kNumActiveBucketsSentinel = std::numeric_limits<long long>::min();
    removeCollectionExecutionGauges(globalStats, collStats);
    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), kNumActiveBucketsSentinel);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 0);

    // Check no increment can be done anymore.
    stats.incNumActiveBuckets();
    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), kNumActiveBucketsSentinel);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 0);

    // Check no decrement can be done anymore.
    stats.decNumActiveBuckets();
    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), kNumActiveBucketsSentinel);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 0);

    // Reset all stats.
    collStats.numActiveBuckets.swap(0);
    globalStats.numActiveBuckets.swap(0);
}

TEST_F(BucketCatalogTest, ExecutionStatsNumActiveBucketsNonNegative) {
    auto stats = internal::getOrInitializeExecutionStats(*_bucketCatalog, _uuid1);
    auto collStatsVec = internal::releaseExecutionStatsFromBucketCatalog(
        *_bucketCatalog, std::span<const UUID>(&_uuid1, 1));
    ASSERT_EQ(collStatsVec.size(), 1);

    auto& collStats = *collStatsVec[0];
    auto& globalStats = _bucketCatalog->globalExecutionStats;

    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), 0);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 0);

    // Cannot decrement 'numActiveBuckets' below 0.
    stats.decNumActiveBuckets();
    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), 0);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 0);

    // Global and collection stats should decrement by the same value.
    globalStats.numActiveBuckets.fetchAndAddRelaxed(1);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 1);
    stats.decNumActiveBuckets();
    EXPECT_EQ(collStats.numActiveBuckets.loadRelaxed(), 0);
    EXPECT_EQ(globalStats.numActiveBuckets.loadRelaxed(), 1);

    // Reset all stats.
    collStats.numActiveBuckets.swap(0);
    globalStats.numActiveBuckets.swap(0);
}

// Asserts that 'bucketId' retains no write batch for 'opId'. A bucket that is gone entirely
// trivially retains nothing.
void _assertNoBatchRegistered(BucketCatalog& bucketCatalog,
                              const BucketId& bucketId,
                              OperationId opId) {
    auto& stripe = *bucketCatalog.stripes[internal::getStripeNumber(bucketCatalog, bucketId)];
    const Bucket* bucket = internal::findBucket(bucketCatalog.bucketStateRegistry,
                                                stripe,
                                                WithLock::withoutLock(),
                                                bucketId,
                                                internal::IgnoreBucketState::kYes);
    if (bucket) {
        EXPECT_EQ(0, bucket->batches.count(opId));
    }
}

std::shared_ptr<WriteBatch> BucketCatalogTest::_makeArchivedAndOpenBuckets(Date_t archivedTime) {
    auto archivedBatch =
        _insertOneWithoutReopening(_opCtx,
                                   *_bucketCatalog,
                                   _ns1,
                                   _uuid1,
                                   BSON(_timeField << archivedTime << _metaField << _metaValue));
    _commit(_ns1, archivedBatch, 0);

    auto& stripe =
        *_bucketCatalog
             ->stripes[internal::getStripeNumber(*_bucketCatalog, archivedBatch->bucketId)];
    Bucket* archivedBucket = internal::useBucket(_bucketCatalog->bucketStateRegistry,
                                                 stripe,
                                                 WithLock::withoutLock(),
                                                 archivedBatch->bucketId,
                                                 internal::IgnoreBucketState::kNo);
    ASSERT(archivedBucket);
    internal::rollover(*_bucketCatalog,
                       stripe,
                       WithLock::withoutLock(),
                       *archivedBucket,
                       RolloverReason::kTimeBackward);

    auto openBatch = _insertOneWithoutReopening(
        _opCtx,
        *_bucketCatalog,
        _ns1,
        _uuid1,
        BSON(_timeField << archivedTime - Hours(2) << _metaField << _metaValue));
    _commit(_ns1, openBatch, 0);
    return openBatch;
}

void BucketCatalogTest::_stageInsertBatchExpectingInterrupt(const Collection* bucketsColl,
                                                            OperationContext* opCtx,
                                                            BatchedInsertContext& insertContext) {
    FailPointEnableBlock hangBeforeFetch("hangTimeseriesReopenArchivedBucketBeforeFetch");
    // Mirror prepareInsertsToBuckets: the batches staged before the throw are still registered in
    // their buckets, and the caller owns aborting them.
    TimeseriesWriteBatches writeBatches;
    ASSERT_THROWS_CODE(stageInsertBatch(opCtx,
                                        *_bucketCatalog,
                                        bucketsColl,
                                        opCtx->getOpID(),
                                        _stringDataComparatorUnused,
                                        _storageCacheSizeBytes,
                                        _compressBucketFuncUnused,
                                        AllowQueryBasedReopening::kAllow,
                                        insertContext,
                                        writeBatches),
                       DBException,
                       ErrorCodes::Interrupted);
    ASSERT_FALSE(writeBatches.empty());
    abortWriteBatches(
        *_bucketCatalog, writeBatches, Status{ErrorCodes::Interrupted, "interrupted"});
}

TEST_F(BucketCatalogTest, ExceptionDuringStagingAbortsRegisteredBatches) {
    const Date_t archivedTime = Date_t::fromMillisSinceEpoch(1000000000000);
    auto openBatch = _makeArchivedAndOpenBuckets(archivedTime);
    const Date_t openTime = archivedTime - Hours(2);

    const auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    auto insertContext = _buildSingleInsertContext(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << openTime + Minutes(1) << _metaField << _metaValue),
         BSON(_timeField << archivedTime + Minutes(30) << _metaField << _metaValue)});

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;
    auto [interruptedClient, interruptedOpCtx] = _makeOperationContext();
    interruptedOpCtx->markKilled(ErrorCodes::Interrupted);

    // The first measurement is staged into the open bucket, registering a write batch in it. The
    // second measurement rolls that bucket over and attempts to reopen the archived bucket, where
    // the interruptible failpoint throws because the operation is killed.
    _stageInsertBatchExpectingInterrupt(bucketsColl.get(), interruptedOpCtx.get(), insertContext);

    // The write batch registered for the first measurement must have been aborted rather than
    // leaked; no bucket may retain a batch that no caller can ever commit or abort.
    auto& stripe = *_bucketCatalog->stripes[insertContext.stripeNumber];
    _assertNoBatchRegistered(*_bucketCatalog, openBatch->bucketId, interruptedOpCtx->getOpID());
    ASSERT(internal::findOpenBuckets(stripe, WithLock::withoutLock(), insertContext.key).empty());
}

TEST_F(BucketCatalogTest, ExceptionDuringStagingAbortsOtherOperationsBatches) {
    const Date_t archivedTime = Date_t::fromMillisSinceEpoch(1000000000000);
    auto openBatch = _makeArchivedAndOpenBuckets(archivedTime);
    const Date_t openTime = archivedTime - Hours(2);

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_ns1), MODE_IS);
    const auto& bucketsColl = *autoColl;

    // A bystander operation stages a measurement into the open bucket and leaves it uncommitted,
    // so its write batch is still registered in that bucket.
    const auto timeseriesOptions = _getTimeseriesOptions(_ns1);
    auto bystanderContext = _buildSingleInsertContext(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << openTime + Minutes(1) << _metaField << _metaValue)});
    auto [bystanderClient, bystanderOpCtx] = _makeOperationContext();
    TimeseriesWriteBatches bystanderBatches;
    stageInsertBatch(bystanderOpCtx.get(),
                     *_bucketCatalog,
                     bucketsColl.get(),
                     bystanderOpCtx->getOpID(),
                     _stringDataComparatorUnused,
                     _storageCacheSizeBytes,
                     _compressBucketFuncUnused,
                     AllowQueryBasedReopening::kAllow,
                     bystanderContext,
                     bystanderBatches);
    ASSERT_EQ(1, bystanderBatches.size());
    auto bystanderBatch = bystanderBatches.front();
    ASSERT_EQ(openBatch->bucketId, bystanderBatch->bucketId);
    ASSERT(!isWriteBatchFinished(*bystanderBatch));

    auto insertContext = _buildSingleInsertContext(
        *_bucketCatalog,
        _uuid1,
        timeseriesOptions,
        {BSON(_timeField << openTime + Minutes(2) << _metaField << _metaValue),
         BSON(_timeField << archivedTime + Minutes(30) << _metaField << _metaValue)});

    auto [interruptedClient, interruptedOpCtx] = _makeOperationContext();
    interruptedOpCtx->markKilled(ErrorCodes::Interrupted);

    _stageInsertBatchExpectingInterrupt(bucketsColl.get(), interruptedOpCtx.get(), insertContext);

    // Aborting the interrupted operation's batch takes the whole bucket down, so the bystander's
    // unprepared batch sharing that bucket is aborted with the same status.
    ASSERT(isWriteBatchFinished(*bystanderBatch));
    ASSERT_EQ(ErrorCodes::Interrupted, getWriteBatchStatus(*bystanderBatch));

    auto& stripe = *_bucketCatalog->stripes[insertContext.stripeNumber];
    _assertNoBatchRegistered(*_bucketCatalog, openBatch->bucketId, interruptedOpCtx->getOpID());
    _assertNoBatchRegistered(*_bucketCatalog, openBatch->bucketId, bystanderOpCtx->getOpID());

    // The bucket itself is removed from the catalog, since no prepared batch was outstanding.
    ASSERT_FALSE(internal::useBucket(_bucketCatalog->bucketStateRegistry,
                                     stripe,
                                     WithLock::withoutLock(),
                                     openBatch->bucketId,
                                     internal::IgnoreBucketState::kYes));
    ASSERT(internal::findOpenBuckets(stripe, WithLock::withoutLock(), insertContext.key).empty());
}

TEST_F(BucketCatalogTest, StagingRecheckRolloverDoesNotLeakBatch) {
    const Date_t time = Date_t::fromMillisSinceEpoch(1000000000000);
    auto committedBatch =
        _insertOneWithoutReopening(_opCtx,
                                   *_bucketCatalog,
                                   _ns1,
                                   _uuid1,
                                   BSON(_timeField << time << _metaField << _metaValue));
    _commit(_ns1, committedBatch, 0);

    std::shared_ptr<bucket_catalog::WriteBatch> secondBatch;
    {
        FailPointEnableBlock forceRecheckRollover("timeseriesForceStagingRecheckRollover");
        secondBatch = _insertOneWithoutReopening(
            _opCtx,
            *_bucketCatalog,
            _ns1,
            _uuid1,
            BSON(_timeField << time + Seconds(1) << _metaField << _metaValue));
    }

    // The measurement lands in a new bucket after the forced rollover.
    EXPECT_NE(secondBatch->bucketId, committedBatch->bucketId);

    // The second measurement must not have registered a write batch in the original bucket
    _assertNoBatchRegistered(*_bucketCatalog, committedBatch->bucketId, _opCtx->getOpID());

    _commit(_ns1, secondBatch, 0);
}

TEST_F(BucketCatalogTest, StageMetaSortedWritesSameWindowUsesOneBucket) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    const std::vector<BSONObj> measurements{
        BSON(_timeField << windowStart << _metaField << _metaValue << "v" << 1),
        BSON(_timeField << (windowStart + Minutes{10}) << _metaField << _metaValue << "v" << 2),
        BSON(_timeField << (windowStart + Minutes{59}) << _metaField << _metaValue << "v" << 3),
    };
    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                               _uuid1,
                                               tsOptions,
                                               measurements,
                                               /*startIndex=*/0,
                                               measurements.size(),
                                               /*indices=*/{},
                                               errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(contexts.size(), 1U);

    TimeseriesWriteBatches writeBatches;
    _stageMetaSortedWrites(contexts[0], writeBatches);

    ASSERT_EQ(writeBatches.size(), 1U);
    EXPECT_EQ(writeBatches[0]->measurements.size(), measurements.size());
    auto& stripe = *_bucketCatalog->stripes[contexts[0].stripeNumber];
    EXPECT_EQ(stripe.openMetaSortedBucketsById.size(), 1U);
    EXPECT_TRUE(stripe.openBucketsById.empty());
}

TEST_F(BucketCatalogTest, StageMetaSortedWritesRollsOverAcrossWindows) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t window10 = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    const Date_t window11 = window10 + Hours{1};
    const std::vector<BSONObj> measurements{
        BSON(_timeField << window10 << _metaField << _metaValue << "v" << 1),
        BSON(_timeField << (window10 + Minutes{30}) << _metaField << _metaValue << "v" << 2),
        BSON(_timeField << window11 << _metaField << _metaValue << "v" << 3),
    };
    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                               _uuid1,
                                               tsOptions,
                                               measurements,
                                               /*startIndex=*/0,
                                               measurements.size(),
                                               /*indices=*/{},
                                               errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(contexts.size(), 1U);

    TimeseriesWriteBatches writeBatches;
    _stageMetaSortedWrites(contexts[0], writeBatches);

    // The third measurement is outside the first bucket's window, so it gets its own bucket.
    ASSERT_EQ(writeBatches.size(), 2U);
    EXPECT_EQ(writeBatches[0]->measurements.size(), 2U);
    EXPECT_EQ(writeBatches[1]->measurements.size(), 1U);
    // The first bucket is opened because the series had none; the second is not, since the
    // series already has an open bucket for another window.
    EXPECT_TRUE(writeBatches[0]->openedDueToMetadata);
    EXPECT_FALSE(writeBatches[1]->openedDueToMetadata);
    EXPECT_NE(writeBatches[0]->bucketId, writeBatches[1]->bucketId);
    auto& stripe = *_bucketCatalog->stripes[contexts[0].stripeNumber];
    EXPECT_EQ(stripe.openMetaSortedBucketsById.size(), 2U);
}


TEST_F(BucketCatalogTest, StageMetaSortedWritesForcedRolloverMovesToNewBuckets) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    const std::vector<BSONObj> measurements{
        BSON(_timeField << windowStart << _metaField << _metaValue << "v" << 1),
        BSON(_timeField << (windowStart + Minutes{1}) << _metaField << _metaValue << "v" << 2),
        BSON(_timeField << (windowStart + Minutes{2}) << _metaField << _metaValue << "v" << 3),
    };
    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                               _uuid1,
                                               tsOptions,
                                               measurements,
                                               /*startIndex=*/0,
                                               measurements.size(),
                                               /*indices=*/{},
                                               errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(contexts.size(), 1U);

    TimeseriesWriteBatches writeBatches;
    {
        // Every non-empty bucket fails the rollover re-check, so each bucket takes exactly one
        // measurement and the loop must request a fresh bucket each time.
        FailPointEnableBlock forceRecheckRollover("timeseriesForceStagingRecheckRollover");
        _stageMetaSortedWrites(contexts[0], writeBatches);
    }

    ASSERT_EQ(writeBatches.size(), measurements.size());
    for (size_t i = 0; i < writeBatches.size(); ++i) {
        EXPECT_EQ(writeBatches[i]->measurements.size(), 1U);
        for (size_t j = i + 1; j < writeBatches.size(); ++j) {
            EXPECT_NE(writeBatches[i]->bucketId, writeBatches[j]->bucketId);
        }
    }
}


TEST_F(BucketCatalogTest, StageMetaSortedWritesRetriesWhenEligibleBucketFailsRecheck) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t windowStart = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());

    auto stage = [&](const BSONObj& measurement, TimeseriesWriteBatches& writeBatches) {
        const std::vector<BSONObj> measurements{measurement};
        std::vector<WriteStageErrorAndIndex> errorsAndIndices;
        auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                                   _uuid1,
                                                   tsOptions,
                                                   measurements,
                                                   /*startIndex=*/0,
                                                   measurements.size(),
                                                   /*indices=*/{},
                                                   errorsAndIndices);
        ASSERT_TRUE(errorsAndIndices.empty());
        ASSERT_EQ(contexts.size(), 1U);
        _stageMetaSortedWrites(contexts[0], writeBatches);
    };

    // Leave a populated, eligible bucket open for the window.
    TimeseriesWriteBatches first;
    stage(BSON(_timeField << windowStart << _metaField << _metaValue << "v" << 1), first);
    ASSERT_EQ(first.size(), 1U);

    // getEligibleMetaSortedBucket() returns that bucket, but it fails the re-check for the only
    // measurement offered, so staging returns no batch. The loop must move on to a new bucket
    // rather than spin on the marked one.
    TimeseriesWriteBatches second;
    {
        FailPointEnableBlock forceRecheckRollover("timeseriesForceStagingRecheckRollover");
        stage(
            BSON(_timeField << (windowStart + Minutes{1}) << _metaField << _metaValue << "v" << 2),
            second);
    }
    ASSERT_EQ(second.size(), 1U);
    EXPECT_NE(second[0]->bucketId, first[0]->bucketId);
    EXPECT_EQ(second[0]->measurements.size(), 1U);
}


TEST_F(BucketCatalogTest, StageMetaSortedWritesAllocationFailureLeavesBatchesToAbort) {
    const auto tsOptions = _getTimeseriesOptions(_ns1);
    const Date_t window10 = Date_t::fromMillisSinceEpoch(Milliseconds{Hours{10}}.count());
    const Date_t window11 = window10 + Hours{1};
    const std::vector<BSONObj> measurements{
        BSON(_timeField << window10 << _metaField << _metaValue << "v" << 1),
        BSON(_timeField << window11 << _metaField << _metaValue << "v" << 2),
    };
    std::vector<WriteStageErrorAndIndex> errorsAndIndices;
    auto contexts = buildBatchedInsertContexts(*_bucketCatalog,
                                               _uuid1,
                                               tsOptions,
                                               measurements,
                                               /*startIndex=*/0,
                                               measurements.size(),
                                               /*indices=*/{},
                                               errorsAndIndices);
    ASSERT_TRUE(errorsAndIndices.empty());
    ASSERT_EQ(contexts.size(), 1U);
    auto& ctx = contexts[0];

    // Make every id the allocator will try for the second window unusable, so allocating its bucket
    // fails after the first window's measurement has already been staged.
    const auto first = _bucketCatalog->partitionedBucketIdAllocator.allocateBucketId(
        _uuid1, window11, ctx.key.metadata.toBSON());
    for (int i = 0; i < gTimeseriesInsertMaxRetriesOnDuplicates.load(); ++i) {
        const storage::PartitionedBucketId id(first.getTimePartition(),
                                              first.getMetaIndex(),
                                              first.getTimeIndex(),
                                              first.getCounter() + i);
        freezeBucket(_bucketCatalog->bucketStateRegistry,
                     toBucketId(PartitionedId{_uuid1, id, ctx.key.signature()}));
    }

    TimeseriesWriteBatches writeBatches;
    ASSERT_THROWS_CODE(_stageMetaSortedWrites(ctx, writeBatches), DBException, 14092300);

    // The batch staged before the failure is handed back and still pending, so the caller owns
    // aborting it. The stripe lock was released by the unwind, or aborting would deadlock.
    ASSERT_EQ(writeBatches.size(), 1U);
    EXPECT_FALSE(isWriteBatchFinished(*writeBatches[0]));

    const Status abortStatus{ErrorCodes::InternalError, "test abort"};
    abortWriteBatches(*_bucketCatalog, writeBatches, abortStatus);
    EXPECT_TRUE(isWriteBatchFinished(*writeBatches[0]));
    EXPECT_EQ(getWriteBatchStatus(*writeBatches[0]), abortStatus);

    // The aborted bucket does not block later writes to the same window.
    TimeseriesWriteBatches retry;
    const std::vector<BSONObj> retryMeasurements{measurements[0]};
    auto retryContexts = buildBatchedInsertContexts(*_bucketCatalog,
                                                    _uuid1,
                                                    tsOptions,
                                                    retryMeasurements,
                                                    /*startIndex=*/0,
                                                    retryMeasurements.size(),
                                                    /*indices=*/{},
                                                    errorsAndIndices);
    ASSERT_EQ(retryContexts.size(), 1U);
    _stageMetaSortedWrites(retryContexts[0], retry);
    ASSERT_EQ(retry.size(), 1U);
    EXPECT_NE(retry[0]->bucketId, writeBatches[0]->bucketId);
}

}  // namespace
}  // namespace mongo::timeseries::bucket_catalog
