// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/record_store.h"

#include "mongo/db/operation_context.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/damage_vector.h"

#include <cstring>
#include <numeric>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {

void CappedInsertNotifier::notifyAll() const {
    std::lock_guard<std::mutex> lk(_mutex);
    ++_version;
    _notifier.notify_all();
}

uint64_t CappedInsertNotifier::getVersion() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _version;
}

void CappedInsertNotifier::waitUntil(OperationContext* opCtx,
                                     uint64_t prevVersion,
                                     Date_t deadline) const {
    std::unique_lock<std::mutex> lk(_mutex);
    opCtx->waitForConditionOrInterruptUntil(_notifier, lk, deadline, [this, prevVersion]() {
        return _dead || prevVersion != _version;
    });
}

void CappedInsertNotifier::kill() {
    std::lock_guard<std::mutex> lk(_mutex);
    _dead = true;
    _notifier.notify_all();
}

bool CappedInsertNotifier::isDead() {
    std::lock_guard<std::mutex> lk(_mutex);
    return _dead;
}

std::vector<char> applyDamageVector(const char* oldRecord,
                                    int oldSize,
                                    const char* damageSource,
                                    const DamageVector& damages) {
    const int len = std::accumulate(
        damages.begin(), damages.end(), oldSize, [](int bytes, const DamageEvent& damage) {
            return bytes + static_cast<int>(damage.sourceSize) -
                static_cast<int>(damage.targetSize);
        });

    std::vector<char> out(static_cast<size_t>(len));
    // 'targetOffset' is a location in the new record. Subtract the accumulated size change to
    // find the corresponding offset in the old record.
    int diffSize = 0;
    int curSize = 0;
    int oldOffset = 0;
    for (const auto& damage : damages) {
        const int unchanged = static_cast<int>(damage.targetOffset) - diffSize - oldOffset;
        std::memcpy(out.data() + curSize, oldRecord + oldOffset, static_cast<size_t>(unchanged));
        std::memcpy(out.data() + damage.targetOffset,
                    damageSource + damage.sourceOffset,
                    damage.sourceSize);
        oldOffset =
            static_cast<int>(damage.targetOffset) - diffSize + static_cast<int>(damage.targetSize);
        diffSize += static_cast<int>(damage.sourceSize) - static_cast<int>(damage.targetSize);
        curSize += unchanged + static_cast<int>(damage.sourceSize);
    }
    std::memcpy(
        out.data() + curSize, oldRecord + oldOffset, static_cast<size_t>(oldSize - oldOffset));
    return out;
}

}  // namespace mongo
