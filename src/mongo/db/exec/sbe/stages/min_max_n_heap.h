// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/values/arith_common.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/exec/sbe/values/value_size.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace mongo::sbe {

inline int64_t validateMinMaxNSize(value::TagValueView n) {
    auto converted = genericNumConvert(n.tag, n.value, value::TypeTags::NumberInt64);
    uassert(13224210,
            "Expected $minN/$maxN 'n' to be convertible to a 64-bit integer",
            converted.tag() == value::TypeTags::NumberInt64);
    auto maxSize = value::bitcastTo<int64_t>(converted.value());
    uassert(13224211, "Expected $minN/$maxN 'n' to be positive", maxSize > 0);
    return maxSize;
}

inline const CollatorInterface* getCollator(const value::SlotAccessor* accessor) {
    if (!accessor) {
        return nullptr;
    }
    auto [tag, val] = accessor->getViewOfValue();
    tassert(13199700, "Collator has unexpected type", tag == value::TypeTags::collator);
    return value::getCollatorView(val);
}

template <class Comparator>
int32_t minMaxNInsert(value::Array& heap,
                      size_t maxSize,
                      int32_t memUsage,
                      int32_t memLimit,
                      const Comparator& comp,
                      value::TagValueOwned field) {
    auto& elems = heap.values();
    auto updateMemUsage = [&](int32_t removed) {
        int64_t newUsage = static_cast<int64_t>(memUsage) - removed +
            value::getApproximateSize(field.tag(), field.value());
        uassert(ErrorCodes::ExceededMemoryLimit,
                str::stream()
                    << "Accumulator used too much memory and spilling to disk cannot reduce memory "
                       "consumption any further. Memory limit: "
                    << memLimit << " bytes",
                newUsage < memLimit);
        memUsage = static_cast<int32_t>(newUsage);
    };

    if (heap.size() < maxSize) {
        updateMemUsage(0);
        heap.push_back(std::move(field));
        std::push_heap(elems.begin(), elems.end(), comp);
    } else if (const auto& root = elems.front(); comp(field.raw(), root)) {
        updateMemUsage(value::getApproximateSize(root.first, root.second));
        std::pop_heap(elems.begin(), elems.end(), comp);
        heap.setAt(maxSize - 1, std::move(field));
        std::push_heap(elems.begin(), elems.end(), comp);
    }

    return memUsage;
}

}  // namespace mongo::sbe
