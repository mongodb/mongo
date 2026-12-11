// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"
#include "mongo/util/str.h"

#include <cstddef>

namespace mongo::index_key_limits {

/**
 * Throws CannotBuildIndexKeys if 'cumulativeKeyBytes', the total size of the keys generated so far
 * for a single document, exceeds 'maxKeyBytes'. A 'maxKeyBytes' of zero disables the limit.
 */
[[MONGO_MOD_PUBLIC]] inline void assertKeyBytesWithinLimit(size_t cumulativeKeyBytes,
                                                           size_t maxKeyBytes) {
    uassert(ErrorCodes::CannotBuildIndexKeys,
            str::stream() << "index key generation cannot exceed " << maxKeyBytes
                          << " bytes for a single document",
            maxKeyBytes == 0 || cumulativeKeyBytes <= maxKeyBytes);
}

}  // namespace mongo::index_key_limits
