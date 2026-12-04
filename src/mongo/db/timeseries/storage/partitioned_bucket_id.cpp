// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsontypes.h"

#include <fmt/format.h>

namespace mongo::timeseries::storage {

namespace {

constexpr uint64_t kSignBitMask = uint64_t{1} << 63;

// Flip the sign bit to map unsigned [0, UINT64_MAX] monotonically onto signed
// [INT64_MIN, INT64_MAX] so BSON NumberLong comparison order matches uint64_t order.
constexpr int64_t toOrderPreservingInt64(uint64_t value) {
    return static_cast<int64_t>(value ^ kSignBitMask);
}

constexpr uint64_t fromOrderPreservingInt64(int64_t value) {
    return static_cast<uint64_t>(value) ^ kSignBitMask;
}

}  // namespace

StatusWith<PartitionedBucketId> PartitionedBucketId::parse(const BSONElement& elem) {
    if (elem.type() != BSONType::numberLong) {
        return {ErrorCodes::TypeMismatch,
                fmt::format("Expected NumberLong for PartitionedBucketId, found {}",
                            typeName(elem.type()))};
    }
    return PartitionedBucketId(fromOrderPreservingInt64(elem._numberLong()));
}

void PartitionedBucketId::appendToBuilder(BSONObjBuilder* builder,
                                          std::string_view fieldName) const {
    builder->append(fieldName, toOrderPreservingInt64(_bucketId));
}

std::string PartitionedBucketId::toString() const {
    return fmt::format("{{timePartition: {}, metaIndex: {}, timeIndex: {}, counter: {}}}",
                       getTimePartition(),
                       getMetaIndex(),
                       getTimeIndex(),
                       getCounter());
}

}  // namespace mongo::timeseries::storage
