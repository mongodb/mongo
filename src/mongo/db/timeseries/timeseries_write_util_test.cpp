// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/timeseries_write_util.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/json.h"
#include "mongo/bson/unordered_fields_bsonobj_comparator.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/storage/snapshot.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_identifiers.h"
#include "mongo/db/timeseries/bucket_catalog/execution_stats.h"
#include "mongo/db/timeseries/bucket_catalog/tracking_contexts.h"
#include "mongo/db/timeseries/bucket_compression.h"
#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_options.h"
#include "mongo/db/timeseries/timeseries_test_fixture.h"
#include "mongo/db/timeseries/write_ops/timeseries_write_ops_utils_internal.h"
#include "mongo/logv2/log.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <string>

#include <boost/date_time/posix_time/posix_time.hpp>
#include <boost/date_time/posix_time/time_parsers.hpp>
#include <boost/optional/optional.hpp>

using namespace std::literals::string_view_literals;

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

using namespace std::literals::string_view_literals;
namespace mongo::timeseries {
namespace {

class TimeseriesWriteUtilTest : public TimeseriesTestFixture {
protected:
    std::shared_ptr<bucket_catalog::WriteBatch> generateBatch(
        const UUID& uuid, bucket_catalog::BucketMetadata bucketMetadata) {
        OID oid = OID::createFromString("629e1e680958e279dc29a517"sv);
        std::uint8_t stripe = 0;
        bucket_catalog::BucketId bucketId(uuid, oid, stripe);
        auto opId = 0;
        auto collectionStats = std::make_shared<bucket_catalog::ExecutionStats>();
        bucket_catalog::ExecutionStatsController stats(collectionStats, _globalStats);
        return std::make_shared<bucket_catalog::WriteBatch>(
            _trackingContexts,
            bucketId,
            bucket_catalog::BucketKey{uuid, std::move(bucketMetadata)},
            opId,
            stats,
            _timeField);
    }

    std::shared_ptr<bucket_catalog::WriteBatch> generateBatch(const UUID& uuid) {
        return generateBatch(
            uuid,
            {bucket_catalog::getTrackingContext(_trackingContexts,
                                                bucket_catalog::TrackingScope::kOpenBucketsByKey),
             {},
             boost::none});
    }

protected:
    bucket_catalog::TrackingContexts _trackingContexts;

private:
    bucket_catalog::ExecutionStats _globalStats;
};

TEST_F(TimeseriesWriteUtilTest, MakeNewBucketFromWriteBatch) {
    // Builds a write batch.
    auto batch = generateBatch(UUID::gen());
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":1,"b":1})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":2,"b":2})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3})")};
    batch->measurements = {measurements.begin(), measurements.end()};
    batch->min = fromjson(R"({"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1})");
    batch->max = fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3})");

    // Makes the new document for write.
    auto newDoc =
        timeseries::write_ops_utils::makeNewDocumentForWrite(_nsNoMeta, batch, /*metadata=*/{})
            .uncompressedBucket;

    // Checks the measurements are stored in the bucket format.
    const BSONObj bucketDoc = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(newDoc, bucketDoc));
}

TEST_F(TimeseriesWriteUtilTest, MakeNewBucketFromWriteBatchWithMeta) {
    // Builds a write batch.
    auto batch = generateBatch(UUID::gen());
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"meta":{"tag":1},"a":1,"b":1})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"meta":{"tag":1},"a":2,"b":2})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"meta":{"tag":1},"a":3,"b":3})")};
    batch->measurements = {measurements.begin(), measurements.end()};
    batch->min = fromjson(R"({"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1})");
    batch->max = fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3})");
    auto metadata = fromjson(R"({"meta":{"tag":1}})");

    // Makes the new document for write.
    auto newDoc = timeseries::write_ops_utils::makeNewDocumentForWrite(_ns1, batch, metadata)
                      .uncompressedBucket;

    // Checks the measurements are stored in the bucket format.
    const BSONObj bucketDoc = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "meta":{"tag":1},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(newDoc, bucketDoc));
}

TEST_F(TimeseriesWriteUtilTest, MakeNewCompressedBucketFromWriteBatch) {
    // Builds a write batch with out-of-order time to verify that bucket compression sorts by time.
    auto batch = generateBatch(UUID::gen());
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":1,"b":1})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:50.000Z"},"a":3,"b":3})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:40.000Z"},"a":2,"b":2})")};
    batch->measurements = {measurements.begin(), measurements.end()};
    batch->min = fromjson(R"({"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1})");
    batch->max = fromjson(R"({"time":{"$date":"2022-06-06T15:34:50.000Z"},"a":3,"b":3})");

    // Makes the new compressed document for write.
    auto bucketDoc =
        timeseries::write_ops_utils::makeNewDocumentForWrite(_nsNoMeta, batch, /*metadata=*/{});

    // makeNewDocumentForWrite() can return the uncompressed bucket if an error was encountered
    // during compression. Check that compression was successful.
    ASSERT(!bucketDoc.compressionFailed);
    EXPECT_EQ(timeseries::kTimeseriesControlCompressedSortedVersion,
              bucketDoc.compressedBucket->getObjectField(timeseries::kBucketControlFieldName)
                  .getIntField(timeseries::kBucketControlVersionFieldName));

    auto decompressedDoc = decompressBucket(*bucketDoc.compressedBucket);
    ASSERT(decompressedDoc);

    // Checks the measurements are stored in the bucket format.
    const BSONObj expectedDoc = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:50.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:40.000Z"},
                            "2":{"$date":"2022-06-06T15:34:50.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(*decompressedDoc, expectedDoc));
}

