// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/db/index_builds/resumable_index_builds_gen.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/timer.h"

#include <cstdint>

[[MONGO_MOD_PUBLIC]];
namespace mongo::index_builds {

/*
 * Updates the duration, number of keys processed, and number of bytes processed for a given index
 * build phase. Updates both serverStatus and OTel metrics.
 */
void updatePhaseStats(IndexBuildPhaseEnum phase,
                      int64_t keysProcessed,
                      int64_t bytesProcessed,
                      int64_t durationMicros);

/**
 * Publishes the keys and bytes counted so far for 'phase', along with the time since the last
 * publish, once either count reaches its threshold or if 'force' is set. Publishing resets the
 * counts and advances 'durationLastUpdated'.
 */
void updateProcessedMetrics(IndexBuildPhaseEnum phase,
                            const Timer& timer,
                            int64_t* keysCounted,
                            int64_t* bytesCounted,
                            Microseconds* durationLastUpdated,
                            bool force = false);

}  // namespace mongo::index_builds
