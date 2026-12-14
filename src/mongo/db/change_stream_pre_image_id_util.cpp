// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/change_stream_pre_image_id_util.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/pipeline/change_stream_preimage_gen.h"
#include "mongo/db/query/internal_plans.h"
#include "mongo/db/record_id.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/service_context.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/version_context.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"

#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

namespace change_stream_pre_image_id_util {
namespace {
// Number of valid bits for 'applyOpsIndex' value. The highest (64th) bit would be the sign bit, but
// 'applyOpsIndex' values must always be >= 0.
static constexpr uint64_t kApplyOpsIndexBits = 63;

// Bit mask for masking out the highest bit of an 'applyOpsIndex' value.
static constexpr uint128_t kBitMaskForApplyOpsIndex = ~(uint64_t(1) << kApplyOpsIndexBits);

BSONObj preImageIdFromRecordIdWithoutTypeBits(const RecordId& rid) {
    if (!rid.isStr()) {
        return BSONObj();
    }

    key_string::TypeBits typeBits(key_string::Version::kLatestVersion);
    try {
        auto result = key_string::toBsonSafe(rid.getStr(), Ordering::allAscending(), typeBits);
        return result.getObjectField("").getOwned();
    } catch (const AssertionException&) {
        return BSONObj();
    }
}

BSONObj preImageIdFromRecordId(const RecordId& rid) {
    if (!rid.isStr()) {
        return BSONObj();
    }

    // The RecordId stores only the KeyString bytes. Supply a type-bits reader that decodes the
    // numeric applyOpsIndex as a long, preserving values larger than INT32_MAX.
    key_string::TypeBits typeBits(key_string::Version::kLatestVersion);
    typeBits.appendNumberLong();
    try {
        auto result = key_string::toBsonSafe(rid.getStr(), Ordering::allAscending(), typeBits);
        return result.getObjectField("").getOwned();
    } catch (const AssertionException&) {
        return BSONObj();
    }
}
}  // namespace

Timestamp getPreImageTimestamp(const RecordId& rid) {
    uassert(
        ErrorCodes::IllegalOperation, "Pre-image RecordId must be in string format", rid.isStr());
    auto ridBSON = preImageIdFromRecordIdWithoutTypeBits(rid);

    auto tsElem = ridBSON.getField(ChangeStreamPreImageId::kTsFieldName);
    uassert(ErrorCodes::IllegalOperation,
            "Pre-image RecordId must contain a 'ts' field",
            !tsElem.eoo());
    uassert(ErrorCodes::IllegalOperation,
            "Pre-image 'ts' must be a timestamp",
            tsElem.type() == BSONType::timestamp);
    return tsElem.timestamp();
}

std::pair<Timestamp, int64_t> getPreImageTimestampAndApplyOpsIndex(const RecordId& rid) {
    uassert(
        ErrorCodes::IllegalOperation, "Pre-image RecordId must be in string format", rid.isStr());
    auto ridBSON = preImageIdFromRecordId(rid);
    uassert(ErrorCodes::IllegalOperation,
            "Pre-image RecordId must contain exactly three fields",
            ridBSON.nFields() == 3);

    auto tsElem = ridBSON.getField(ChangeStreamPreImageId::kTsFieldName);
    uassert(ErrorCodes::IllegalOperation,
            "Pre-image RecordId must contain a 'ts' field",
            !tsElem.eoo());
    uassert(ErrorCodes::IllegalOperation,
            "Pre-image 'ts' must be a timestamp",
            tsElem.type() == BSONType::timestamp);

    auto applyOpsElem = ridBSON.getField(ChangeStreamPreImageId::kApplyOpsIndexFieldName);
    uassert(ErrorCodes::IllegalOperation,
            "Pre-image RecordId must contain an 'applyOpsIndex' field",
            !applyOpsElem.eoo());
    uassert(ErrorCodes::IllegalOperation,
            "Pre-image 'applyOpsIndex' must be a long",
            applyOpsElem.type() == BSONType::numberLong);

    return {tsElem.timestamp(), applyOpsElem.numberLong()};
}

uint128_t timestampAndApplyOpsIndexToNumber(const RecordId& rid) {
    auto [ts, applyOpsIndex] = getPreImageTimestampAndApplyOpsIndex(rid);
    return timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex);
}

uint128_t timestampAndApplyOpsIndexToNumber(Timestamp ts, int64_t applyOpsIndex) {
    // 'applyOpsIndex' cannot be negative. It is stored as an int64_t inside the records,
    // but must have a value >= 0.
    tassert(13836203, "Pre-image applyOpsIndex must be non-negative", applyOpsIndex >= 0);

    // The higher 65 bits of the resulting uint128_t value are the timestamp bits. The highest bit
    // is always cleared.
    uint128_t value = static_cast<uint128_t>(ts.asULL()) << kApplyOpsIndexBits;

    // The lower 63 bits of the resulting uint128_t value are the applyOpsIndex bits. The maximum
    // possible value of the applyOpsIndex has only 63 bits set. If the 'applyOpsIndex' part in the
    // lower half of the uint128_t value overflows, we want it to leak into the lower bits of the
    // upper half.
    value |= uint128_t(applyOpsIndex) & kBitMaskForApplyOpsIndex;

    return value;
}