TEST_F(TimeseriesWriteUtilTest, MakeNewCompressedBucketFromWriteBatchWithMeta) {
    // Builds a write batch with out-of-order time to verify that bucket compression sorts by time.
    auto batch = generateBatch(UUID::gen());
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"meta":{"tag":1},"a":1,"b":1})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:50.000Z"},"meta":{"tag":1},"a":3,"b":3})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:40.000Z"},"meta":{"tag":1},"a":2,"b":2})")};
    batch->measurements = {measurements.begin(), measurements.end()};
    batch->min = fromjson(R"({"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1})");
    batch->max = fromjson(R"({"time":{"$date":"2022-06-06T15:34:50.000Z"},"a":3,"b":3})");
    auto metadata = fromjson(R"({"meta":{"tag":1}})");

    // Makes the new compressed document for write.
    auto bucketDoc = timeseries::write_ops_utils::makeNewDocumentForWrite(_ns1, batch, metadata);

    // makeNewDocumentForWrite() can return the uncompressed bucket if an error was encountered
    // during compression. Check that compression was successful.
    ASSERT(!bucketDoc.compressionFailed);
    EXPECT_EQ(timeseries::kTimeseriesControlCompressedSortedVersion,
              bucketDoc.compressedBucket->getObjectField(timeseries::kBucketControlFieldName)
                  .getIntField(timeseries::kBucketControlVersionFieldName));

    auto decompressedDoc = decompressBucket(*bucketDoc.compressedBucket);
    ASSERT(decompressedDoc);

    // Checks the measurements are stored in the bucket format.
    const BSONObj expectedDoc = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:50.000Z"},"a":3,"b":3}},
            "meta":{"tag":1},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:40.000Z"},
                            "2":{"$date":"2022-06-06T15:34:50.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(*decompressedDoc, expectedDoc));
}

TEST_F(TimeseriesWriteUtilTest, MakeNewBucketFromMeasurements) {
    UUID uuid = UUID::gen();
    OID oid = OID::createFromString("629e1e680958e279dc29a517"sv);
    TimeseriesOptions options("time");
    options.setGranularity(BucketGranularityEnum::Seconds);
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":1,"b":1})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":2,"b":2})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:33:30.000Z"},"a":3,"b":3})")};

    // Makes the new document for write.
    auto newDoc = timeseries::write_ops_utils::makeNewDocumentForWrite(_nsNoMeta,
                                                                       uuid,
                                                                       oid,
                                                                       measurements,
                                                                       /*metadata=*/{},
                                                                       options,
                                                                       /*comparator=*/nullptr,
                                                                       boost::none)
                      .uncompressedBucket;

    // Checks the measurements are stored in the bucket format.
    const BSONObj bucketDoc = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:33:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:33:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(newDoc, bucketDoc));
}

TEST_F(TimeseriesWriteUtilTest, MakeNewBucketFromMeasurementsWithMeta) {
    UUID uuid = UUID::gen();
    OID oid = OID::createFromString("629e1e680958e279dc29a517"sv);
    TimeseriesOptions options("time");
    options.setGranularity(BucketGranularityEnum::Seconds);
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"meta":{"tag":1},"a":1,"b":1})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"meta":{"tag":1},"a":2,"b":2})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:33:30.000Z"},"meta":{"tag":1},"a":3,"b":3})")};
    auto metadata = fromjson(R"({"meta":{"tag":1}})");

    // Makes the new document for write.
    auto newDoc =
        timeseries::write_ops_utils::makeNewDocumentForWrite(
            _ns1, uuid, oid, measurements, metadata, options, /*comparator=*/nullptr, boost::none)
            .uncompressedBucket;

    // Checks the measurements are stored in the bucket format.
    const BSONObj bucketDoc = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:33:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "meta":{"tag":1},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:33:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(newDoc, bucketDoc));
}

/**
 * Test that makeTimeseriesCompressedDiffUpdateOpFromBatch returns the expected diff object when
 * inserting measurements into a compressed bucket, and that out-of-order
 * measurements cause a bucket to upgraded to a v3 bucket.
 */
