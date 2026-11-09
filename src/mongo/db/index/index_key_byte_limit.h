/**
 *    Copyright (C) 2026-present MongoDB, Inc.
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
MONGO_MOD_PUBLIC inline void assertKeyBytesWithinLimit(size_t cumulativeKeyBytes,
                                                       size_t maxKeyBytes) {
    uassert(ErrorCodes::CannotBuildIndexKeys,
            str::stream() << "index key generation cannot exceed " << maxKeyBytes
                          << " bytes for a single document",
            maxKeyBytes == 0 || cumulativeKeyBytes <= maxKeyBytes);
}

}  // namespace mongo::index_key_limits
