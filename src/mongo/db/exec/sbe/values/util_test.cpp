// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/values/util.h"

#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace mongo::sbe::value {
namespace {

TEST(SbeValueUtilTest, SetToArrayTransfersPayloadsAndEmptiesSet) {
    for (bool empty : {true, false}) {
        auto set = TagValueOwned::fromRaw(makeNewInternalHashSet());
        auto setView = getInternalHashSetView(set.value());
        if (!empty) {
            setView->push_back(TagValueOwned::fromRaw(makeNewString("a heap-allocated string")));
            auto object = TagValueOwned::fromRaw(makeNewObject());
            getObjectView(object.value())->push_back("nested", TagValueOwned::numberInt32(1));
            setView->push_back(std::move(object));
            auto array = TagValueOwned::fromRaw(makeNewArray());
            getArrayView(array.value())->push_back(TagValueOwned::numberInt32(2));
            setView->push_back(std::move(array));
            setView->push_back(TagValueOwned::numberInt32(42));
        }
        std::vector<std::pair<TypeTags, Value>> expected(setView->values().begin(),
                                                         setView->values().end());

        auto result = setToArray(setView);
        ASSERT_EQ(result.tag(), TypeTags::Array);
        ASSERT_EQ(setView->size(), 0u);
        const auto& actual = getArrayView(result.value())->values();
        ASSERT_TRUE(
            std::is_permutation(expected.begin(), expected.end(), actual.begin(), actual.end()));
    }
}

}  // namespace
}  // namespace mongo::sbe::value