TEST_F(TimeseriesWriteUtilTest, MakeTimeseriesCompressedDiffUpdateOpFromBatch) {
    // Builds a write batch for an update and sets the decompressed field of the batch.
    auto batch = generateBatch(UUID::gen());
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4})"),
    };

    batch->min = fromjson(R"({"u": {"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0}})");
    batch->max = fromjson(R"({"u": {"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4}})");
    batch->measurements = {measurements.begin(), measurements.end()};

    const BSONObj uncompressedPreImage = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:31.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:33.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:31.000Z"},
                            "1":{"$date":"2022-06-06T15:34:32.000Z"},
                            "2":{"$date":"2022-06-06T15:34:33.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    const auto preImageCompressionResult =
        timeseries::compressBucket(uncompressedPreImage,
                                   _timeField,
                                   _nsNoMeta,
                                   /*validateDecompression=*/true);
    ASSERT_TRUE(preImageCompressionResult.compressedBucket);

    batch->numPreviouslyCommittedMeasurements = 3;
    BSONObj bucketDataDoc =
        preImageCompressionResult.compressedBucket->getObjectField(kBucketDataFieldName).getOwned();
    batch->measurementMap.initBuilders(bucketDataDoc, batch->numPreviouslyCommittedMeasurements);

    const BSONObj expectedDiff = fromjson(
        R"({
        "scontrol":{"u":{"count":5,"version":3},
                    "smin":{"u":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0}},
                    "smax":{"u":{"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4}}},
        "sdata":{
            "b":{"time":{"o":10,"d":{"$binary":"gAt9AAD8fGBtAA==","$type":"00"}},
                 "a":{"o":6,"d":{"$binary":"gCsAEAAUABAAAA==","$type":"00"}},
                 "b":{"o":6,"d":{"$binary":"gCsAEAAUABAAAA==","$type":"00"}}}}
        })");

    auto request = write_ops_utils::makeTimeseriesCompressedDiffUpdateOpFromBatch(
        _opCtx, batch, _resolveTimeseriesNss(_nsNoMeta));
    auto& updates = request.getUpdates();

    ASSERT_EQ(updates.size(), 1);
    // The update command request should return the document diff of the batch applied on the pre
    // image.
    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(updates[0].getU().getDiff(), expectedDiff));
}

/**
 * Test that makeTimeseriesCompressedDiffUpdateOpFromBatch returns the expected diff object when
 * inserting measurements with meta fields into a compressed bucket, and that out-of-order
 * measurements cause a bucket to upgraded to a v3 bucket.
 */
TEST_F(TimeseriesWriteUtilTest, MakeTimeseriesCompressedDiffUpdateOpFromBatchWithMeta) {
    const BSONObj uncompressedPreImage = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:31.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:33.000Z"},"a":3,"b":3}},
            "meta":{"tag":1},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:31.000Z"},
                            "1":{"$date":"2022-06-06T15:34:32.000Z"},
                            "2":{"$date":"2022-06-06T15:34:33.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    // Builds a write batch for an update and sets the decompressed field of the batch.
    auto batch =
        generateBatch(UUID::gen(),
                      {bucket_catalog::getTrackingContext(
                           _trackingContexts, bucket_catalog::TrackingScope::kOpenBucketsByKey),
                       uncompressedPreImage.getField("meta"),
                       boost::none});
    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"meta":{"tag":1},"a":0,"b":0})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:34.000Z"},"meta":{"tag":1},"a":4,"b":4})"),
    };

    batch->min = fromjson(R"({"u": {"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0}})");
    batch->max = fromjson(R"({"u": {"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4}})");
    batch->measurements = {measurements.begin(), measurements.end()};
    auto metadata = fromjson(R"({"meta":{"tag":1}})");

    const auto preImageCompressionResult =
        timeseries::compressBucket(uncompressedPreImage,
                                   _timeField,
                                   _nsNoMeta,
                                   /*validateDecompression=*/true);
    ASSERT_TRUE(preImageCompressionResult.compressedBucket);

    batch->numPreviouslyCommittedMeasurements = 3;
    BSONObj bucketDataDoc =
        preImageCompressionResult.compressedBucket->getObjectField(kBucketDataFieldName).getOwned();
    batch->measurementMap.initBuilders(bucketDataDoc, batch->numPreviouslyCommittedMeasurements);

    const BSONObj expectedDiff = fromjson(
        R"({
        "scontrol":{"u":{"count":5, "version":3},
                    "smin":{"u":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0}},
                    "smax":{"u":{"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4}}},
        "sdata":{
            "b":{"time":{"o":10,"d":{"$binary":"gAt9AAD8fGBtAA==","$type":"00"}},
                 "a":{"o":6,"d":{"$binary":"gCsAEAAUABAAAA==","$type":"00"}},
                 "b":{"o":6,"d":{"$binary":"gCsAEAAUABAAAA==","$type":"00"}}}}
        })");

    auto request = write_ops_utils::makeTimeseriesCompressedDiffUpdateOpFromBatch(
        _opCtx, batch, _resolveTimeseriesNss(_nsNoMeta));
    auto& updates = request.getUpdates();

    ASSERT_EQ(updates.size(), 1);

    // The update command request should return the document diff of the batch applied on the pre
    // image.
    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(updates[0].getU().getDiff(), expectedDiff));
}

/**
 * Test that makeMetaSortedCompressedDiffUpdateOpFromBatch returns the same diff as the OID-based
 * path for the same data, and that it filters on the encoded PartitionedBucketId.
 */
