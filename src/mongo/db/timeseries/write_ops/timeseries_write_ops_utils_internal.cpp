// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/write_ops/timeseries_write_ops_utils_internal.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/column/bsoncolumn.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_catalog_helpers.h"
#include "mongo/db/timeseries/bucket_catalog/flat_bson.h"
#include "mongo/db/timeseries/bucket_compression.h"
#include "mongo/db/timeseries/bucket_compression_failure.h"
#include "mongo/db/timeseries/metadata.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_options.h"
#include "mongo/db/timeseries/write_ops/measurement.h"
#include "mongo/db/update/document_diff_applier.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/random.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/testing_proctor.h"
#include "mongo/util/tracking/context.h"

#include <string_view>

#include <boost/iterator/transform_iterator.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo::timeseries::write_ops_utils {

MONGO_FAIL_POINT_DEFINE(timeseriesDataIntegrityCheckFailureInsert);
MONGO_FAIL_POINT_DEFINE(timeseriesDataIntegrityCheckFailureUpdate);

namespace {


// Return a verifierFunction that is used to perform a data integrity check on inserts into
// a compressed column.
doc_diff::VerifierFunc makeVerifierFunction(std::shared_ptr<bucket_catalog::WriteBatch> batch,
                                            OperationSource source) {
    return [measurements = batch->measurements, batch, source](const BSONObj& docToWrite,
                                                               const BSONObj& pre) {
        auto throwCompressionFailure = [&](const BSONObj&) {
            uasserted(timeseries::BucketCompressionFailure(batch->bucketId.collectionUUID,
                                                           batch->bucketId.oid,
                                                           batch->bucketId.keySignature),
                      "Failpoint-triggered data integrity check failure");
        };
        timeseriesDataIntegrityCheckFailureUpdate.executeIf(
            throwCompressionFailure,
            [&source](const BSONObj&) { return source == OperationSource::kTimeseriesUpdate; });
        timeseriesDataIntegrityCheckFailureInsert.executeIf(
            throwCompressionFailure,
            [&source](const BSONObj&) { return source == OperationSource::kTimeseriesInsert; });

        using AddAttrsFn = std::function<void(logv2::DynamicAttributes&)>;
        auto failed = [&measurements, &batch, &docToWrite, &pre](std::string_view reason,
                                                                 AddAttrsFn addAttrsWithoutData,
                                                                 AddAttrsFn addAttrsWithData) {
            logv2::DynamicAttributes attrs;
            attrs.add("reason", reason);
            attrs.add("bucketId", batch->bucketId.oid);
            attrs.add("collectionUUID", batch->bucketId.collectionUUID);
            addAttrsWithoutData(attrs);

            LOGV2_WARNING(
                8807500, "Failed data verification inserting into compressed column", attrs);

            attrs = {};
            auto seqLogDataFields = [](const BSONObj& measurement) {
                return logv2::seqLog(measurement);
            };
            auto measurementsAttr = logv2::seqLog(
                boost::make_transform_iterator(measurements.begin(), seqLogDataFields),
                boost::make_transform_iterator(measurements.end(), seqLogDataFields));
            attrs.add("measurements", measurementsAttr);
            auto preAttr = base64::encode(pre.objdata(), pre.objsize());
            attrs.add("pre", preAttr);
            auto bucketAttr = base64::encode(docToWrite.objdata(), docToWrite.objsize());
            attrs.add("bucket", bucketAttr);
            addAttrsWithData(attrs);

            LOGV2_WARNING_OPTIONS(8807501,
                                  logv2::LogTruncation::Disabled,
                                  "Failed data verification inserting into compressed column",
                                  attrs);

            invariant(!TestingProctor::instance().isEnabled());
            tasserted(timeseries::BucketCompressionFailure(batch->bucketId.collectionUUID,
                                                           batch->bucketId.oid,
                                                           batch->bucketId.keySignature),
                      "Failed data verification inserting into compressed column");
        };

        auto actualMeta = docToWrite.getField(kBucketMetaFieldName);
        auto expectedMeta = batch->bucketKey.metadata.element();
        if (!timeseries::metadata::areMetadataEqual(actualMeta, expectedMeta)) {
            failed(
                "mismatched metaField value",
                [](logv2::DynamicAttributes&) {},
                [&actualMeta, &expectedMeta](logv2::DynamicAttributes& attrs) {
                    attrs.add("expectedMetaFieldValue", expectedMeta);
                    attrs.add("actualMetaFieldValue", actualMeta);
                });
        }

        auto data = docToWrite.getObjectField(kBucketDataFieldName);

        // Iterate through each key-value pair in the data. This is a mapping from String keys
        // representing data field names to a tuple of an iterator on a BSONColumn, the column
        // itself, and a size_t type counter. The iterator allows us to iterate across the
        // BSONColumn as we inspect each element and compare it to the expected value in the actual
        // measurement we inserted. The column is stored to prevent the iterator on it from going
        // out of scope. The std::string_view representation of the binary allows us to log the
        // binary in the case that we encounter an error. The size_t counter represents how many
        // times the iterator has been advanced - this allows us to detect when we didn't have a
        // value set for a field in a particular measurement, so that we can check the corresponding
        // BSONColumn for a skip value.
        StringDataMap<std::tuple<BSONColumn::Iterator, BSONColumn, std::string_view, size_t>>
            fieldsToDataAndNextCountMap;

        // First, populate our map.
        for (auto&& [key, columnValue] : data) {
            int binLength = 0;
            const char* binData = columnValue.binData(binLength);
            // Decompress the binary data for this field.
            try {
                BSONColumn c(binData, binLength);
                auto it = c.begin();
                std::advance(it, batch->numPreviouslyCommittedMeasurements);
                fieldsToDataAndNextCountMap.emplace(
                    key,
                    std::make_tuple(it, std::move(c), std::string_view(binData, binLength), 0));
            } catch (const DBException& e) {
                failed(
                    "exception",
                    [&e](logv2::DynamicAttributes& attrs) { attrs.add("error", e); },
                    [&binData, binLength](logv2::DynamicAttributes& attrs) {
                        auto columnAttr = base64::encode(binData, binLength);
                        attrs.add("column", columnAttr);
                    });
            };
        }
        // Now, iterate through each measurement, and check if the value for each field of the
        // measurement matches with what was compressed. numIterations will keep track of how many
        // measurements we've gone through so far - this is useful because not every measurement
        // necessarily has a value for each field, as this counter allows us to identify when
        // a measurement skipped a value for a field.
        size_t numIterations = 0;
        for (const auto& measurement : measurements) {
            for (const BSONElement& elem : measurement) {
                auto measurementKey = elem.fieldNameStringData();
                // Skip the meta field values because they are not compressed in a BSONColumn, but
                // rather stored uncompressed once in the Bucket.
                if (measurementKey == batch->bucketKey.metadata.getMetaField()) {
                    continue;
                }
                if (!fieldsToDataAndNextCountMap.contains(measurementKey)) {
                    failed(
                        "missing column",
                        [](logv2::DynamicAttributes& attrs) {},
                        [measurementKey](logv2::DynamicAttributes& attrs) {
                            attrs.add("key", measurementKey);
                        });
                }
                auto& [iterator, column, binaryString, nextCount] =
                    fieldsToDataAndNextCountMap.at(measurementKey);
                if (!iterator->binaryEqualValues(elem)) {
                    failed(
                        "value not matching expected",
                        [](logv2::DynamicAttributes& attrs) {},
                        [binaryString = binaryString, measurementKey, &iterator = iterator, elem](
                            logv2::DynamicAttributes& attrs) {
                            auto columnAttr = base64::encode(binaryString);
                            attrs.add("column", columnAttr);
                            attrs.add("key", measurementKey);
                            attrs.add("value", *iterator);
                            attrs.add("expected", elem);
                        });
                }
                ++nextCount;
                ++iterator;
            }
            ++numIterations;
            // Advance the iterators for fields not present in this measurement.
            for (auto& [key, value] : fieldsToDataAndNextCountMap) {
                auto& [iterator, column, binaryString, nextCount] = value;
                // If a value was not present for a field in a measurement, check that the
                // corresponding element in the column is a skip value.
                if (nextCount < numIterations) {
                    invariant(nextCount == numIterations - 1);
                    if (!iterator->eoo()) {
                        failed(
                            "value unexpectedly not EOO",
                            [](logv2::DynamicAttributes& attrs) {},
                            [binaryString = binaryString, key = key, &iterator = iterator](
                                logv2::DynamicAttributes& attrs) {
                                auto columnAttr = base64::encode(binaryString);
                                attrs.add("column", columnAttr);
                                attrs.add("key", key);
                                attrs.add("value", *iterator);
                            });
                    }
                    ++iterator;
                    ++nextCount;
                }
            }
        }
    };
};

// Builds a complete and new bucket document.
write_ops_utils::BucketDocument makeNewDocument(const OID& bucketId,
                                                const BSONObj& metadata,
                                                const BSONObj& min,
                                                const BSONObj& max,
                                                StringDataMap<BSONObjBuilder>& dataBuilders,
                                                std::string_view timeField,
                                                const NamespaceString& nss,
                                                const UUID& collectionUUID,
                                                std::uint32_t keySignature) {
    auto metadataElem = metadata.firstElement();
    BSONObjBuilder builder;
    builder.append("_id", bucketId);
    {
        BSONObjBuilder bucketControlBuilder(builder.subobjStart("control"));
        bucketControlBuilder.append(kBucketControlVersionFieldName,
                                    kTimeseriesControlUncompressedVersion);
        bucketControlBuilder.append(kBucketControlMinFieldName, min);
        bucketControlBuilder.append(kBucketControlMaxFieldName, max);
    }
    if (metadataElem) {
        builder.appendAs(metadataElem, kBucketMetaFieldName);
    }
    {
        BSONObjBuilder bucketDataBuilder(builder.subobjStart(kBucketDataFieldName));
        for (auto& dataBuilder : dataBuilders) {
            bucketDataBuilder.append(dataBuilder.first, dataBuilder.second.obj());
        }
    }

    write_ops_utils::BucketDocument bucketDoc{builder.obj()};

    const bool validateCompression = gValidateTimeseriesCompression.load();
    auto compressed = timeseries::compressBucket(
        bucketDoc.uncompressedBucket, timeField, nss, validateCompression);
    uassert(BucketCompressionFailure(collectionUUID, bucketId, keySignature),
            "Failed to compress time-series bucket",
            compressed.compressedBucket);
    bucketDoc.compressedBucket = std::move(*compressed.compressedBucket);

    return bucketDoc;
}

/**
 * Builds the data field of a bucket document. Computes the min and max fields if necessary. If a
 * minTime is passed in, this means that we want to preserve the currentMinTime in the updated
 * bucket; we will update all min and max values to reflect the new data except for the minTime in
 * this case, which will remain unchanged.
 */
boost::optional<std::pair<BSONObj, BSONObj>> processTimeseriesMeasurements(
    const std::vector<BSONObj>& measurements,
    const BSONObj& metadata,
    StringDataMap<BSONObjBuilder>& dataBuilders,
    const boost::optional<TimeseriesOptions>& options = boost::none,
    const boost::optional<const StringDataComparator*>& comparator = boost::none,
    const boost::optional<Date_t> currentMinTime = boost::none) {
    tracking::Context trackingContext;
    bucket_catalog::MinMax minmax{trackingContext};
    bool computeMinmax = options && comparator;

    auto metadataElem = metadata.firstElement();
    boost::optional<std::string_view> metaFieldName;
    if (metadataElem) {
        metaFieldName = metadataElem.fieldNameStringData();
    }

    DecimalCounter<uint32_t> count;
    for (const auto& doc : measurements) {
        if (computeMinmax) {
            minmax.update(doc, metaFieldName, *comparator);
        }
        for (const auto& elem : doc) {
            auto key = elem.fieldNameStringData();
            if (key == metaFieldName) {
                continue;
            }
            dataBuilders[key].appendAs(elem, count);
        }
        ++count;
    }

    // Rounds the minimum timestamp and updates the min time field.
    if (computeMinmax) {
        auto minTime = (currentMinTime != boost::none)
            ? currentMinTime.get()
            : roundTimestampToGranularity(minmax.min().getField(options->getTimeField()).Date(),
                                          *options);
        auto controlDoc =
            bucket_catalog::buildControlMinTimestampDoc(options->getTimeField(), minTime);
        minmax.update(controlDoc, /*metaField=*/boost::none, *comparator);
        return {{minmax.min(), minmax.max()}};
    }

    return boost::none;
}
}  // namespace


