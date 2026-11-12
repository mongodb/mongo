/**
 *    Copyright (C) 2018-present MongoDB, Inc.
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

#include "mongo/util/modules.h"

#include <cstddef>
#include <vector>

namespace MONGO_MOD_PUBLIC mongo {

// Represents one modification from a source to a target. Specifies a change of 'targetSize' bytes
// starting at 'targetOffset', with the replacement data being 'sourceSize' bytes from
// 'sourceOffset'. The base addresses for these offsets are handled externally and not captured
// here.
struct DamageEvent {
    DamageEvent() = default;

    DamageEvent(size_t srcOffset, size_t srcSize, size_t tgtOffset, size_t tgtSize)
        : sourceOffset(srcOffset),
          sourceSize(srcSize),
          targetOffset(tgtOffset),
          targetSize(tgtSize) {}

    size_t sourceOffset;  // Offset from some base address to copy data from
    size_t sourceSize;    // Size of source data to copy. If 0, delete target data at targetOffset
    size_t targetOffset;  // Offset from some base address to apply the damage
    size_t targetSize;  // Size of target data to replace. If 0, insert source data at targetOffset
};

using DamageVector = std::vector<DamageEvent>;

/**
 * Applies 'damages' to the bytes of 'oldRecord' and returns the resulting record.
 * 'targetOffset' is an offset in that result. The unchanged bytes before each event are copied
 * from 'oldRecord'; the replacement bytes are copied from 'damageSource'.
 */
std::vector<char> applyDamageVector(const char* oldRecord,
                                    int oldSize,
                                    const char* damageSource,
                                    const DamageVector& damages);

}  // namespace MONGO_MOD_PUBLIC mongo