TEST_F(TimeseriesWriteUtilTest, MakeMetaSortedCompressedDiffUpdateOpFromBatch) {
    const auto collectionUUID = UUID::gen();
    const storage::PartitionedBucketId bucketId{1, 2, 3, 4};
    bucket_catalog::ExecutionStats globalStats;
    bucket_catalog::ExecutionStatsController stats(
        std::make_shared<bucket_catalog::ExecutionStats>(), globalStats);
    auto batch = std::make_shared<bucket_catalog::MetaSortedWriteBatch>(
        _trackingContexts,
        bucket_catalog::PartitionedId(
            collectionUUID, bucketId, bucket_catalog::BucketKey::Signature{}),
        bucket_catalog::BucketKey{
            collectionUUID,
            {bucket_catalog::getTrackingContext(_trackingContexts,
                                                bucket_catalog::TrackingScope::kOpenBucketsByKey),
             {},
             boost::none}},
        OperationId{},
        stats,
        _timeField);

    const std::vector<BSONObj> measurements = {
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0})"),
        fromjson(R"({"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4})"),
    };
    batch->min = fromjson(R"({"u": {"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0}})");
    batch->max = fromjson(R"({"u": {"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4}})");
    batch->measurements = {measurements.begin(), measurements.end()};

    const BSONObj uncompressedPreImage = fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:31.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:33.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:31.000Z"},
                            "1":{"$date":"2022-06-06T15:34:32.000Z"},
                            "2":{"$date":"2022-06-06T15:34:33.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    const auto preImageCompressionResult = timeseries::compressBucket(
        uncompressedPreImage, _timeField, _nsNoMeta, /*validateDecompression=*/true);
    ASSERT_TRUE(preImageCompressionResult.compressedBucket);

    batch->numPreviouslyCommittedMeasurements = 3;
    BSONObj bucketDataDoc =
        preImageCompressionResult.compressedBucket->getObjectField(kBucketDataFieldName).getOwned();
    batch->measurementMap.initBuilders(bucketDataDoc, batch->numPreviouslyCommittedMeasurements);

    // Identical to the expected diff of the OID-based test for the same data.
    const BSONObj expectedDiff = fromjson(
        R"({
        "scontrol":{"u":{"count":5,"version":3},
                    "smin":{"u":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":0,"b":0}},
                    "smax":{"u":{"time":{"$date":"2022-06-06T15:34:34.000Z"},"a":4,"b":4}}},
        "sdata":{
            "b":{"time":{"o":10,"d":{"$binary":"gAt9AAD8fGBtAA==","$type":"00"}},
                 "a":{"o":6,"d":{"$binary":"gCsAEAAUABAAAA==","$type":"00"}},
                 "b":{"o":6,"d":{"$binary":"gCsAEAAUABAAAA==","$type":"00"}}}}
        })");

    auto request = write_ops_utils::makeMetaSortedCompressedDiffUpdateOpFromBatch(
        batch, _resolveTimeseriesNss(_nsNoMeta));
    auto& updates = request.getUpdates();

    ASSERT_EQ(updates.size(), 1);
    ASSERT_EQ(request.getCollectionUUID(), collectionUUID);
    ASSERT_BSONOBJ_EQ(updates[0].getQ(), BSON(kBucketIdFieldName << bucketId));
    ASSERT_FALSE(updates[0].getU().verifierFunction);
    UnorderedFieldsBSONObjComparator comparator;
    EXPECT_EQ(0, comparator.compare(updates[0].getU().getDiff(), expectedDiff));
}

TEST_F(TimeseriesWriteUtilTest, PerformAtomicDelete) {
    // Inserts a bucket document.
    const BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    OID bucketId = OID::createFromString("629e1e680958e279dc29a517"sv);
    auto recordId = record_id_helpers::keyForOID(bucketId);

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc));
        wunit.commit();
    }

    // Deletes the bucket document.
    {
        mongo::write_ops::DeleteOpEntry deleteEntry(BSON("_id" << bucketId), false);
        mongo::write_ops::DeleteCommandRequest op(_resolveTimeseriesNss(_nsNoMeta), {deleteEntry});

        mongo::write_ops::WriteCommandRequestBase base;
        base.setBypassDocumentValidation(true);
        base.setStmtIds(std::vector<StmtId>{kUninitializedStmtId});

        op.setWriteCommandRequestBase(std::move(base));

        ASSERT_DOES_NOT_THROW(
            performAtomicWrites(_opCtx,
                                *autoColl,
                                recordId,
                                std::variant<mongo::write_ops::UpdateCommandRequest,
                                             mongo::write_ops::DeleteCommandRequest>{op},
                                {},
                                {},
                                /*fromMigrate=*/false,
                                /*stmtId=*/kUninitializedStmtId));
    }

    // Checks the document is removed.
    {
        Snapshotted<BSONObj> doc;
        bool found = autoColl->findDoc(_opCtx, recordId, &doc);
        EXPECT_FALSE(found);
    }
}