BucketDocument makeNewDocumentForWrite(const NamespaceString& nss,
                                       std::shared_ptr<bucket_catalog::WriteBatch> batch,
                                       const BSONObj& metadata) {
    StringDataMap<BSONObjBuilder> dataBuilders;
    processTimeseriesMeasurements(
        {batch->measurements.begin(), batch->measurements.end()}, metadata, dataBuilders);

    return makeNewDocument(batch->bucketId.oid,
                           metadata,
                           batch->min,
                           batch->max,
                           dataBuilders,
                           batch->timeField,
                           nss,
                           batch->bucketId.collectionUUID,
                           batch->bucketId.keySignature);
}

BucketDocument makeNewDocumentForWrite(
    const NamespaceString& nss,
    const UUID& collectionUUID,
    const OID& bucketId,
    const std::vector<BSONObj>& measurements,
    const BSONObj& metadata,
    const TimeseriesOptions& options,
    const boost::optional<const StringDataComparator*>& comparator,
    const boost::optional<Date_t>& currentMinTime) {
    StringDataMap<BSONObjBuilder> dataBuilders;
    auto minmax = processTimeseriesMeasurements(
        measurements, metadata, dataBuilders, options, comparator, currentMinTime);

    invariant(minmax);

    return makeNewDocument(bucketId,
                           metadata,
                           minmax->first,
                           minmax->second,
                           dataBuilders,
                           options.getTimeField(),
                           nss,
                           collectionUUID,
                           bucket_catalog::getKeySignature(options, collectionUUID, metadata));
}

