// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/wiredtiger/wiredtiger_key_value_batch.h"

#include "mongo/db/storage/execution_context.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_error_util.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_prepare_conflict.h"
#include "mongo/util/assert_util.h"

namespace mongo {

void WiredTigerKeyValueBatch::clear() {
    _pos = std::numeric_limits<size_t>::max();
    _kvsInBatch = 0;
}

WiredTigerKeyValueBatch::KeyValue WiredTigerKeyValueBatch::nextFromBatch() {
    invariant(hasBuffered());
    const auto& key = _keys[_pos];
    const auto& value = _values[_pos];
    ++_pos;
    return {{key.data, key.size}, {value.data, value.size}};
}

size_t WiredTigerKeyValueBatch::fill(OperationContext* opCtx,
                                     RecoveryUnit& ru,
                                     WT_CURSOR* cursor,
                                     size_t maxBatch) {
    if (hasBuffered()) {
        return _kvsInBatch - _pos;
    }

    clear();
    if (maxBatch > _capacity) {
        _keys = std::make_unique_for_overwrite<WT_ITEM[]>(maxBatch);
        _values = std::make_unique_for_overwrite<WT_ITEM[]>(maxBatch);
        _capacity = maxBatch;
    }
    const int ret = wiredTigerPrepareConflictRetry(
        *opCtx, StorageExecutionContext::get(opCtx)->getPrepareConflictTracker(), ru, [&] {
            return cursor->next_raw_key_value_batch(
                cursor, _keys.get(), _values.get(), maxBatch, &_kvsInBatch);
        });
    if (ret == WT_NOTFOUND) {
        clear();
        return 0;
    }
    invariantWTOK(ret, cursor->session);
    _pos = 0;
    return _kvsInBatch;
}

}  // namespace mongo
