// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/change_stream_pre_images_truncate_markers_sampling_strategy/equal_step_sampling_strategy.h"

#include "mongo/db/change_stream_pre_image_id_util.h"
#include "mongo/db/change_stream_pre_image_util.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::pre_image_marker_initialization_internal {
namespace {
// Sample the data range of the pre-images collection for the given 'nsUUID' value between the
// minimum established record to the maximum established record, in approximately equal-sized steps.
// The minimum/maximum records need to be passed in as 'firstRidAndWall' and 'lastRidAndWall'. These
// bounds are exclusive.
// Additional samples are added to the 'samples' out parameter, if they exist.
// At most 'numSamples' additional samples will be produced. 'numSamples' has to be at least 1 when
// calling this function.
void sampleRangeEquallyWithCursor(SeekableRecordCursor& cursor,
                                  const UUID& nsUUID,
                                  const RecordIdAndWallTime& firstRidAndWall,
                                  const RecordIdAndWallTime& lastRidAndWall,
                                  uint64_t numSamples,
                                  std::vector<RecordIdAndWallTime>& samples) {
    // Sample size needs at least 1.
    tassert(13836211, "numSamples must be at least 1", numSamples >= 1);

    // Convert lowest and highest values into uint128_t values, for easy arithmetic.
    const auto lowest =
        change_stream_pre_image_id_util::timestampAndApplyOpsIndexToNumber(firstRidAndWall.id);
    const auto highest =
        change_stream_pre_image_id_util::timestampAndApplyOpsIndexToNumber(lastRidAndWall.id);
    tassert(13836212,
            "Expected lowest sample value not to exceed highest sample value",
            lowest <= highest);

    const auto distance = highest - lowest;

    // Clamp 'stepSize' to at least 1, so that the algorithm is guaranteed to make progress. Note
    // that the step size is calculated using integer division, so that the 'stepSize' value is
    // rounded down. Adding 'stepSize' multiple times can lead to a cumulative rounding error. This
    // should be negligible for real-word use cases though, as records should mostly have Timestamp
    // differences, and the Timestamp part accounts for the upper 64 bits of the distance.
    const auto stepSize = std::max<decltype(distance)>(distance / numSamples, 1);

    // Add 'stepSize' here and start sampling at 'lowest + stepSize' because we have already
    // included the lowest possible record.
    auto current = lowest + stepSize;

    while (current < highest && samples.size() < numSamples) {
        auto [currentTs, currentApplyOpsIndex] =
            change_stream_pre_image_id_util::timestampAndApplyOpsIndexFromNumber(current);

        RecordId seekTo =
            change_stream_pre_image_id_util::getPreImageRecordIdForNsTimestampApplyOpsIndex(
                nsUUID, /*ts=*/currentTs, /*applyOpsIndex=*/currentApplyOpsIndex)
                .recordId();

        boost::optional<Record> record =
            cursor.seek(seekTo, SeekableRecordCursor::BoundInclusion::kInclude);

        if (!record) {
            // No record found, so we are at the end of the collection already. Abort
            // sampling. We should not get here, because we should see the record with the highest
            // Timestamp for the 'nsUUID' before. However, this is left as a safeguard so there is
            // no dereferencing of empty optional values.
            dassert(false);
            return;
        }

        boost::optional<BSONObj> preImageObj;
        while (record) {
            if (record->id == lastRidAndWall.id) {
                // We have reached the maximum record for this 'nsUUID' already. The maximum
                // record is added after the loop separately.
                return;
            }

            auto obj = record->data.toBson();

            const auto recordNsUUID = change_stream_pre_image_id_util::tryGetPreImageNsUUID(obj);
            if (!recordNsUUID) {
                record = cursor.next();
                continue;
            }
            if (nsUUID != *recordNsUUID) {
                // Record is already for a different 'nsUUID' value. Abort sampling.
                // We should not get here, because the current record id compared different to the
                // maximum record id we expect for the 'nsUUID' value. However, this is left as a
                // safeguard so samples for an unexpected 'nsUUID' will never be considered.
                dassert(false);
                return;
            }

            if (!change_stream_pre_image_id_util::isPreImageRecordIdInRangeForNs(record->id,
                                                                                 nsUUID) ||
                !change_stream_pre_image_util::hasValidPreImageWallTime(obj)) {
                record = cursor.next();
                continue;
            }

            preImageObj = obj;
            break;
        }

        if (!record) {
            return;
        }

        // Add sample.
        samples.emplace_back(record->id,
                             PreImagesTruncateMarkersPerNsUUID::getWallTime(*preImageObj));

        // Forward to next Timestamp value. If the timestamp part of the record just read is already
        // larger than the Timestamp for the next planned step, we can as well bump it up to what we
        // just read plus the step size. That way we can avoid reading the same records again if
        // they are farther apart than the step size.
        current = std::max(current,
                           change_stream_pre_image_id_util::timestampAndApplyOpsIndexToNumber(
                               record->id)) +
            stepSize;
    }
}
}  // namespace