BSONObj makeBSONColumnDocDiff(
    const BSONColumnBuilder<tracking::Allocator<void>>::BinaryDiff& binaryDiff) {
    return BSON(
        "o" << binaryDiff.offset() << "d"
            << BSONBinData(binaryDiff.data(), binaryDiff.size(), BinDataType::BinDataGeneral));
}

namespace {
void appendBucketControl(BSONObjBuilder* insertBuilder, const bucket_catalog::WriteBatch& batch) {
    BSONObjBuilder bucketControlBuilder(insertBuilder->subobjStart(kBucketControlFieldName));
    bucketControlBuilder.append(kBucketControlVersionFieldName,
                                kTimeseriesControlCompressedSortedVersion);
    bucketControlBuilder.append(kBucketControlMinFieldName, batch.min);
    bucketControlBuilder.append(kBucketControlMaxFieldName, batch.max);
    bucketControlBuilder.append(kBucketControlCountFieldName,
                                static_cast<int32_t>(batch.measurements.size()));
}

void appendBucketData(
    BSONObjBuilder* insertBuilder,
    const std::vector<
        std::pair<std::string_view, BSONColumnBuilder<tracking::Allocator<void>>::BinaryDiff>>&
        intermediates) {
    BSONObjBuilder dataBuilder(insertBuilder->subobjStart(kBucketDataFieldName));
    for (const auto& [fieldName, binData] : intermediates) {
        invariant(binData.offset() == 0,
                  "Intermediate must be called exactly once prior to insert.");
        auto columnBinary = BSONBinData(binData.data(), binData.size(), BinDataType::Column);
        dataBuilder.append(fieldName, columnBinary);
    }
}

// Inserts the batch's measurements, and appropriate skips, into all column builders.
void insertBatchMeasurements(bucket_catalog::WriteBatch& batch) {
    auto metaField = batch.bucketKey.metadata.getMetaField();
    for (const auto& measurement : batch.measurements) {
        batch.measurementMap.insertOne(measurement, metaField);
    }
}

// Inserts the batch's measurements into its column builders and returns the intermediate
// binaries, recording the compressed size delta on the batch. BSONColumnBuilder::intermediate()
// only returns what was added since its previous call, so this must be called at most once per
// batch, and not on the update path, where makeCompressedDiffUpdateDoc() takes the intermediates.
std::vector<std::pair<std::string_view, BSONColumnBuilder<tracking::Allocator<void>>::BinaryDiff>>
compressBatchMeasurements(bucket_catalog::WriteBatch& batch) {
    insertBatchMeasurements(batch);
    int32_t compressedSizeDelta;
    auto intermediates = batch.measurementMap.intermediate(compressedSizeDelta);
    batch.sizes.uncommittedVerifiedSize = compressedSizeDelta;
    return intermediates;
}

// Returns whether the batch's measurements start before the last committed measurement.
// Precondition: the batch is already sorted by time, so checking its first measurement suffices.
bool doesBatchPrecedeCommittedMeasurements(const bucket_catalog::WriteBatch& batch) {
    invariant(!batch.measurements.empty());
    return batch.measurements[0][batch.timeField].date() <
        batch.measurementMap.timeOfLastMeasurement(batch.timeField);
}

// Records that appending this batch converts its bucket from sorted to unsorted.
void markBucketUnsorted(bucket_catalog::WriteBatch& batch) {
    dassert(batch.bucketIsSortedByTime);
    batch.bucketIsSortedByTime = false;
    batch.stats.incNumCompressedBucketsConvertedToUnsorted();
}

// Builds the delta update document for a compressed bucket from the batch's builders. The only
// differences from the committed bucket are the control min, max, count, and the version if it
// was promoted to unsorted, plus the data columns.
BSONObj makeCompressedDiffUpdateDoc(bucket_catalog::WriteBatch& batch, bool changedToUnsorted) {
    BSONObjBuilder updateBuilder;
    {
        // Control builder.
        BSONObjBuilder controlBuilder(updateBuilder.subobjStart(kControlFieldNameDocDiff));
        BSONObjBuilder countAndVersionBuilder;
        countAndVersionBuilder.append(kBucketControlCountFieldName,
                                      static_cast<int>((batch.numPreviouslyCommittedMeasurements +
                                                        batch.measurements.size())));
        if (changedToUnsorted) {
            countAndVersionBuilder.append(kBucketControlVersionFieldName,
                                          kTimeseriesControlCompressedUnsortedVersion);
        }
        controlBuilder.append(doc_diff::kUpdateSectionFieldName, countAndVersionBuilder.obj());

        if (!batch.min.isEmpty() || !batch.max.isEmpty()) {
            if (!batch.min.isEmpty()) {
                controlBuilder.append(kMinFieldNameDocDiff, batch.min);
            }
            if (!batch.max.isEmpty()) {
                controlBuilder.append(kMaxFieldNameDocDiff, batch.max);
            }
        }
    }

    {
        // Data builder.
        BSONObjBuilder dataBuilder(updateBuilder.subobjStart(kDataFieldNameDocDiff));
        BSONObjBuilder newDataFieldsBuilder;
        BSONObjBuilder updatedDataFieldsBuilder;

        int32_t compressedSizeDelta;
        auto intermediates = batch.measurementMap.intermediate(compressedSizeDelta);
        batch.sizes.uncommittedVerifiedSize = compressedSizeDelta;

        for (const auto& [fieldName, diff] : intermediates) {
            if (batch.newFieldNamesToBeInserted.count(fieldName)) {
                // Insert new column.
                invariant(diff.offset() == 0);
                auto binary = BSONBinData(diff.data(), diff.size(), BinDataType::Column);
                newDataFieldsBuilder.append(fieldName, binary);
            } else {
                // Update existing column.
                BSONObj binaryObj = makeBSONColumnDocDiff(diff);
                updatedDataFieldsBuilder.append(fieldName, binaryObj);
            }
        }

        auto newDataFields = newDataFieldsBuilder.obj();
        if (!newDataFields.isEmpty()) {
            dataBuilder.append(doc_diff::kInsertSectionFieldName, newDataFields);
        }

        auto updatedDataFields = updatedDataFieldsBuilder.obj();
        if (!updatedDataFields.isEmpty()) {
            dataBuilder.append(doc_diff::kBinarySectionFieldName, updatedDataFields);
        }
    }
    return updateBuilder.obj();
}
}  // namespace

