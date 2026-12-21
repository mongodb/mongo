// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/namespace_string.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <memory>

[[MONGO_MOD_PUBLIC]];

namespace mongo {
class OperationContext;
class RecordStore;

namespace timeseries::storage {

/**
 * Owns the forward and reverse metadata dictionaries for one time-series collection.
 *
 * The forward dictionary returns the meta index for a given time partition and meta field value,
 * with mapping:
 * (time partition, meta value) -> meta index
 *
 * The reverse dictionary returns the meta value for a given time partition and meta index, with
 * mapping:
 * (time partition, meta index) -> meta value
 *
 * Time partitions and metadata indexes are stored in big-endian format so that bytewise comparison
 * matches numeric comparison; key order is (time partition, metadata index).
 *
 * On-disk format:
 * - internal-timeseriesMetaForward-<UUID>: String keys consisting of a two-byte big-endian time
 *   partition followed by the exact normalized BSON object; four-byte big-endian metadata indexes
 *   as values.
 * - internal-timeseriesMetaReverse-<UUID>: Six-byte String keys consisting of a two-byte time
 *   partition followed by a four-byte metadata index, both big-endian; exact normalized BSON
 *   objects as values.
 */
class MetaDictionaries {
public:
    ~MetaDictionaries();
    MetaDictionaries(MetaDictionaries&&) noexcept;
    MetaDictionaries& operator=(MetaDictionaries&&) noexcept;
    MetaDictionaries(const MetaDictionaries&) = delete;
    MetaDictionaries& operator=(const MetaDictionaries&) = delete;

    /**
     * Creates and persists the forward and reverse dictionaries for a given collection, or reopens
     * an existing pair without modifying its contents.
     *
     * If only one dictionary exists, it must be empty to be reused; otherwise, returns an error.
     * Reusing an empty dictionary is required because the storage engine may report successfully
     * dropping a table but leave it as empty, preventing its recreation.
     *
     * The caller must hold at least a MODE_IX lock on 'nss'.
     *
     * TODO SERVER-114575 - revisit whether dropping a layered table can still leave an empty entry.
     */
    static StatusWith<MetaDictionaries> create(OperationContext* opCtx,
                                               const NamespaceString& nss,
                                               const UUID& collectionUUID);

    /**
     * Given a time partition, a normalized meta field value, and a meta index, writes an entry with
     * (time partition, meta value) -> meta index to the forward dictionary and (time partition,
     * meta index) -> meta field value to the reverse dictionary.
     *
     * Returns KeyExists if either key already exists, even if its value is identical. Does not
     * overwrite or repair existing mappings. Errors from either write abort both writes.
     */
    Status addEntry(OperationContext* opCtx,
                    uint32_t timePartition,
                    const BSONObj& normalizedMetadata,
                    uint32_t metadataIndex);

    const UUID& collectionUUID() const {
        return _collectionUUID;
    }

private:
    friend class MetaDictionariesTest;

    MetaDictionaries(const NamespaceString& nss,
                     const UUID& collectionUUID,
                     std::unique_ptr<RecordStore> forward,
                     std::unique_ptr<RecordStore> reverse);

    NamespaceString _nss;
    UUID _collectionUUID;
    std::unique_ptr<RecordStore> _forward;
    std::unique_ptr<RecordStore> _reverse;
};

}  // namespace timeseries::storage
}  // namespace mongo
