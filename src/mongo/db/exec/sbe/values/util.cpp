// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/values/util.h"

#include <utility>

namespace mongo {
namespace sbe {
namespace value {

size_t getArraySize(TypeTags tag, Value value) {
    size_t result = 0;
    switch (tag) {
        case TypeTags::Array: {
            result = value::getArrayView(value)->size();
            break;
        }
        case TypeTags::InternalHashSet: {
            result = value::getInternalHashSetView(value)->size();
            break;
        }
        case TypeTags::bsonArray: {
            arrayForEach(
                tag, value, [&](value::TypeTags t_unused, value::Value v_unused) { result++; });
            break;
        }
        default:
            tasserted(10386600, "Cannot retrieve a length from a non-array type");
    }
    return result;
}

TagValueOwned setToArray(InternalHashSet* set) {
    auto result = TagValueOwned::fromRaw(makeNewArray());
    auto array = getArrayView(result.value());
    // Allocate before draining the set so that moving its elements cannot throw.
    array->reserve(set->size());
    auto& setValues = set->values();
    auto values =
        std::exchange(setValues, ValueSetType{0, setValues.hash_function(), setValues.key_eq()});
    for (auto [tag, val] : values) {
        array->push_back_raw(tag, val);
    }
    return result;
}

}  // namespace value
}  // namespace sbe
}  // namespace mongo