BSONObj makeTimeseriesInsertCompressedBucketDocument(
    std::shared_ptr<bucket_catalog::WriteBatch> batch,
    const std::vector<
        std::pair<std::string_view, BSONColumnBuilder<tracking::Allocator<void>>::BinaryDiff>>&
        intermediates) {
    BSONObjBuilder insertBuilder;
    insertBuilder.append(kBucketIdFieldName, batch->bucketId.oid);
    appendBucketControl(&insertBuilder, *batch);

    auto metadataElem = batch->bucketKey.metadata.element();
    if (metadataElem) {
        insertBuilder.appendAs(metadataElem, kBucketMetaFieldName);
    }

    appendBucketData(&insertBuilder, intermediates);
    return insertBuilder.obj();
}

BSONObj makeTimeseriesInsertMetaSortedBucketDocument(
    const bucket_catalog::MetaSortedWriteBatch& batch,
    const std::vector<
        std::pair<std::string_view, BSONColumnBuilder<tracking::Allocator<void>>::BinaryDiff>>&
        intermediates) {
    // There is no top-level meta field. The bucket ID carries a metadata index instead.
    BSONObjBuilder insertBuilder;
    batch.partitionedId.id.appendToBuilder(&insertBuilder, kBucketIdFieldName);
    appendBucketControl(&insertBuilder, batch);
    appendBucketData(&insertBuilder, intermediates);
    return insertBuilder.obj();
}

