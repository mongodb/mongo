// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/sample_memory_util.h"

#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo::ce {

namespace {
void checkWithinMemoryLimit(OperationContext* opCtx,
                            const SimpleMemoryUsageTracker& tracker,
                            bool trackerAlreadyAboveLimit) {
    // TODO SERVER-141469: Fall back to MP instead of only logging.
    // Only log when this charge goes over the limit, not on every charge after it.
    if (!trackerAlreadyAboveLimit && !tracker.withinMemoryLimit(opCtx)) {
        LOGV2(13839302,
              "Sampling exceeded the operation memory limit",
              "inUseTrackedMemoryBytes"_attr = tracker.inUseTrackedMemoryBytes(),
              "maxMemoryUsageBytes"_attr = tracker.maxAllowedMemoryUsageBytes(opCtx));
    }
}
}  // namespace

SimpleMemoryUsageToken chargeSampleMemory(OperationContext* opCtx, int64_t bytes) {
    tassert(13839300, "Charging sample memory requires an operation", opCtx);
    if (!feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
        return {};
    }
    OperationMemoryUsageTracker* opTracker =
        OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx);
    const bool trackerAlreadyAboveLimit = !opTracker->withinMemoryLimit(opCtx);
    SimpleMemoryUsageToken token(static_cast<size_t>(bytes), opTracker);
    checkWithinMemoryLimit(opCtx, *opTracker, trackerAlreadyAboveLimit);
    return token;
}

void chargeSampleMemory(OperationContext* opCtx, SimpleMemoryUsageToken& token, int64_t bytes) {
    tassert(13839301, "Charging sample memory requires an operation", opCtx);
    SimpleMemoryUsageTracker* tracker = token.tracker();
    if (!tracker) {
        return;
    }
    const bool trackerAlreadyAboveLimit = !tracker->withinMemoryLimit(opCtx);
    token.add(bytes);
    checkWithinMemoryLimit(opCtx, *tracker, trackerAlreadyAboveLimit);
}

}  // namespace mongo::ce
