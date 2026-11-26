// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status_with.h"
#include "mongo/db/database_name.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/service_context.h"
#include "mongo/util/concurrency/thread_pool_interface.h"
#include "mongo/util/modules.h"
#include "mongo/util/read_through_cache.h"
#include "mongo/util/uuid.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo::stats {

/**
 * Identifies one persisted field-stats document: the database, the collection UUID and the field
 * paths, in the canonical (sorted) order. Keying on the UUID rather than the namespace means a
 * dropped or recreated collection never serves the statistics of its predecessor.
 */
struct FieldStatsCacheKey {
    DatabaseName dbName;
    UUID collectionUuid;
    std::vector<std::string> fieldPaths;

    bool operator==(const FieldStatsCacheKey&) const = default;

    template <typename H>
    friend H AbslHashValue(H h, const FieldStatsCacheKey& key) {
        return H::combine(std::move(h), key.dbName, key.collectionUuid, key.fieldPaths);
    }
};

/**
 * Read-through cache of persisted field statistics of type 'T' (ce::SingleFieldStats or
 * ce::CompoundFieldStats). The 'loader' reads and converts the persisted document; it returns a
 * non-OK status when there are no usable statistics, which the cache reports as "not found"
 * (an empty handle). Absent statistics are not cached.
 */
template <typename T>
class FieldStatsCache : public ReadThroughCache<FieldStatsCacheKey, std::shared_ptr<const T>> {
    using Base = ReadThroughCache<FieldStatsCacheKey, std::shared_ptr<const T>>;

public:
    using Loader = std::function<StatusWith<std::shared_ptr<const T>>(OperationContext*,
                                                                      const FieldStatsCacheKey&)>;

    FieldStatsCache(Service* service, ThreadPoolInterface& threadPool, Loader loader, int size)
        : Base(
              _mutex,
              service,
              threadPool,
              [loader = std::move(loader)](OperationContext* opCtx,
                                           const FieldStatsCacheKey& key,
                                           const typename Base::ValueHandle&) {
                  auto swStats = loader(opCtx, key);
                  if (!swStats.isOK()) {
                      return typename Base::LookupResult(boost::none);
                  }
                  return typename Base::LookupResult(std::move(swStats.getValue()));
              },
              size) {}

    /**
     * Drops every cached entry of the collection, including lookups in flight.
     */
    void invalidateCollection(const UUID& collectionUuid) {
        this->invalidateKeyIf(
            [&](const FieldStatsCacheKey& key) { return key.collectionUuid == collectionUuid; });
    }

private:
    std::mutex _mutex;
};

}  // namespace mongo::stats