TEST_F(TimeseriesWriteUtilTest, PerformAtomicUpdate) {
    // Inserts a bucket document.
    const BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    OID bucketId = OID::createFromString("629e1e680958e279dc29a517"sv);
    auto recordId = record_id_helpers::keyForOID(bucketId);

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc));
        wunit.commit();
    }

    // Replaces the bucket document.
    const BSONObj replaceDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":3,"b":3},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":3},
                    "b":{"0":3}}})");

    {
        mongo::write_ops::UpdateModification u(replaceDoc);
        mongo::write_ops::UpdateOpEntry update(BSON("_id" << bucketId), std::move(u));
        mongo::write_ops::UpdateCommandRequest op(_resolveTimeseriesNss(_nsNoMeta), {update});

        mongo::write_ops::WriteCommandRequestBase base;
        base.setBypassDocumentValidation(true);
        base.setStmtIds(std::vector<StmtId>{kUninitializedStmtId});

        op.setWriteCommandRequestBase(std::move(base));

        ASSERT_DOES_NOT_THROW(
            performAtomicWrites(_opCtx,
                                *autoColl,
                                recordId,
                                std::variant<mongo::write_ops::UpdateCommandRequest,
                                             mongo::write_ops::DeleteCommandRequest>{op},
                                {},
                                {},
                                /*fromMigrate=*/false,
                                /*stmtId=*/kUninitializedStmtId));
    }

    // Checks the document is updated.
    {
        Snapshotted<BSONObj> doc;
        bool found = autoColl->findDoc(_opCtx, recordId, &doc);

        EXPECT_TRUE(found);
        UnorderedFieldsBSONObjComparator comparator;
        EXPECT_EQ(0, comparator.compare(doc.value(), replaceDoc));
    }
}

TEST_F(TimeseriesWriteUtilTest, PerformAtomicDeleteAndInsert) {
    // Inserts a bucket document.
    const BSONObj bucketDoc1 = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    OID bucketId1 = bucketDoc1["_id"].OID();
    auto recordId1 = record_id_helpers::keyForOID(bucketId1);

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc1));
        wunit.commit();
    }

    // Deletes the bucket document and inserts a new bucket document.
    const BSONObj bucketDoc2 = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a518"},
                "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},
                                              "a":10,
                                              "b":10},
                                       "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},
                                              "a":30,
                                              "b":30}},
                "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                                "1":{"$date":"2022-06-06T15:34:30.000Z"},
                                "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                        "a":{"0":10,"1":20,"2":30},
                        "b":{"0":10,"1":20,"2":30}}})");
    OID bucketId2 = bucketDoc2["_id"].OID();
    auto recordId2 = record_id_helpers::keyForOID(bucketId2);
    {
        mongo::write_ops::DeleteOpEntry deleteEntry(BSON("_id" << bucketId1), false);
        mongo::write_ops::DeleteCommandRequest deleteOp(_resolveTimeseriesNss(_nsNoMeta),
                                                        {deleteEntry});
        mongo::write_ops::WriteCommandRequestBase base;
        base.setBypassDocumentValidation(true);
        base.setStmtIds(std::vector<StmtId>{kUninitializedStmtId});
        deleteOp.setWriteCommandRequestBase(base);

        mongo::write_ops::InsertCommandRequest insertOp(_resolveTimeseriesNss(_nsNoMeta),
                                                        {bucketDoc2});
        insertOp.setWriteCommandRequestBase(base);

        ASSERT_DOES_NOT_THROW(
            performAtomicWrites(_opCtx,
                                *autoColl,
                                recordId1,
                                std::variant<mongo::write_ops::UpdateCommandRequest,
                                             mongo::write_ops::DeleteCommandRequest>{deleteOp},
                                {insertOp},
                                {},
                                /*fromMigrate=*/false,
                                /*stmtId=*/kUninitializedStmtId));
    }

    // Checks document1 is removed and document2 is added.
    {
        Snapshotted<BSONObj> doc;
        bool found = autoColl->findDoc(_opCtx, recordId1, &doc);
        EXPECT_FALSE(found);

        found = autoColl->findDoc(_opCtx, recordId2, &doc);
        EXPECT_TRUE(found);
        UnorderedFieldsBSONObjComparator comparator;
        EXPECT_EQ(0, comparator.compare(doc.value(), bucketDoc2));
    }
}