mongo::write_ops::WriteCommandRequestBase makeTimeseriesWriteOpBase(std::vector<StmtId>&& stmtIds) {
    mongo::write_ops::WriteCommandRequestBase base;

    if (!stmtIds.empty()) {
        base.setStmtIds(std::move(stmtIds));
    }

    return base;
}

void isMeasurementsSortedOnTime(std::shared_ptr<bucket_catalog::WriteBatch> batch) {
    std::vector<BSONElement> measurementTimestamps;
    for (const auto& measurement : batch->measurements) {
        measurementTimestamps.push_back(measurement[batch->timeField]);
    }
    bool isSorted = std::is_sorted(
        measurementTimestamps.begin(),
        measurementTimestamps.end(),
        [](const BSONElement& lhs, const BSONElement& rhs) { return lhs.date() < rhs.date(); });
    invariant(isSorted);
}

void makeWriteRequestFromBatch(OperationContext* opCtx,
                               std::shared_ptr<bucket_catalog::WriteBatch> batch,
                               const NamespaceString& bucketsNs,
                               std::vector<mongo::write_ops::InsertCommandRequest>* insertOps,
                               std::vector<mongo::write_ops::UpdateCommandRequest>* updateOps) {
    if (batch->numPreviouslyCommittedMeasurements == 0) {
        insertOps->push_back(makeTimeseriesInsertOpFromBatch(opCtx, batch, bucketsNs));
        return;
    }
    updateOps->push_back(makeTimeseriesCompressedDiffUpdateOpFromBatch(opCtx, batch, bucketsNs));
}