std::vector<RecordIdAndWallTime> EqualStepSamplingStrategy::sampleNSUUIDRangeEqually(
    OperationContext* opCtx,
    const CollectionAcquisition& preImagesCollection,
    UUID nsUUID,
    const RecordIdAndWallTime& lastRidAndWall,
    uint64_t numSamples) {
    tassert(11423700, "Expecting numSamplesPerMarker to be at least 1", numSamples > 0);

    std::vector<RecordIdAndWallTime> samples;

    if (numSamples >= 2) {
        // We already have the sample value for the highest Timestamp value for this 'nsUUID' value.
        // If more samples were requested, open an additional cursor and scan the 'nsUUID' range in
        // approximately equal-sized steps.
        const auto rs = preImagesCollection.getCollectionPtr()->getRecordStore();
        auto cursor =
            rs->getCursor(opCtx, *shard_role_details::getRecoveryUnit(opCtx), /*forward=*/true);

        // Seek to lowest possible entry for this 'nsUUID' value, i.e. the one with timestamp 0 and
        // applyOpsIndex 0.
        RecordId seekTo =
            change_stream_pre_image_id_util::getAbsoluteMinPreImageRecordIdBoundForNs(nsUUID)
                .recordId();

        boost::optional<Record> record =
            cursor->seek(seekTo, SeekableRecordCursor::BoundInclusion::kInclude);
        BSONObj preImageObj;

        // Skip malformed records at the start of the namespace range. Such records cannot be
        // decoded by the equal-step arithmetic.
        while (record) {
            preImageObj = record->data.toBson();
            const auto recordNsUUID =
                change_stream_pre_image_id_util::tryGetPreImageNsUUID(preImageObj);
            if (!recordNsUUID || nsUUID != *recordNsUUID) {
                return {};
            }
            if (!change_stream_pre_image_id_util::isPreImageRecordIdInRangeForNs(record->id,
                                                                                 nsUUID) ||
                !change_stream_pre_image_util::hasValidPreImageWallTime(preImageObj)) {
                record = cursor->next();
                continue;
            }
            break;
        }

        // Expect to see at least one valid record here for the 'nsUUID' value, as we previously
        // have gotten an entry for this 'nsUUID' value.
        tassert(13836213, "Expected at least one pre-image record for nsUUID", record.has_value());

        const RecordIdAndWallTime firstRidAndWall{
            record->id, PreImagesTruncateMarkersPerNsUUID::getWallTime(preImageObj)};

        if (firstRidAndWall.id != lastRidAndWall.id) {
            // The record we just read is not identical to the record with the highest Timestamp for
            // this 'nsUUID' value, which was already tracked it while sampling the distinct
            // 'nsUUID' values. We can expect more records to be present and thus want to sample
            // them.
            // The record we just read is different to the record with the highest rid and wall
            // time. Track it and calculate the steps for sampling.
            samples.push_back(firstRidAndWall);

            sampleRangeEquallyWithCursor(
                *cursor,
                nsUUID,
                firstRidAndWall,
                lastRidAndWall,
                // Subtract 1 here because one sample was already added above.
                numSamples - 1,
                samples);
        }
    }

    // Finally push the sample for the highest Timestamp that was gathered initially.
    samples.push_back(lastRidAndWall);

    LOGV2_DEBUG(
        11423707,
        5,
        "Timestamp samples produced by equal-step sampling",
        "nsUUID"_attr = nsUUID,
        "numSamples"_attr = numSamples,
        "samples"_attr = [&]() {
            std::vector<Timestamp> ret;
            for (const auto& s : samples) {
                ret.push_back(change_stream_pre_image_id_util::getPreImageTimestamp(s.id));
            }
            return ret;
        }());

    tassert(13836215, "Expected at least one sample", samples.size() > 0);
    tassert(13836216,
            "Expected number of samples not to exceed numSamples",
            samples.size() <= numSamples);

    // Ensure sortedness of the entries in 'samples' for this 'nsUUID' value.
    dassert(std::is_sorted(
        samples.begin(),
        samples.end(),
        [](const RecordIdAndWallTime& a, const RecordIdAndWallTime& b) { return a.id < b.id; }));

    return samples;
}

