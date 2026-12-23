// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/data_view.h"
#include "mongo/crypto/sha256_block.h"
#include "mongo/db/query/query_knobs/query_knob.h"
#include "mongo/util/modules.h"

#include <cstddef>
#include <span>

namespace mongo {

/**
 * The knob values of an operation that are part of its plan cache key, so that a plan chosen under
 * different knob values is not reused.
 */
class [[MONGO_MOD_PARENT_PRIVATE]] QueryKnobPlanCacheHash {
public:
    explicit QueryKnobPlanCacheHash(std::span<const QueryKnobValue> values);

    size_t hash() const {
        return ConstDataView(reinterpret_cast<const char*>(_sha.data())).read<size_t>();
    }

    bool operator==(const QueryKnobPlanCacheHash& other) const = default;

private:
    SHA256Block _sha;
};

}  // namespace mongo