mongo::write_ops::InsertCommandRequest makeTimeseriesInsertOpFromBatch(
    OperationContext* opCtx,
    std::shared_ptr<bucket_catalog::WriteBatch> batch,
    const NamespaceString& bucketsNs) {
    invariant(!batch->isReopened);
    BSONObj bucketToInsert;
    BucketDocument bucketDoc;
    // Invariant that the measurements are sorted from buildBatchedInsertContexts.
    if constexpr (kDebugBuild) {
        isMeasurementsSortedOnTime(batch);
    }
    // Insert measurements, and appropriate skips, into all column builders.
    auto intermediates = compressBatchMeasurements(*batch);
    bucketToInsert = makeTimeseriesInsertCompressedBucketDocument(batch, intermediates);

    // Extra verification that the insert op decompresses to the same values put in.
    // We use a PseudoRandom to test frequency of checks, this is not cryptographically
    // secure, but good enough for simple rate limiting on verifications.
    if (gPerformTimeseriesCompressionIntermediateDataIntegrityCheckOnInsert.load() &&
        static_cast<int>(opCtx->getClient()->getPrng().nextUInt32() % 100) <
            gPerformTimeseriesCompressionIntermediateDataIntegrityCheckOnInsertFrequency.load()) {
        auto verifierFunction = makeVerifierFunction(batch, OperationSource::kTimeseriesInsert);
        verifierFunction(bucketToInsert, BSONObj());
    }

    mongo::write_ops::InsertCommandRequest op{bucketsNs, {bucketToInsert}};
    op.setWriteCommandRequestBase(makeTimeseriesWriteOpBase(std::move(batch->stmtIds)));
    op.setCollectionUUID(batch->bucketId.collectionUUID);
    return op;
}