std::pair<Timestamp, int64_t> timestampAndApplyOpsIndexFromNumber(uint128_t value) {
    // The 'applyOpsIndex' part are the lower 63 bits of the value.
    int64_t applyOpsIndex = static_cast<int64_t>(value & kBitMaskForApplyOpsIndex);

    // The timestamp part is contained in the upper 64 bits of the value.
    return {Timestamp(static_cast<unsigned long long>(value >> kApplyOpsIndexBits)), applyOpsIndex};
}

RecordId toRecordId(const ChangeStreamPreImageId& id) {
    return record_id_helpers::keyForElem(
        BSON(ChangeStreamPreImage::kIdFieldName << id.toBSON()).firstElement());
}

RecordIdBound getPreImageRecordIdForNsTimestampApplyOpsIndex(const UUID& nsUUID,
                                                             Timestamp ts,
                                                             int64_t applyOpsIndex) {
    return RecordIdBound(toRecordId(ChangeStreamPreImageId(nsUUID, ts, applyOpsIndex)));
}

RecordIdBound getAbsoluteMinPreImageRecordIdBoundForNs(const UUID& nsUUID) {
    return getPreImageRecordIdForNsTimestampApplyOpsIndex(nsUUID, Timestamp(), 0);
}

RecordIdBound getAbsoluteMaxPreImageRecordIdBoundForNs(const UUID& nsUUID) {
    return getPreImageRecordIdForNsTimestampApplyOpsIndex(
        nsUUID, Timestamp::max(), std::numeric_limits<int64_t>::max());
}

bool isPreImageRecordIdInRangeForNs(const RecordId& rid, const UUID& nsUUID) {
    if (!rid.isStr()) {
        return false;
    }

    const auto minRecordId = getAbsoluteMinPreImageRecordIdBoundForNs(nsUUID).recordId();
    const auto maxRecordId = getAbsoluteMaxPreImageRecordIdBoundForNs(nsUUID).recordId();
    if (rid < minRecordId || rid > maxRecordId) {
        return false;
    }
    // Range comparisons only examine the fields through 'ts'. Records with a missing or malformed
    // 'applyOpsIndex' can still sort inside the range, but cannot be decoded by equal-step
    // sampling, so they must not be treated as valid pre-image records.
    const auto id = preImageIdFromRecordId(rid);
    if (id.nFields() != 3) {
        return false;
    }

    const auto nsUUIDElem = id.getField(ChangeStreamPreImageId::kNsUUIDFieldName);
    if (nsUUIDElem.eoo() || nsUUIDElem.type() != BSONType::binData) {
        return false;
    }
    const auto parsedUUID = UUID::parse(nsUUIDElem);
    if (!parsedUUID.isOK() || parsedUUID.getValue() != nsUUID) {
        return false;
    }

    const auto tsElem = id.getField(ChangeStreamPreImageId::kTsFieldName);
    if (tsElem.eoo() || tsElem.type() != BSONType::timestamp) {
        return false;
    }

    const auto applyOpsIndexElem = id.getField(ChangeStreamPreImageId::kApplyOpsIndexFieldName);
    if (applyOpsIndexElem.eoo()) {
        return false;
    }
    return applyOpsIndexElem.type() == BSONType::numberLong && applyOpsIndexElem.numberLong() >= 0;
}

UUID getPreImageNsUUID(const BSONObj& preImageObj) {
    auto parsedUUID = UUID::parse(preImageObj[ChangeStreamPreImage::kIdFieldName]
                                      .Obj()[ChangeStreamPreImageId::kNsUUIDFieldName]);
    tassert(7027400, "Pre-image collection UUID must be of UUID type", parsedUUID.isOK());
    return std::move(parsedUUID.getValue());
}

boost::optional<UUID> tryGetPreImageNsUUID(const BSONObj& preImageObj) {
    const auto idElem = preImageObj[ChangeStreamPreImage::kIdFieldName];
    if (idElem.type() != BSONType::object) {
        return boost::none;
    }
    const auto uuidElem = idElem.Obj()[ChangeStreamPreImageId::kNsUUIDFieldName];
    if (uuidElem.eoo() || uuidElem.type() != BSONType::binData) {
        return boost::none;
    }
    auto parsedUUID = UUID::parse(uuidElem);
    if (!parsedUUID.isOK()) {
        return boost::none;
    }
    return std::move(parsedUUID.getValue());
}

Timestamp getMaxTSEligibleForTruncate(OperationContext* opCtx) {
    Timestamp allDurable = opCtx->getServiceContext()->getStorageEngine()->getAllDurableTimestamp();
    auto lastAppliedOpTime = repl::ReplicationCoordinator::get(opCtx)->getMyLastAppliedOpTime();
    return std::min(lastAppliedOpTime.getTimestamp(), allDurable);
}
}  // namespace change_stream_pre_image_id_util
}  // namespace mongo