bool EqualStepSamplingStrategy::performSampling(OperationContext* opCtx,
                                                const CollectionAcquisition& preImagesCollection,
                                                MarkersMap& markersMap) {
    tassert(11423701, "Expecting numSamplesPerMarker to be at least 1", _numSamplesPerMarker > 0);

    LOGV2_INFO(11423704,
               "Choosing equal step pre-images collection sampling",
               "numSamplesPerMarker"_attr = _numSamplesPerMarker,
               "preImagesCollectionUUID"_attr = preImagesCollection.uuid());

    // Extract the maximum timestamps for each 'nsUUID' value in the preimages collection by
    // performing a loose reverse scan.
    const auto nsUUIDLastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    if (nsUUIDLastRecords.empty()) {
        // Nothing to do if there are no preimages for _any_ nsUUIDs.
        return true;
    }

    // Variables used for progress reporting.
    Timer lastProgressTimer;
    const auto samplingLogIntervalSeconds = gCollectionSamplingLogIntervalSeconds.load();
    int i = 0;

    // The actual samples gathered, per distinct 'nsUUID' value.
    SamplesMap samples;

    for (const auto& [nsUUID, lastRidAndWall] : nsUUIDLastRecords) {
        // Sample the collection for the current 'nsUUID' value in approximately equal steps.
        // Samples will be added to the 'samples' vector for the current 'nsUUID' value in
        // ascending timestamp order.
        samples.emplace(
            nsUUID,
            sampleNSUUIDRangeEqually(
                opCtx, preImagesCollection, nsUUID, lastRidAndWall, _numSamplesPerMarker));

        // Progress reporting.
        if (samplingLogIntervalSeconds > 0 &&
            lastProgressTimer.elapsed() >= Seconds(samplingLogIntervalSeconds)) {
            LOGV2(11423706,
                  "Pre-images collection equal-step sampling progress",
                  "namespace"_attr = preImagesCollection.nss(),
                  "preImagesCollectionUUID"_attr = preImagesCollection.uuid(),
                  "nsUUIDs"_attr = nsUUIDLastRecords.size(),
                  "numSamplesPerMarker"_attr = _numSamplesPerMarker,
                  "randomSamplesCompleted"_attr = (i + 1));
            lastProgressTimer.reset();
        }
        i++;
    }

    tassert(11423702,
            "Expecting number of sample keys to equal number of last records keys",
            samples.size() == nsUUIDLastRecords.size());

    // We cannot rely on the 'SizeStorer' here, as it may return 0 for both 'numRecords' and
    // 'dataSize' with disaggregated storage. Specifically, replicated fastcount information is not
    // available for implicitly replicated collections such as 'config.system.preimages'. That means
    // we need to make up estimates for 'numRecords' and 'dataSize' here:
    // - 'numRecords' is set to the number of pre-images found during the sampling.
    //   This is guaranteed to be at least 1.
    // - 'dataSize' is set to the value of 'numRecords' * 1024.
    // These estimates can be very inaccurate.
    int64_t numRecords = std::max<int64_t>(1, countTotalSamples(samples));

    // Multiply the number of records by an arbitrarily-chosen average record size here to get
    // to a data size estimate.
    int64_t dataSize = numRecords * kRecordSizeEstimate;
    tassert(13836217, "Expected estimated data size to be positive", dataSize > 0);
    const auto minBytesPerMarker = _minBytesPerMarker;
    const double avgRecordSize = static_cast<double>(dataSize) / static_cast<double>(numRecords);
    const double estimatedRecordsPerMarker = std::ceil(minBytesPerMarker / avgRecordSize);
    const double estimatedBytesPerMarker = estimatedRecordsPerMarker * avgRecordSize;

    LOGV2_DEBUG(
        11423705,
        3,
        "Statistics after equal step pre-images collection sampling. These are partially based on "
        "estimates and heuristics, so they can be inaccurate.",
        "nsUUIDs"_attr = nsUUIDLastRecords.size(),
        "numSamplesPerMarker"_attr = _numSamplesPerMarker,
        "dataSizeSampled"_attr = dataSize,
        "numRecordsSampled"_attr = numRecords,
        "avgRecordSizeSampled"_attr = avgRecordSize,
        "estimatedRecordsPerMarker"_attr = estimatedRecordsPerMarker,
        "estimatedBytesPerMarker"_attr = estimatedBytesPerMarker,
        "minBytesPerMarker"_attr = minBytesPerMarker,
        "preImagesCollectionUUID"_attr = preImagesCollection.uuid());

    // Use the samples to generate and install in 'markersMap' the initial sets of whole markers
    // for each distinct 'nsUUID' value. And then fix the install entries in 'markersMap' so the
    // aggregate number of records and bytes across the map make up the expected number of
    // records and bytes in the pre-images collection. Note that we use a value of 1 here for
    // 'randomSamplesPerMarker', because this will guarantee that all samples we have gathered
    // will lead to the establishment of a "whole" collection truncate marker. Passing in the
    // actual value of 'randomSamplesPerMarker' could lead to no whole collection truncate
    // markers to be created, which would inhibit immediate preimage deletion for the oldest,
    // already expired entries.
    installMarkersInMapFromSamples(opCtx,
                                   preImagesCollection,
                                   samples,
                                   numRecords,
                                   dataSize,
                                   minBytesPerMarker,
                                   /*randomSamplesPerMarker=*/1,
                                   estimatedRecordsPerMarker,
                                   estimatedBytesPerMarker,
                                   markersMap);
    return true;
}

}  // namespace mongo::pre_image_marker_initialization_internal
