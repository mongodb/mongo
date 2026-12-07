// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/operation_context.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/snapshot.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_util.h"
#include "mongo/util/assert_util.h"

#include <cstddef>
#include <limits>
#include <memory>

#include <wiredtiger.h>

namespace mongo {

class WiredTigerKeyValueBatch {
public:
    struct KeyValue {
        WiredTigerItem key;
        WiredTigerItem value;
    };

    // Fill buffered kv pairs and return the number of buffered pairs. If keys already exists, this
    // is a no-op and it will return the number of keys already in the buffer.
    size_t fill(OperationContext* opCtx, RecoveryUnit& ru, WT_CURSOR* cursor, size_t maxBatch);

    void clear();

    bool hasBuffered() const {
        return _pos < _kvsInBatch;
    }

    bool isExpired(RecoveryUnit& ru) const {
        return _snapshotId != ru.getSnapshotId();
    }

    [[nodiscard]] KeyValue nextFromBatch() {
        invariant(hasBuffered());
        const auto& key = _keys[_pos];
        const auto& value = _values[_pos];
        ++_pos;
        return {{key.data, key.size}, {value.data, value.size}};
    }

private:
    size_t _pos{std::numeric_limits<size_t>::max()};
    size_t _kvsInBatch{0};
    size_t _capacity{0};
    std::unique_ptr<WT_ITEM[]> _keys;
    std::unique_ptr<WT_ITEM[]> _values;
    SnapshotId _snapshotId;
};

}  // namespace mongo