TEST_F(TimeseriesWriteUtilTest, PerformAtomicUpdateAndInserts) {
    // Inserts a bucket document.
    const BSONObj bucketDoc1 = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "meta":1,
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    OID bucketId1 = bucketDoc1["_id"].OID();
    auto recordId1 = record_id_helpers::keyForOID(bucketId1);

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc1));
        wunit.commit();
    }

    // Updates the bucket document and inserts two new bucket documents.
    const BSONObj replaceDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":3,"b":3},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "meta":1,
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":3},
                    "b":{"0":3}}})");
    const BSONObj bucketDoc2 = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a518"},
                "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},
                                              "a":1,
                                              "b":1},
                                       "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},
                                              "a":1,
                                              "b":1}},
                "meta":2,
                "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"}},
                        "a":{"0":1},
                        "b":{"0":1}}})");
    OID bucketId2 = bucketDoc2["_id"].OID();
    auto recordId2 = record_id_helpers::keyForOID(bucketId2);
    const BSONObj bucketDoc3 = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a519"},
                "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},
                                              "a":2,
                                              "b":2},
                                       "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},
                                              "a":2,
                                              "b":2}},
                "meta":3,
                "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"}},
                        "a":{"0":2},
                        "b":{"0":2}}})");
    OID bucketId3 = bucketDoc3["_id"].OID();
    auto recordId3 = record_id_helpers::keyForOID(bucketId3);
    {
        mongo::write_ops::UpdateModification u(replaceDoc);
        mongo::write_ops::UpdateOpEntry update(BSON("_id" << bucketId1), std::move(u));
        mongo::write_ops::UpdateCommandRequest updateOp(_resolveTimeseriesNss(_nsNoMeta), {update});
        mongo::write_ops::WriteCommandRequestBase base;
        base.setBypassDocumentValidation(true);
        base.setStmtIds(std::vector<StmtId>{kUninitializedStmtId});
        updateOp.setWriteCommandRequestBase(base);

        mongo::write_ops::InsertCommandRequest insertOp1(_resolveTimeseriesNss(_nsNoMeta),
                                                         {bucketDoc2});
        insertOp1.setWriteCommandRequestBase(base);
        mongo::write_ops::InsertCommandRequest insertOp2(_resolveTimeseriesNss(_nsNoMeta),
                                                         {bucketDoc3});
        insertOp2.setWriteCommandRequestBase(base);

        ASSERT_DOES_NOT_THROW(
            performAtomicWrites(_opCtx,
                                *autoColl,
                                recordId1,
                                std::variant<mongo::write_ops::UpdateCommandRequest,
                                             mongo::write_ops::DeleteCommandRequest>{updateOp},
                                {insertOp1, insertOp2},
                                {},
                                /*fromMigrate=*/false,
                                /*stmtId=*/kUninitializedStmtId));
    }

    // Checks document1 is updated and document2 and document3 are added.
    {
        Snapshotted<BSONObj> doc;
        bool found = autoColl->findDoc(_opCtx, recordId1, &doc);
        EXPECT_TRUE(found);
        UnorderedFieldsBSONObjComparator comparator;
        EXPECT_EQ(0, comparator.compare(doc.value(), replaceDoc));

        found = autoColl->findDoc(_opCtx, recordId2, &doc);
        EXPECT_TRUE(found);
        EXPECT_EQ(0, comparator.compare(doc.value(), bucketDoc2));

        found = autoColl->findDoc(_opCtx, recordId3, &doc);
        EXPECT_TRUE(found);
        EXPECT_EQ(0, comparator.compare(doc.value(), bucketDoc3));
    }
}

TEST_F(TimeseriesWriteUtilTest, PerformAtomicWritesForUserDelete) {
    // Inserts a bucket document.
    const BSONObj uncompressedDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"66e1d884953633cfd2c479f2"},
            "control":{"version":1,"min":{"time":{"$date":"2024-09-11T17:51:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2024-09-11T17:53:18.428Z"},"a":3,"b":3},
                                   "count":3},
            "data":{"time":{"0":{"$date":"2024-09-11T17:51:30.000Z"},
                            "1":{"$date":"2024-09-11T17:52:12.000Z"},
                            "2":{"$date":"2024-09-11T17:53:18.428Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    CompressionResult compressionResult = compressBucket(uncompressedDoc,
                                                         _timeField,
                                                         _nsNoMeta,
                                                         /*validateDecompression=*/true);
    const BSONObj& bucketDoc = compressionResult.compressedBucket.value();
    auto minTime = bucketDoc.getObjectField(kBucketControlFieldName)
                       .getObjectField(kBucketControlMinFieldName)
                       .getField("time")
                       .Date();
    OID bucketId = bucketDoc["_id"].OID();
    auto recordId = record_id_helpers::keyForOID(bucketId);

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc));
        wunit.commit();
    }

    // Deletes two measurements from the bucket. This includes deleting the earliest measurement. We
    // should check that the minTime of the bucket does not get changed in spite of this.
    {
        ASSERT_DOES_NOT_THROW(performAtomicWritesForDelete(
            _opCtx,
            *autoColl,
            recordId,
            {::mongo::fromjson(R"({"time":{"$date":"2024-09-11T17:53:18.428Z"},"a":3,"b":3})")},
            /*fromMigrate=*/false,
            /*stmtId=*/kUninitializedStmtId,
            minTime));
    }

    // Checks only one measurement is left in the bucket. Ensure that the time of the last remaining
    // measurement has not changed, and that our bucket's control.min.time has not changed.
    {
        const BSONObj uncompressedReplaceDoc = ::mongo::fromjson(
            R"({"_id":{"$oid":"66e1d884953633cfd2c479f2"},
            "control":{"version":1,"min":{"time":{"$date":"2024-09-11T17:51:00.000Z"},"a":3,"b":3},
                                   "max":{"time":{"$date":"2024-09-11T17:53:18.428Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2024-09-11T17:53:18.428Z"}},
                    "a":{"0":3},
                    "b":{"0":3}}})");
        // As part of this test we are checking that deleting the earliest measurements in a bucket
        // does not impact the bucket's control.min time-field. To verify that this was done here,
        // let's check that the remaining measurement's rounded time is not equal to the current
        // control.min time. That way, we'll know that if we were incorrectly updating the
        // control.min time to be the min time of the remaining measurement, it would not be the
        // same time as it was when it was based on the true earliest (now-deleted) measurement.
        // TODO (SERVER-94872): Revisit this behavior, we may no longer need this check.
        auto remainingMeasurementMinTime =
            roundTimestampToGranularity(uncompressedReplaceDoc.getObjectField(kBucketDataFieldName)
                                            .getObjectField("time")
                                            .getField("0")
                                            .Date(),
                                        _getTimeseriesOptions(_nsNoMeta));
        auto controlMinTime = uncompressedReplaceDoc.getObjectField(kBucketControlFieldName)
                                  .getObjectField(kBucketControlMinFieldName)
                                  .getField("time")
                                  .Date();
        EXPECT_NE(remainingMeasurementMinTime, controlMinTime);
        CompressionResult compressionResult = compressBucket(uncompressedReplaceDoc,
                                                             _timeField,
                                                             _nsNoMeta,
                                                             /*validateDecompression=*/true);
        const BSONObj& replaceDoc = compressionResult.compressedBucket.value();

        Snapshotted<BSONObj> doc;
        bool found = autoColl->findDoc(_opCtx, recordId, &doc);

        EXPECT_TRUE(found);
        UnorderedFieldsBSONObjComparator comparator;
        EXPECT_EQ(0, comparator.compare(doc.value(), replaceDoc));
    }

    // Deletes the last measurement from the bucket.
    {
        ASSERT_DOES_NOT_THROW(performAtomicWritesForDelete(_opCtx,
                                                           *autoColl,
                                                           recordId,
                                                           {},
                                                           /*fromMigrate=*/false,
                                                           /*stmtId=*/kUninitializedStmtId,
                                                           minTime));
    }

    // Checks the document is removed.
    {
        Snapshotted<BSONObj> doc;
        bool found = autoColl->findDoc(_opCtx, recordId, &doc);
        EXPECT_FALSE(found);
    }
}

