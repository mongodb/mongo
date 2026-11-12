/**
 *    Copyright (C) 2021-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */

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
    stdx::lock_guard<stdx::mutex> lk(_mutex);
    ++_version;
    _notifier.notify_all();
}

uint64_t CappedInsertNotifier::getVersion() const {
    stdx::lock_guard<stdx::mutex> lk(_mutex);
    return _version;
}

void CappedInsertNotifier::waitUntil(OperationContext* opCtx,
                                     uint64_t prevVersion,
                                     Date_t deadline) const {
    stdx::unique_lock<stdx::mutex> lk(_mutex);
    opCtx->waitForConditionOrInterruptUntil(_notifier, lk, deadline, [this, prevVersion]() {
        return _dead || prevVersion != _version;
    });
}

void CappedInsertNotifier::kill() {
    stdx::lock_guard<stdx::mutex> lk(_mutex);
    _dead = true;
    _notifier.notify_all();
}

bool CappedInsertNotifier::isDead() {
    stdx::lock_guard<stdx::mutex> lk(_mutex);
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