std::variant<mongo::write_ops::UpdateCommandRequest, mongo::write_ops::DeleteCommandRequest>
makeModificationOp(const OID& bucketId,
                   const CollectionPtr& coll,
                   const std::vector<BSONObj>& measurements,
                   const boost::optional<Date_t>& currentMinTime) {
    // A bucket will be fully deleted if no measurements are passed in.
    if (measurements.empty()) {
        mongo::write_ops::DeleteOpEntry deleteEntry(BSON("_id" << bucketId), false);
        mongo::write_ops::DeleteCommandRequest op(coll->ns(), {deleteEntry});
        return op;
    }
    auto timeseriesOptions = coll->getTimeseriesOptions();
    invariant(timeseriesOptions);

    auto metaFieldName = timeseriesOptions->getMetaField();
    auto metadata = [&] {
        if (!metaFieldName) {  // Collection has no metadata field.
            return BSONObj();
        }
        // Look for the metadata field on this bucket and return it if present.
        auto metaField = measurements[0].getField(*metaFieldName);
        return metaField ? metaField.wrap() : BSONObj();
    }();

    BucketDocument bucketDoc = makeNewDocumentForWrite(coll->ns(),
                                                       coll->uuid(),
                                                       bucketId,
                                                       measurements,
                                                       metadata,
                                                       *timeseriesOptions,
                                                       coll->getDefaultCollator(),
                                                       currentMinTime);

    invariant(bucketDoc.compressedBucket);
    BSONObj bucketToReplace = *bucketDoc.compressedBucket;

    mongo::write_ops::UpdateModification u(bucketToReplace);
    mongo::write_ops::UpdateOpEntry updateEntry(BSON("_id" << bucketId), std::move(u));
    mongo::write_ops::UpdateCommandRequest op(coll->ns(), {updateEntry});
    return op;
}

mongo::write_ops::UpdateCommandRequest makeTimeseriesCompressedDiffUpdateOpFromBatch(
    OperationContext* opCtx,
    std::shared_ptr<bucket_catalog::WriteBatch> batch,
    const NamespaceString& bucketsNs) {
    const bool bucketChangedToUnsorted =
        batch->bucketIsSortedByTime && doesBatchPrecedeCommittedMeasurements(*batch);
    if (bucketChangedToUnsorted) {
        markBucketUnsorted(*batch);
    }
    // Invariant that the measurements are sorted from buildBatchedInsertContexts.
    if constexpr (kDebugBuild) {
        isMeasurementsSortedOnTime(batch);
    }
    // Insert new measurements, and appropriate skips, into all column builders.
    insertBatchMeasurements(*batch);
    // Generates a delta update request using the before and after compressed bucket documents' data
    // fields. The only other items that will be different are the min, max, and count fields in the
    // control block, and the version field if it was promoted to a v3 bucket.
    const auto updateEntry =
        makeTimeseriesCompressedDiffEntry(opCtx, batch, bucketChangedToUnsorted);
    mongo::write_ops::UpdateCommandRequest op(bucketsNs, {updateEntry});
    op.setWriteCommandRequestBase(makeTimeseriesWriteOpBase(std::move(batch->stmtIds)));
    op.setCollectionUUID(batch->bucketId.collectionUUID);
    return op;
}

mongo::write_ops::UpdateOpEntry makeTimeseriesCompressedDiffEntry(
    OperationContext* opCtx,
    std::shared_ptr<bucket_catalog::WriteBatch> batch,
    bool changedToUnsorted) {
    // Verifier function that will be called when we apply the diff to our bucket and verify that
    // the measurements we inserted appear correctly in the resulting bucket's BSONColumns.
    // We use a PseudoRandom to test frequency of checks, this is not cryptographically
    // secure, but good enough for simple rate limiting on verifications.
    doc_diff::VerifierFunc verifierFunction = nullptr;
    if ((gPerformTimeseriesCompressionIntermediateDataIntegrityCheckOnInsert.load() &&
         static_cast<int>(opCtx->getClient()->getPrng().nextUInt32() % 100) <
             gPerformTimeseriesCompressionIntermediateDataIntegrityCheckOnInsertFrequency.load()) ||
        (gPerformTimeseriesCompressionIntermediateDataIntegrityCheckOnReopening.load() &&
         batch->isReopened)) {
        verifierFunction = makeVerifierFunction(batch, OperationSource::kTimeseriesUpdate);
    }

    mongo::write_ops::UpdateModification::DiffOptions options;
    mongo::write_ops::UpdateModification u(makeCompressedDiffUpdateDoc(*batch, changedToUnsorted),
                                           mongo::write_ops::UpdateModification::DeltaTag{},
                                           options);
    u.verifierFunction = std::move(verifierFunction);
    auto oid = batch->bucketId.oid;
    mongo::write_ops::UpdateOpEntry update(BSON("_id" << oid), std::move(u));
    invariant(!update.getMulti(), oid.toString());
    invariant(!update.getUpsert(), oid.toString());
    return update;
}