TEST_F(TimeseriesWriteUtilTest, PerformAtomicWritesForUserUpdate) {
    // Inserts a bucket document.
    const BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":2,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3},
                                   "count":3},
            "data":{"time":{"$binary":"CQBwO6c5gQEAAIANAAAAAAAAAAA=","$type":"07"},
                    "a":{"$binary":"AQAAAAAAAADwP5AtAAAACAAAAAA=","$type":"07"},
                    "b":{"$binary":"AQAAAAAAAADwP5AtAAAACAAAAAA=","$type":"07"}}})");
    OID bucketId = bucketDoc["_id"].OID();
    auto recordId = record_id_helpers::keyForOID(bucketId);
    auto minTime =
        bucketDoc.getObjectField("control").getObjectField("min").getField("time").Date();

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc));
        wunit.commit();
    }

    // Updates two measurements from the bucket.
    {
        std::vector<BSONObj> unchangedMeasurements{
            ::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":2,"b":2})")};
        std::set<bucket_catalog::BucketId> bucketIds{};
        bucket_catalog::BucketCatalog sideBucketCatalog{
            1, getTimeseriesIdleBucketExpiryMemoryUsageThresholdBytes};
        ASSERT_DOES_NOT_THROW(performAtomicWritesForUpdate(
            _opCtx,
            *autoColl,
            recordId,
            unchangedMeasurements,
            {::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":10,"b":10})"),
             ::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":30,"b":30})")},
            sideBucketCatalog,
            /*fromMigrate=*/false,
            /*stmtId=*/kUninitializedStmtId,
            &bucketIds,
            minTime));
        EXPECT_EQ(bucketIds.size(), 1);
    }

    // Checks only one measurement is left in the original bucket and a new document was inserted.
    {
        const BSONObj replaceDoc = ::mongo::fromjson(
            R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":2,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":2,"b":2},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":2,"b":2},
                                   "count":1},
            "data":{"time":{"$binary":"CQBwO6c5gQEAAAA=","$type":"07"},
                    "a":{"$binary":"EAACAAAAAA==","$type":"07"},
                    "b":{"$binary":"EAACAAAAAA==","$type":"07"}}})");
        Snapshotted<BSONObj> doc;
        bool found = autoColl->findDoc(_opCtx, recordId, &doc);

        EXPECT_TRUE(found);
        UnorderedFieldsBSONObjComparator comparator;
        EXPECT_EQ(0, comparator.compare(doc.value(), replaceDoc));

        EXPECT_EQ(2, autoColl->numRecords(_opCtx));
    }
}

