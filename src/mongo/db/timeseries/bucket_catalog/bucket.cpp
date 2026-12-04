// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/bucket_catalog/bucket.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/oid.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/util/assert_util.h"

#include <string_view>
#include <utility>

#include <absl/container/node_hash_set.h>
#include <absl/meta/type_traits.h>
#include <boost/move/utility_core.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

namespace mongo::timeseries::bucket_catalog {

namespace {
uint8_t numDigits(uint32_t num) {
    uint8_t numDigits = 0;
    while (num) {
        num /= 10;
        ++numDigits;
    }
    return numDigits;
}
}  // namespace

Bucket::Bucket(TrackingContexts& trackingContexts,
               const BucketId& bId,
               BucketKey k,
               std::string_view tf,
               Date_t mt,
               BucketStateRegistry& bsr)
    : minTime(mt),
      lastChecked(getCurrentEraAndIncrementBucketCount(bsr)),
      bucketStateRegistry(bsr),
      bucketId(bId),
      timeField(tracking::make_string(
          getTrackingContext(trackingContexts, TrackingScope::kOpenBucketsById),
          tf.data(),
          tf.size())),
      key(std::move(k)),
      fieldNames(tracking::makeStringSet(
          getTrackingContext(trackingContexts, TrackingScope::kOpenBucketsById))),
      uncommittedFieldNames(tracking::makeStringSet(
          getTrackingContext(trackingContexts, TrackingScope::kOpenBucketsById))),
      batches(tracking::make_unordered_map<OperationId, std::shared_ptr<WriteBatch>>(
          getTrackingContext(trackingContexts, TrackingScope::kOpenBucketsById))),
      minmax(getTrackingContext(trackingContexts, TrackingScope::kSummaries)),
      schema(getTrackingContext(trackingContexts, TrackingScope::kSummaries)),
      measurementMap(getTrackingContext(trackingContexts, TrackingScope::kColumnBuilders)) {}

Bucket::~Bucket() {
    decrementBucketCountForEra(bucketStateRegistry, lastChecked);
}

MetaSortedBucket::MetaSortedBucket(TrackingContexts& trackingContexts,
                                   const PartitionedId& pId,
                                   BucketKey k,
                                   std::string_view tf,
                                   Date_t mt,
                                   BucketStateRegistry& bsr)
    : Bucket(trackingContexts,
             BucketId{pId.collectionUUID, OID{}, pId.keySignature},
             std::move(k),
             tf,
             mt,
             bsr),
      partitionedId(pId) {}

bool allCommitted(const Bucket& bucket) {
    return bucket.batches.empty() && !bucket.preparedBatch;
}

bool schemaIncompatible(Bucket& bucket,
                        const BSONObj& input,
                        boost::optional<std::string_view> metaField,
                        const StringDataComparator* comparator) {
    auto result = bucket.schema.update(input, metaField, comparator);
    return (result == Schema::UpdateStatus::Failed);
}

void calculateBucketFieldsAndSizeChange(TrackingContexts& trackingContexts,
                                        const Bucket& bucket,
                                        const BSONObj& doc,
                                        boost::optional<std::string_view> metaField,
                                        Bucket::NewFieldNames& newFieldNamesToBeInserted,
                                        Sizes& sizesToBeAdded) {
    // BSON size for an object with an empty object field where field name is empty string.
    // We can use this as an offset to know the size when we have real field names.
    static constexpr int emptyObjSize = 12;
    // Validate in debug builds that this size is correct
    dassert(emptyObjSize == BSON("" << BSONObj()).objsize());

    newFieldNamesToBeInserted.clear();
    sizesToBeAdded.uncommittedVerifiedSize = 0;
    sizesToBeAdded.uncommittedMeasurementEstimate = 0;

    auto numMeasurementsFieldLength = numDigits(bucket.numMeasurements);

    // When a measurement larger than the threshold (in bytes) is being inserted into a bucket, we
    // use the measurements uncompressed size towards the bucket size limit.
    const int32_t largeMeasurementThreshold = gTimeseriesLargeMeasurementThreshold.load();

    for (const auto& elem : doc) {
        auto fieldName = elem.fieldNameStringData();
        if (fieldName == metaField) {
            // Only account for the meta field size once, on bucket insert, since it is stored
            // uncompressed at the top-level of the bucket.
            if (bucket.size == 0) {
                sizesToBeAdded.uncommittedVerifiedSize +=
                    kBucketMetaFieldName.size() + elem.size() - elem.fieldNameSize();
            }
            continue;
        }

        auto hashedKey = tracking::StringSet::hasher().hashed_key(
            getTrackingContext(trackingContexts, TrackingScope::kOpenBucketsById), fieldName);
        if (!bucket.fieldNames.contains(hashedKey)) {
            // Record the new field name only if it hasn't been committed yet. There could
            // be concurrent batches writing to this bucket with the same new field name,
            // but they're not guaranteed to commit successfully.
            newFieldNamesToBeInserted.push_back(
                StringMapHashedKey{hashedKey.key(), hashedKey.hash()});

            // Only update the bucket size once to account for the new field name if it
            // isn't already pending a commit from another batch.
            if (!bucket.uncommittedFieldNames.contains(hashedKey)) {
                // Add the size of an empty object with that field name.
                sizesToBeAdded.uncommittedVerifiedSize += emptyObjSize + fieldName.size();

                // The control.min and control.max summaries don't have any information for
                // this new field name yet. Add two measurements worth of data to account
                // for this. As this is the first measurement for this field, min == max.
                sizesToBeAdded.uncommittedVerifiedSize += elem.size() * 2;
            }
        }

        // The element size, taking into account that the name will be changed to its positional
        // number. Add 1 to the calculation since the element's field name size accounts for a null
        // terminator whereas the stringified position does not.
        const int32_t elementSize =
            elem.size() - elem.fieldNameSize() + numMeasurementsFieldLength + 1;

        if (elementSize > largeMeasurementThreshold) {
            sizesToBeAdded.uncommittedMeasurementEstimate += elementSize;
        }
    }
}

std::shared_ptr<WriteBatch> activeBatch(TrackingContexts& trackingContexts,
                                        Bucket& bucket,
                                        OperationId opId,
                                        ExecutionStatsController& stats) {
    auto it = bucket.batches.find(opId);
    if (it == bucket.batches.end()) {
        it = bucket.batches
                 .try_emplace(
                     opId,
                     std::make_shared<WriteBatch>(
                         trackingContexts,
                         bucket.bucketId,
                         bucket.key,
                         opId,
                         stats,
                         std::string_view{bucket.timeField.data(), bucket.timeField.size()}))
                 .first;
    }
    return it->second;
}

std::shared_ptr<MetaSortedWriteBatch> activeBatch(TrackingContexts& trackingContexts,
                                                  MetaSortedBucket& bucket,
                                                  OperationId opId,
                                                  ExecutionStatsController& stats) {
    auto it = bucket.batches.find(opId);
    if (it == bucket.batches.end()) {
        auto batch = std::make_shared<MetaSortedWriteBatch>(
            trackingContexts,
            bucket.partitionedId,
            bucket.key,
            opId,
            stats,
            std::string_view{bucket.timeField.data(), bucket.timeField.size()});
        bucket.batches.try_emplace(opId, batch);
        return batch;
    }
    return std::static_pointer_cast<MetaSortedWriteBatch>(it->second);
}

}  // namespace mongo::timeseries::bucket_catalog
