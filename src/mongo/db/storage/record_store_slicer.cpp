// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/record_store_slicer.h"

#include "mongo/db/storage/record_store.h"
#include "mongo/util/assert_util.h"

#include <algorithm>
#include <memory>
#include <utility>

namespace mongo {

std::string_view toString(RecordStoreSliceStrategy strategy) {
    switch (strategy) {
        case RecordStoreSliceStrategy::kArithmeticStride:
            return "arithmeticStride";
        case RecordStoreSliceStrategy::kRandomCursorDistribution:
            return "randomCursorDistribution";
        case RecordStoreSliceStrategy::kOneSlice:
            return "oneSlice";
        case RecordStoreSliceStrategy::kEmptyStore:
            return "emptyStore";
    }
    MONGO_UNREACHABLE;
}

RecordStoreSlicePivots computeRecordStoreSlicePivots(OperationContext* opCtx,
                                                     RecoveryUnit& ru,
                                                     const RecordStore& recordStore,
                                                     size_t sliceCount) {
    // An empty record store has no first record, so a forward cursor that comes back empty is how
    // emptiness is detected. There is nothing to traverse, so describe no slices at all.
    const auto forwardCursor = recordStore.getCursor(opCtx, ru, /*forward=*/true);
    const auto firstRecord = forwardCursor->next();
    if (!firstRecord) {
        return {{}, RecordStoreSliceStrategy::kEmptyStore};
    }

    RecordStoreSliceStrategy strategy{RecordStoreSliceStrategy::kOneSlice};
    if (sliceCount <= 1) {
        return {{firstRecord->id}, strategy};
    }
    std::vector<RecordId> pivots{firstRecord->id};

    if (firstRecord->id.isStr()) {
        // Attempt to open a random cursor. If the API returns a null cursor, fallthrough to return
        // only the first recordId as a pivot.
        if (const auto randomCursor = recordStore.getRandomCursor(opCtx, ru)) {
            strategy = RecordStoreSliceStrategy::kRandomCursorDistribution;
            // Ask for one sample per interior boundary so the cursor spreads them across the store
            // rather than drawing each independently. Samples arrive unordered and may repeat.
            pivots.reserve(sliceCount);
            for (size_t i = 1; i < sliceCount; ++i) {
                if (const auto sample = randomCursor->next()) {
                    pivots.push_back(sample->id);
                }
            }
        }
    } else if (firstRecord->id.isLong()) {
        const int64_t first = firstRecord->id.getLong();
        const auto reverseCursor = recordStore.getCursor(opCtx, ru, /*forward=*/false);
        const auto lastRecord = reverseCursor->next();
        const int64_t last = lastRecord->id.getLong();
        if (last <= first) {
            return {pivots, strategy};
        }

        const int64_t stride = (last - first) / static_cast<int64_t>(sliceCount);
        if (stride <= 0) {
            return {pivots, strategy};
        }

        strategy = RecordStoreSliceStrategy::kArithmeticStride;
        pivots.reserve(sliceCount);
        for (size_t i = 1; i < sliceCount; ++i) {
            pivots.emplace_back(first + stride * static_cast<int64_t>(i));
        }
    }
    std::sort(pivots.begin(), pivots.end());
    pivots.erase(std::unique(pivots.begin(), pivots.end()), pivots.end());
    return {pivots, strategy};
}

}  // namespace mongo