TEST_F(TimeseriesWriteUtilTest, TrackInsertedBuckets) {
    // Inserts a bucket document.
    const BSONObj bucketDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"629e1e680958e279dc29a517"},
            "control":{"version":1,"min":{"time":{"$date":"2022-06-06T15:34:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3}},
            "data":{"time":{"0":{"$date":"2022-06-06T15:34:30.000Z"},
                            "1":{"$date":"2022-06-06T15:34:30.000Z"},
                            "2":{"$date":"2022-06-06T15:34:30.000Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");
    OID bucketId = bucketDoc["_id"].OID();
    auto recordId = record_id_helpers::keyForOID(bucketId);
    auto minTime =
        bucketDoc.getObjectField("control").getObjectField("min").getField("time").Date();

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc));
        wunit.commit();
    }

    std::set<bucket_catalog::BucketId> bucketIds{};
    bucket_catalog::BucketCatalog sideBucketCatalog{
        1, getTimeseriesIdleBucketExpiryMemoryUsageThresholdBytes};

    // Updates one measurement. One new bucket is created.
    {
        std::vector<BSONObj> unchangedMeasurements{
            ::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":2,"b":2})"),
            ::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3})")};

        ASSERT_DOES_NOT_THROW(performAtomicWritesForUpdate(
            _opCtx,
            *autoColl,
            recordId,
            unchangedMeasurements,
            {::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":10,"b":10})")},
            sideBucketCatalog,
            /*fromMigrate=*/false,
            /*stmtId=*/kUninitializedStmtId,
            &bucketIds,
            minTime));
        EXPECT_EQ(bucketIds.size(), 1);
    }

    // Updates another measurement. No new bucket should be created.
    {
        std::vector<BSONObj> unchangedMeasurements{
            ::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":3,"b":3})")};

        ASSERT_DOES_NOT_THROW(performAtomicWritesForUpdate(
            _opCtx,
            *autoColl,
            recordId,
            unchangedMeasurements,
            {::mongo::fromjson(R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":20,"b":20})")},
            sideBucketCatalog,
            /*fromMigrate=*/false,
            /*stmtId=*/kUninitializedStmtId,
            &bucketIds,
            minTime));
        EXPECT_EQ(bucketIds.size(), 1);
    }

    // Updates the last measurement with different schema. One more bucket is created.
    {
        std::vector<BSONObj> unchangedMeasurements{};

        ASSERT_DOES_NOT_THROW(performAtomicWritesForUpdate(
            _opCtx,
            *autoColl,
            recordId,
            unchangedMeasurements,
            {::mongo::fromjson(
                R"({"time":{"$date":"2022-06-06T15:34:30.000Z"},"a":"30","b":"30"})")},
            sideBucketCatalog,
            /*fromMigrate=*/false,
            /*stmtId=*/kUninitializedStmtId,
            &bucketIds,
            minTime));
        EXPECT_EQ(bucketIds.size(), 2);
    }
}

// Verifies that the debug-only invariant in updateTimeseriesDocument fires when a user delete
// would change control.min.time. This is the path SERVER-94559 regressed on: deleting the
// earliest measurement and recomputing (rather than preserving) the bucket's minimum time. For
// collections sharded on time, control.min.time is the shard key, so silently changing it would
// orphan the bucket. The companion insert-path invariant is covered by
// PerformAtomicTimeseriesWritesInvariantFailsWhenControlMinTimeChanges in
// timeseries_write_ops_test.cpp.
#ifdef MONGO_CONFIG_DEBUG_BUILD
using TimeseriesWriteUtilDeathTest = TimeseriesWriteUtilTest;
DEATH_TEST_F(TimeseriesWriteUtilDeathTest,
             PerformAtomicWritesForDeleteInvariantFailsWhenControlMinTimeChanges,
             "control.min.time must not change in a bucket update") {
    // Inserts a bucket whose control.min.time is 2024-09-11T17:51:00.
    const BSONObj uncompressedDoc = ::mongo::fromjson(
        R"({"_id":{"$oid":"66e1d884953633cfd2c479f2"},
            "control":{"version":1,"min":{"time":{"$date":"2024-09-11T17:51:00.000Z"},"a":1,"b":1},
                                   "max":{"time":{"$date":"2024-09-11T17:53:18.428Z"},"a":3,"b":3},
                                   "count":3},
            "data":{"time":{"0":{"$date":"2024-09-11T17:51:30.000Z"},
                            "1":{"$date":"2024-09-11T17:52:12.000Z"},
                            "2":{"$date":"2024-09-11T17:53:18.428Z"}},
                    "a":{"0":1,"1":2,"2":3},
                    "b":{"0":1,"1":2,"2":3}}})");

    CompressionResult compressionResult = compressBucket(uncompressedDoc,
                                                         _timeField,
                                                         _nsNoMeta,
                                                         /*validateDecompression=*/true);
    const BSONObj& bucketDoc = compressionResult.compressedBucket.value();
    auto originalMinTime = bucketDoc.getObjectField(kBucketControlFieldName)
                               .getObjectField(kBucketControlMinFieldName)
                               .getField("time")
                               .Date();
    OID bucketId = bucketDoc["_id"].OID();
    auto recordId = record_id_helpers::keyForOID(bucketId);

    AutoGetCollection autoColl(_opCtx, _resolveTimeseriesNss(_nsNoMeta), LockMode::MODE_IX);
    {
        WriteUnitOfWork wunit{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, *autoColl, bucketDoc));
        wunit.commit();
    }

    // Deletes the earliest measurement but passes a currentMinTime that differs from the bucket's
    // actual minimum. The rebuilt bucket therefore carries a changed control.min.time, which must
    // trip the invariant in updateTimeseriesDocument.
    auto changedMinTime = originalMinTime + Seconds(60);
    ASSERT_NE(changedMinTime, originalMinTime);
    performAtomicWritesForDelete(
        _opCtx,
        *autoColl,
        recordId,
        {::mongo::fromjson(R"({"time":{"$date":"2024-09-11T17:53:18.428Z"},"a":3,"b":3})")},
        /*fromMigrate=*/false,
        /*stmtId=*/kUninitializedStmtId,
        changedMinTime);
}
#endif  // MONGO_CONFIG_DEBUG_BUILD

}  // namespace
}  // namespace mongo::timeseries