void makeMetaSortedWriteRequestFromBatch(
    std::shared_ptr<bucket_catalog::MetaSortedWriteBatch> batch,
    const NamespaceString& bucketsNs,
    std::vector<mongo::write_ops::InsertCommandRequest>* insertOps,
    std::vector<mongo::write_ops::UpdateCommandRequest>* updateOps) {
    if (batch->numPreviouslyCommittedMeasurements == 0) {
        insertOps->push_back(makeMetaSortedTimeseriesInsertOpFromBatch(batch, bucketsNs));
        return;
    }
    updateOps->push_back(makeMetaSortedCompressedDiffUpdateOpFromBatch(batch, bucketsNs));
}

mongo::write_ops::InsertCommandRequest makeMetaSortedTimeseriesInsertOpFromBatch(
    std::shared_ptr<bucket_catalog::MetaSortedWriteBatch> batch, const NamespaceString& bucketsNs) {
    invariant(!batch->isReopened);
    // Invariant that the measurements are sorted from buildBatchedInsertContexts.
    if constexpr (kDebugBuild) {
        isMeasurementsSortedOnTime(batch);
    }
    auto intermediates = compressBatchMeasurements(*batch);
    auto bucketToInsert = makeTimeseriesInsertMetaSortedBucketDocument(*batch, intermediates);

    // The legacy data integrity verifier reports failures by OID bucket id, so it is not run for
    // meta-sorted buckets.
    // TODO(SERVER-141498): Build and integrate the data integrity verifier for meta-sorted
    // buckets.
    mongo::write_ops::InsertCommandRequest op{bucketsNs, {bucketToInsert}};
    op.setWriteCommandRequestBase(makeTimeseriesWriteOpBase(std::move(batch->stmtIds)));
    op.setCollectionUUID(batch->partitionedId.collectionUUID);
    return op;
}

mongo::write_ops::UpdateCommandRequest makeMetaSortedCompressedDiffUpdateOpFromBatch(
    std::shared_ptr<bucket_catalog::MetaSortedWriteBatch> batch, const NamespaceString& bucketsNs) {
    const bool bucketChangedToUnsorted =
        batch->bucketIsSortedByTime && doesBatchPrecedeCommittedMeasurements(*batch);
    if (bucketChangedToUnsorted) {
        markBucketUnsorted(*batch);
    }
    // Invariant that the measurements are sorted from buildBatchedInsertContexts.
    if constexpr (kDebugBuild) {
        isMeasurementsSortedOnTime(batch);
    }
    // Insert new measurements, and appropriate skips, into all column builders.
    insertBatchMeasurements(*batch);
    const auto updateEntry = makeMetaSortedCompressedDiffEntry(*batch, bucketChangedToUnsorted);
    mongo::write_ops::UpdateCommandRequest op(bucketsNs, {updateEntry});
    op.setWriteCommandRequestBase(makeTimeseriesWriteOpBase(std::move(batch->stmtIds)));
    op.setCollectionUUID(batch->partitionedId.collectionUUID);
    return op;
}

mongo::write_ops::UpdateOpEntry makeMetaSortedCompressedDiffEntry(
    bucket_catalog::MetaSortedWriteBatch& batch, bool changedToUnsorted) {
    // The legacy verifier asserts on the OID bucket id and the top-level meta field, neither of
    // which exist for meta-sorted buckets, so no verifier function is set.
    // TODO(SERVER-141498): Build and integrate the data integrity verifier for meta-sorted
    // buckets.
    mongo::write_ops::UpdateModification::DiffOptions options;
    mongo::write_ops::UpdateModification u(makeCompressedDiffUpdateDoc(batch, changedToUnsorted),
                                           mongo::write_ops::UpdateModification::DeltaTag{},
                                           options);
    const auto& id = batch.partitionedId.id;
    mongo::write_ops::UpdateOpEntry update(BSON(kBucketIdFieldName << id), std::move(u));
    invariant(!update.getMulti(), id.toString());
    invariant(!update.getUpsert(), id.toString());
    return update;
}

}  // namespace mongo::timeseries::write_ops_utils
