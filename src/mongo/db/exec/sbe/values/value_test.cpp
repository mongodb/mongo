// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/values/value.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/sort_spec.h"
#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/exec/sbe/values/util.h"
#include "mongo/db/exec/sbe/values/value_size.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/stage_builder/sbe/tests/sbe_builder_test_fixture.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"

#include <bit>
#include <functional>
#include <limits>
#include <string_view>
#include <tuple>
#include <vector>


namespace mongo::sbe {
using namespace std::literals::string_view_literals;

class SbeValueTest : public SbeStageBuilderTestFixture {};

TEST_F(SbeValueTest, CompareTwoObjectsWithSubobjectsOfDifferentTypesWithDifferentFieldNames) {
    auto lhsObj = BSON("a" << kMinBSONKey);
    auto rhsObj = BSON("a" << BSON("c" << 1));
    value::TagValueOwned lhs = value::TagValueOwned::fromRaw(value::copyValue(
        value::TypeTags::bsonObject, value::bitcastFrom<const char*>(lhsObj.objdata())));

    value::TagValueOwned rhs = value::TagValueOwned::fromRaw(value::copyValue(
        value::TypeTags::bsonObject, value::bitcastFrom<const char*>(rhsObj.objdata())));

    // LHS should compare less than RHS.
    auto [cmpTag, cmpVal] = value::compareValue(lhs.tag(), lhs.value(), rhs.tag(), rhs.value());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), -1);
}

TEST_F(SbeValueTest, CompareTwoInternalHashSets) {
    using ValueFnType = void(value::InternalHashSet*);
    using AssertFnType = void(value::TypeTags, value::Value, value::TypeTags, value::Value);

    auto internalHashSetComparisonTestGenFn = [](std::function<ValueFnType> lhsValueGenFn,
                                                 std::function<ValueFnType> rhsValueGenFn,
                                                 std::function<AssertFnType> assertFn) {
        value::TagValueOwned lhs = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
        auto lhsView = value::getInternalHashSetView(lhs.value());
        lhsValueGenFn(lhsView);

        value::TagValueOwned rhs = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
        auto rhsView = value::getInternalHashSetView(rhs.value());
        rhsValueGenFn(rhsView);

        assertFn(lhs.tag(), lhs.value(), rhs.tag(), rhs.value());
    };

    auto internalHashSetEqualityComparisonTestGenFn =
        [&](std::function<ValueFnType> lhsValueGenFn, std::function<ValueFnType> rhsValueGenFn) {
            internalHashSetComparisonTestGenFn(
                lhsValueGenFn,
                rhsValueGenFn,
                [&](value::TypeTags lhsTag,
                    value::Value lhsVal,
                    value::TypeTags rhsTag,
                    value::Value rhsVal) {
                    ASSERT(valueEquals(lhsTag, lhsVal, rhsTag, rhsVal))
                        << "lhs array set: " << std::make_pair(lhsTag, lhsVal)
                        << "rhs array set: " << std::make_pair(rhsTag, rhsVal);
                });
        };

    auto internalHashSetInequalityComparisonTestGenFn =
        [&](std::function<ValueFnType> lhsValueGenFn, std::function<ValueFnType> rhsValueGenFn) {
            internalHashSetComparisonTestGenFn(
                lhsValueGenFn,
                rhsValueGenFn,
                [&](value::TypeTags lhsTag,
                    value::Value lhsVal,
                    value::TypeTags rhsTag,
                    value::Value rhsVal) {
                    ASSERT(!valueEquals(lhsTag, lhsVal, rhsTag, rhsVal))
                        << "lhs array set: " << std::make_pair(lhsTag, lhsVal)
                        << "rhs array set: " << std::make_pair(rhsTag, rhsVal);
                });
        };

    auto addShortStringFn = [](value::InternalHashSet* set) {
        auto [rhsItemTag, rhsItemVal] = value::makeSmallString("abc"sv);
        set->push_back_raw(rhsItemTag, rhsItemVal);
    };
    auto addLongStringFn = [](value::InternalHashSet* set) {
        auto [rhsItemTag, rhsItemVal] = value::makeNewString("a long enough string"sv);
        set->push_back_raw(rhsItemTag, rhsItemVal);
    };
    auto addArrayFn = [](value::InternalHashSet* set) {
        auto bsonArr = BSON_ARRAY(1 << 2 << 3);
        auto [rhsItemTag, rhsItemVal] = value::copyValue(
            value::TypeTags::bsonArray, value::bitcastFrom<const char*>(bsonArr.objdata()));
        set->push_back_raw(rhsItemTag, rhsItemVal);
    };
    auto addObjectFn = [](value::InternalHashSet* set) {
        auto bsonObj = BSON("c" << 1);
        auto [rhsItemTag, rhsItemVal] = value::copyValue(
            value::TypeTags::bsonObject, value::bitcastFrom<const char*>(bsonObj.objdata()));
        set->push_back_raw(rhsItemTag, rhsItemVal);
    };
    auto addLongStringMultipleTimesFn = [&](value::InternalHashSet* set) {
        auto initSize = set->size();
        addLongStringFn(set);
        addLongStringFn(set);
        addLongStringFn(set);
        ASSERT(set->size() == initSize + 1)
            << "set: " << set << " should be of size " << initSize + 1;
    };
    auto addMultipleDecimalFn = [](value::InternalHashSet* set) {
        auto initSize = set->size();
        auto [rhsItemTag1, rhsItemVal1] = value::makeCopyDecimal(Decimal128{"3.14"});
        set->push_back_raw(rhsItemTag1, rhsItemVal1);
        auto [rhsItemTag2, rhsItemVal2] = value::makeCopyDecimal(Decimal128{"2.71"});
        set->push_back_raw(rhsItemTag2, rhsItemVal2);
        auto [rhsItemTag3, rhsItemVal3] = value::makeCopyDecimal(Decimal128{"3.14"});
        set->push_back_raw(rhsItemTag3, rhsItemVal3);
        ASSERT(set->size() == initSize + 2)
            << "set: " << set << " should be of size " << initSize + 2;
    };

    // Compare InternalHashSets with single element of different (and mostly complex) types.
    internalHashSetEqualityComparisonTestGenFn(addShortStringFn, addShortStringFn);
    internalHashSetEqualityComparisonTestGenFn(addLongStringFn, addLongStringFn);
    internalHashSetEqualityComparisonTestGenFn(addArrayFn, addArrayFn);
    internalHashSetEqualityComparisonTestGenFn(addObjectFn, addObjectFn);
    internalHashSetEqualityComparisonTestGenFn(addMultipleDecimalFn, addMultipleDecimalFn);
    // Check whether adding a single complex type multiple times doesn't break the equality.
    internalHashSetEqualityComparisonTestGenFn(addLongStringMultipleTimesFn,
                                               addLongStringMultipleTimesFn);
    // Check whether the insertion into InternalHashSet is order agnostic.
    internalHashSetEqualityComparisonTestGenFn(
        [&](value::InternalHashSet* set) {
            addArrayFn(set);
            addMultipleDecimalFn(set);
            addObjectFn(set);
            addLongStringFn(set);
        },
        [&](value::InternalHashSet* set) {
            addObjectFn(set);
            addLongStringFn(set);
            addArrayFn(set);
            addMultipleDecimalFn(set);
        });

    // Check inequal InternalHashSets are actually not equal.
    internalHashSetInequalityComparisonTestGenFn(addShortStringFn, addLongStringFn);
    internalHashSetInequalityComparisonTestGenFn(addArrayFn, addObjectFn);
    internalHashSetInequalityComparisonTestGenFn(addMultipleDecimalFn, addObjectFn);
}

void insertIntoMapType(value::ValueMapType<size_t>* map,
                       value::TypeTags keyTag,
                       value::Value keyVal,
                       size_t value) {
    value::TagValueOwned key = value::TagValueOwned::fromRaw(keyTag, keyVal);
    auto [_, inserted] = map->insert({keyTag, keyVal}, value);
    if (inserted) {
        key.reset();
    }
}

void releaseMapType(const value::ValueMapType<size_t>& map) {
    for (const auto& e : map) {
        auto [subTag, subVal] = e.first;
        value::releaseValue(subTag, subVal);
    }
}

TEST_F(SbeValueTest, CompareTwoValueMapTypes) {
    using MapType = value::ValueMapType<size_t>;
    using ValueFnType = void(MapType*);
    using AssertFnType = void(const MapType&, const MapType&);

    auto valueMapTypeComparisonTestGenFn = [](std::function<ValueFnType> lhsValueGenFn,
                                              std::function<ValueFnType> rhsValueGenFn,
                                              std::function<AssertFnType> assertFn) {
        CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);

        MapType lhsMap{0, value::ValueHash(&collator), value::ValueEq(&collator)};
        lhsValueGenFn(&lhsMap);

        MapType rhsMap{0, value::ValueHash(&collator), value::ValueEq(&collator)};
        rhsValueGenFn(&rhsMap);

        assertFn(lhsMap, rhsMap);

        releaseMapType(lhsMap);
        releaseMapType(rhsMap);
    };

    auto valueMapTypeEqualityComparisonTestGenFn = [&](std::function<ValueFnType> lhsValueGenFn,
                                                       std::function<ValueFnType> rhsValueGenFn) {
        valueMapTypeComparisonTestGenFn(
            lhsValueGenFn, rhsValueGenFn, [&](const MapType& lhs, const MapType& rhs) {
                ASSERT(lhs == rhs);
            });
    };

    auto valueMapTypeInequalityComparisonTestGenFn = [&](std::function<ValueFnType> lhsValueGenFn,
                                                         std::function<ValueFnType> rhsValueGenFn) {
        valueMapTypeComparisonTestGenFn(
            lhsValueGenFn, rhsValueGenFn, [&](const MapType& lhs, const MapType& rhs) {
                ASSERT(lhs != rhs);
            });
    };

    auto addShortStringKeyFn = [](MapType* map) {
        auto [rhsItemTag, rhsItemVal] = value::makeSmallString("abc"sv);
        insertIntoMapType(map, rhsItemTag, rhsItemVal, 1);
    };
    auto addLongStringKeyFn1 = [](MapType* map) {
        auto [rhsItemTag, rhsItemVal] = value::makeNewString("a long enough string"sv);
        insertIntoMapType(map, rhsItemTag, rhsItemVal, 2);
    };
    auto addLongStringKeyFn2 = [](MapType* map) {
        auto [rhsItemTag, rhsItemVal] = value::makeNewString("a long enough string"sv);
        insertIntoMapType(map, rhsItemTag, rhsItemVal, 12);
    };
    auto addArrayKeyFn = [](MapType* map) {
        auto bsonArr = BSON_ARRAY(1 << 2 << 3);
        auto [rhsItemTag, rhsItemVal] = value::copyValue(
            value::TypeTags::bsonArray, value::bitcastFrom<const char*>(bsonArr.objdata()));
        insertIntoMapType(map, rhsItemTag, rhsItemVal, 3);
    };
    auto addObjectKeyFn = [](MapType* map) {
        auto bsonObj = BSON("c" << 1);
        auto [rhsItemTag, rhsItemVal] = value::copyValue(
            value::TypeTags::bsonObject, value::bitcastFrom<const char*>(bsonObj.objdata()));
        insertIntoMapType(map, rhsItemTag, rhsItemVal, 4);
    };
    auto addLongStringMultipleTimesKeyFn = [&](MapType* map) {
        auto initSize = map->size();
        addLongStringKeyFn1(map);
        addLongStringKeyFn1(map);
        addLongStringKeyFn1(map);
        ASSERT(map->size() == initSize + 1)
            << "map: " << map << " should be of size " << initSize + 1;
    };
    auto addMultipleDecimalKeyFn = [](MapType* map) {
        auto initSize = map->size();
        auto [rhsItemTag1, rhsItemVal1] = value::makeCopyDecimal(Decimal128{"3.14"});
        insertIntoMapType(map, rhsItemTag1, rhsItemVal1, 5);
        auto [rhsItemTag2, rhsItemVal2] = value::makeCopyDecimal(Decimal128{"2.71"});
        insertIntoMapType(map, rhsItemTag2, rhsItemVal2, 6);
        auto [rhsItemTag3, rhsItemVal3] = value::makeCopyDecimal(Decimal128{"3.14"});
        insertIntoMapType(map, rhsItemTag3, rhsItemVal3, 7);
        ASSERT(map->size() == initSize + 2)
            << "map: " << map << " should be of size " << initSize + 2;
    };

    // Compare MapTypes with single element of different (and mostly complex) types.
    valueMapTypeEqualityComparisonTestGenFn(addShortStringKeyFn, addShortStringKeyFn);
    valueMapTypeEqualityComparisonTestGenFn(addLongStringKeyFn1, addLongStringKeyFn1);
    valueMapTypeEqualityComparisonTestGenFn(addArrayKeyFn, addArrayKeyFn);
    valueMapTypeEqualityComparisonTestGenFn(addObjectKeyFn, addObjectKeyFn);
    valueMapTypeEqualityComparisonTestGenFn(addMultipleDecimalKeyFn, addMultipleDecimalKeyFn);
    // Check whether adding a single complex type multiple times doesn't break the equality.
    valueMapTypeEqualityComparisonTestGenFn(addLongStringMultipleTimesKeyFn,
                                            addLongStringMultipleTimesKeyFn);
    // Check whether the insertion into MapType is order agnostic.
    valueMapTypeEqualityComparisonTestGenFn(
        [&](MapType* map) {
            addArrayKeyFn(map);
            addMultipleDecimalKeyFn(map);
            addObjectKeyFn(map);
            addLongStringKeyFn1(map);
        },
        [&](MapType* map) {
            addObjectKeyFn(map);
            addLongStringKeyFn1(map);
            addArrayKeyFn(map);
            addMultipleDecimalKeyFn(map);
        });

    // Check inequal MapTypes are actually not equal.
    valueMapTypeInequalityComparisonTestGenFn(addShortStringKeyFn, addLongStringKeyFn1);
    valueMapTypeInequalityComparisonTestGenFn(addLongStringKeyFn1, addLongStringKeyFn2);
    valueMapTypeInequalityComparisonTestGenFn(addArrayKeyFn, addObjectKeyFn);
    valueMapTypeInequalityComparisonTestGenFn(addMultipleDecimalKeyFn, addObjectKeyFn);
}

TEST_F(SbeValueTest, ArrayMoveIsDestructive) {
    // Test that moving one SBE Array into another destroys the contents
    // of the first one.
    value::Array arr1;
    auto pushStr = [](value::Array* arr, std::string_view str) {
        auto [t, v] = value::makeBigString(str);
        arr->push_back_raw(t, v);
    };

    pushStr(&arr1, "foo");
    pushStr(&arr1, "bar");

    value::Array arr2 = std::move(arr1);

    // arr1 should not hold dangling pointers to the values now owned by arr2.
    ASSERT_EQ(arr1.size(), 0);  // NOLINT(bugprone-use-after-move)
}

TEST_F(SbeValueTest, ArrayFactoryMakesEmptyOwnedArray) {
    auto array = value::TagValueOwned::array();
    ASSERT_EQ(array.tag(), value::TypeTags::Array);
    ASSERT_EQ(value::getArrayView(array.value())->size(), 0);
}

TEST_F(SbeValueTest, ArrayTakeValuesTransfersOwnership) {
    value::Array array;
    auto string = value::TagValueOwned::fromRaw(value::makeBigString("an allocating string"));
    auto original = string.view();
    array.push_back(std::move(string));
    array.push_back(value::TagValueOwned::numberInt32(42));
    auto elements = array.takeValues();
    ASSERT_EQ(array.size(), 0);
    ASSERT_TRUE(array.takeValues().empty());
    ASSERT_EQ(elements.size(), 2);
    ASSERT_EQ(elements[0].tag(), original.tag);
    ASSERT_EQ(elements[0].value(), original.value);
    ASSERT_EQ(elements[1].value(), value::bitcastFrom<int32_t>(42));
    array.push_back(value::TagValueOwned::numberInt32(7));
    array.clear();
    ASSERT_EQ(value::getStringView(elements[0].tag(), elements[0].value()), "an allocating string");
}

TEST_F(SbeValueTest, ArrayForEachMoveIsDestructive) {
    value::TagValueOwned arrOwned = value::TagValueOwned::fromRaw(value::makeNewArray());

    value::Array& arr1 = *value::getArrayView(arrOwned.value());

    auto pushStr = [](value::Array* arr, std::string_view str) {
        auto [t, v] = value::makeBigString(str);
        arr->push_back_raw(t, v);
    };

    pushStr(&arr1, "foo");
    pushStr(&arr1, "bar");

    {
        auto [elTag, elVal] = arr1.getAt(0);
        ASSERT_TRUE(value::isString(elTag));
    }
    {
        auto [elTag, elVal] = arr1.getAt(1);
        ASSERT_TRUE(value::isString(elTag));
    }

    value::Array arr2;
    // Move elements from arr1 into arr2.
    value::arrayForEach<true>(
        arrOwned.tag(), arrOwned.value(), [&](value::TypeTags elTag, value::Value elVal) {
            arr2.push_back_raw(elTag, elVal);
        });

    ASSERT_EQ(arr1.size(), 0);
    {
        auto [elTag, elVal] = arr2.getAt(0);
        ASSERT_TRUE(value::isString(elTag));
    }
    {
        auto [elTag, elVal] = arr2.getAt(1);
        ASSERT_TRUE(value::isString(elTag));
    }
}

TEST_F(SbeValueTest, InternalHashSetForEachMoveIsDestructive) {
    value::TagValueOwned arrSetOwned =
        value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());

    value::InternalHashSet& arr1 = *value::getInternalHashSetView(arrSetOwned.value());

    auto pushStr = [](value::InternalHashSet* arr, std::string_view str) {
        auto [t, v] = value::makeBigString(str);
        arr->push_back_raw(t, v);
    };

    pushStr(&arr1, "foo");
    pushStr(&arr1, "bar");

    ASSERT_EQ(arr1.size(), 2);

    value::InternalHashSet arr2;
    // Move elements from arr1 into arr2.
    value::arrayForEach<true>(
        arrSetOwned.tag(), arrSetOwned.value(), [&](value::TypeTags elTag, value::Value elVal) {
            arr2.push_back_raw(elTag, elVal);
        });

    ASSERT_EQ(arr1.size(), 0);
    ASSERT_EQ(arr2.size(), 2);
}

TEST_F(SbeValueTest, InternalHashSetPushBackCloneOwned) {
    value::InternalHashSet set;

    value::TagValueOwned abc1 = value::TagValueOwned::fromRaw(value::makeSmallString("abc"sv));
    ASSERT_TRUE(set.push_back(std::move(abc1)));
    ASSERT_EQ(set.size(), 1u);
    ASSERT_TRUE(set.values().contains(value::makeSmallString("abc"sv)));

    value::TagValueOwned abc2 = value::TagValueOwned::fromRaw(value::makeSmallString("abc"sv));
    ASSERT_FALSE(set.push_back(std::move(abc2)));
    ASSERT_EQ(set.size(), 1u);

    value::TagValueOwned nothing = value::TagValueOwned::nothing();
    ASSERT_FALSE(set.push_back(std::move(nothing)));
    ASSERT_EQ(set.size(), 1u);

    value::TagValueOwned bigStr =
        value::TagValueOwned::fromRaw(value::makeBigString("a long enough string"sv));
    const char* originalPtr = value::bitcastTo<const char*>(bigStr.value());
    ASSERT_TRUE(set.push_back(std::move(bigStr)));
    auto it = set.values().find(
        {value::TypeTags::StringBig, value::bitcastFrom<const char*>(originalPtr)});
    ASSERT_TRUE(it != set.values().end());
    ASSERT_EQ(value::bitcastTo<const char*>(it->second), originalPtr);
}

namespace {
/**
 * Extended type ops whose makeCopy() always throws a DBException (which is not std::bad_alloc).
 * Used to force value::copyValue() to throw while a hashed container is being mutated.
 */
struct ThrowingCopyTypeOps {
    static std::pair<value::TypeTags, value::Value> makeCopy(value::Value) {
        uasserted(13955300, "simulated copyValue() failure");
    }

    static void release(value::Value) {}

    static std::string print(value::Value) {
        return "ThrowingCopy";
    }

    static size_t getApproxSize(value::Value) {
        return 0;
    }

    static constexpr value::ExtendedTypeOps typeOps{&makeCopy, &release, &print, &getApproxSize};
};

/**
 * RAII helper that installs custom extended type ops for a tag and restores the previously
 * registered ops on destruction.
 */
class ScopedExtendedTypeOpsOverride {
public:
    ScopedExtendedTypeOpsOverride(value::TypeTags tag, const value::ExtendedTypeOps* ops)
        : _tag(tag), _previousOps(value::getExtendedTypeOps(tag)) {
        value::registerExtendedTypeOps(tag, ops);
    }

    ~ScopedExtendedTypeOpsOverride() {
        value::registerExtendedTypeOps(_tag, _previousOps);
    }

    ScopedExtendedTypeOpsOverride(const ScopedExtendedTypeOpsOverride&) = delete;
    ScopedExtendedTypeOpsOverride& operator=(const ScopedExtendedTypeOpsOverride&) = delete;

private:
    const value::TypeTags _tag;
    const value::ExtendedTypeOps* const _previousOps;
};
}  // namespace

TEST_F(SbeValueTest, InternalHashSetPushBackCloneIsExceptionSafe) {
    // Force value::copyValue() to throw a DBException (a non-std::bad_alloc exception) for values
    // of a type that can be held by an InternalHashSet.
    ScopedExtendedTypeOpsOverride overrideOps(value::TypeTags::pcreRegex,
                                              &ThrowingCopyTypeOps::typeOps);

    value::InternalHashSet set;

    const auto tag = value::TypeTags::pcreRegex;
    const auto val = value::bitcastFrom<char*>(reinterpret_cast<char*>(0x1));

    ASSERT_THROWS_CODE(set.push_back_clone(tag, val), DBException, 13955300);

    // The failed copy must leave the set unchanged.
    ASSERT_EQ(set.size(), 0);
}

TEST_F(SbeValueTest, InsertLazyGrowsCapacityGeometrically) {
    // Inserting distinct elements one at a time through insert_lazy() must grow the underlying
    // container's capacity in a geometric (roughly doubling) sequence, not by a single slot per
    // insert. This pins the amortized O(1) behavior that insert_lazy()'s internal reserve() relies
    // on, so a change to an exact-fit allocation strategy would be caught here.
    value::ValueSetType set(0, value::ValueHash(nullptr), value::ValueEq(nullptr));

    static constexpr size_t kNumElements = 10'000;

    // The capacity observed after each insert that changed it, starting with the initial capacity.
    std::vector<size_t> capacities{set.capacity()};
    for (size_t i = 0; i < kNumElements; ++i) {
        const std::pair key{value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(i)};
        auto [it, inserted] = set.insert_lazy(key, [&]() { return key; });
        ASSERT_TRUE(inserted);
        if (set.capacity() != capacities.back()) {
            capacities.push_back(set.capacity());
        }
    }

    ASSERT_EQ(set.size(), static_cast<size_t>(kNumElements));

    ASSERT_THAT(capacities, testing::SizeIs(testing::Lt(2 * std::log2(kNumElements))))
        << "The capacity must only change a logarithmic number of times";

    // Growth must be geometric rather than linear, but the factor does not have to be 2.
    // Any factor of at least 1.5 is accepted, including Abseil's (2^k - 1) sequence.
    for (size_t i = 1; i < capacities.size(); ++i) {
        ASSERT_GE(2 * capacities[i], 3 * capacities[i - 1])
            << "Growth steps must increase capacity by a factor of at least 1.5. "
            << "Capacity sequence: " << testing::PrintToString(capacities);
    }

    // The final capacity must stay within a small constant factor of the element count.
    ASSERT_LE(set.capacity(), 4 * static_cast<size_t>(kNumElements));
}

template <typename... Args>
std::pair<value::TypeTags, value::Value> createArray(Args... args) {
    auto [arrayTag, arrayVal] = value::makeNewArray();
    auto array = value::getArrayView(arrayVal);
    for (const auto& [tag, val] : {args...}) {
        array->push_back_raw(tag, val);
    }
    return {arrayTag, arrayVal};
}

TEST_F(SbeValueTest, SortSpecCompareSingleValueAsc) {
    auto sortSpecBson = BSON("x" << 1);
    SortSpec sortSpec(sortSpecBson);

    auto [tag1, val1] = std::make_pair(value::TypeTags::NumberInt32, 1);
    auto [tag2, val2] = std::make_pair(value::TypeTags::NumberInt32, 2);

    auto [cmpTag, cmpVal] = sortSpec.compare(tag1, val1, tag2, val2);
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), -1);

    std::tie(cmpTag, cmpVal) = sortSpec.compare(tag2, val2, tag1, val1);
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 1);

    std::tie(cmpTag, cmpVal) = sortSpec.compare(tag1, val1, tag1, val1);
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 0);
}

TEST_F(SbeValueTest, SortSpecCompareSingleValueDsc) {
    auto sortSpecBson = BSON("x" << -1);
    SortSpec sortSpec(sortSpecBson);

    auto [tag1, val1] = std::make_pair(value::TypeTags::NumberInt32, 1);
    auto [tag2, val2] = std::make_pair(value::TypeTags::NumberInt32, 2);

    auto [cmpTag, cmpVal] = sortSpec.compare(tag1, val1, tag2, val2);
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 1);

    std::tie(cmpTag, cmpVal) = sortSpec.compare(tag2, val2, tag1, val1);
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), -1);

    std::tie(cmpTag, cmpVal) = sortSpec.compare(tag1, val1, tag1, val1);
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 0);
}

TEST_F(SbeValueTest, SortSpecCompareCollation) {
    auto sortSpecBson = BSON("x" << 1);
    SortSpec sortSpec(sortSpecBson);

    value::TagValueOwned str1 = value::TagValueOwned::fromRaw(value::makeBigString("12345678"));
    value::TagValueOwned str2 = value::TagValueOwned::fromRaw(value::makeBigString("87654321"));

    auto collator =
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kReverseString);

    auto [cmpTag, cmpVal] =
        sortSpec.compare(str1.tag(), str1.value(), str2.tag(), str2.value(), collator.get());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 1);

    std::tie(cmpTag, cmpVal) =
        sortSpec.compare(str2.tag(), str2.value(), str1.tag(), str1.value(), collator.get());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), -1);

    std::tie(cmpTag, cmpVal) =
        sortSpec.compare(str1.tag(), str1.value(), str1.tag(), str1.value(), collator.get());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 0);
}

TEST_F(SbeValueTest, SortSpecCompareMultiValueMix) {
    auto sortSpecBson = BSON("x" << 1 << "y" << -1);
    SortSpec sortSpec(sortSpecBson);

    value::TagValueOwned arr11 = value::TagValueOwned::fromRaw(
        createArray(value::makeBigString("11111111"), value::makeBigString("11111111")));
    value::TagValueOwned arr12 = value::TagValueOwned::fromRaw(
        createArray(value::makeBigString("11111111"), value::makeBigString("22222222")));
    value::TagValueOwned arr21 = value::TagValueOwned::fromRaw(
        createArray(value::makeBigString("22222222"), value::makeBigString("11111111")));

    auto [cmpTag, cmpVal] =
        sortSpec.compare(arr11.tag(), arr11.value(), arr21.tag(), arr21.value());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), -1);

    std::tie(cmpTag, cmpVal) =
        sortSpec.compare(arr11.tag(), arr11.value(), arr12.tag(), arr12.value());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 1);

    std::tie(cmpTag, cmpVal) =
        sortSpec.compare(arr21.tag(), arr21.value(), arr11.tag(), arr11.value());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 1);

    std::tie(cmpTag, cmpVal) =
        sortSpec.compare(arr12.tag(), arr12.value(), arr11.tag(), arr11.value());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), -1);

    std::tie(cmpTag, cmpVal) =
        sortSpec.compare(arr11.tag(), arr11.value(), arr11.tag(), arr11.value());
    ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 0);
}

TEST_F(SbeValueTest, SortSpecCompareInvalid) {
    auto sortSpecBson = BSON("x" << 1 << "y" << -1);
    SortSpec sortSpec(sortSpecBson);

    value::TagValueOwned arr1 = value::TagValueOwned::fromRaw(
        createArray(value::makeBigString("11111111"), value::makeBigString("11111111")));
    value::TagValueOwned arr2 =
        value::TagValueOwned::fromRaw(createArray(value::makeBigString("11111111"),
                                                  value::makeBigString("11111111"),
                                                  value::makeBigString("11111111")));

    auto [cmpTag, cmpVal] =
        sortSpec.compare(value::TypeTags::NumberInt32, 0, arr1.tag(), arr1.value());
    ASSERT_EQ(cmpTag, value::TypeTags::Nothing);
    ASSERT_EQ(cmpVal, 0);

    std::tie(cmpTag, cmpVal) =
        sortSpec.compare(arr1.tag(), arr1.value(), value::TypeTags::NumberInt32, 0);
    ASSERT_EQ(cmpTag, value::TypeTags::Nothing);
    ASSERT_EQ(cmpVal, 0);

    std::tie(cmpTag, cmpVal) = sortSpec.compare(arr1.tag(), arr1.value(), arr2.tag(), arr2.value());
    ASSERT_EQ(cmpTag, value::TypeTags::Nothing);
    ASSERT_EQ(cmpVal, 0);

    std::tie(cmpTag, cmpVal) = sortSpec.compare(arr2.tag(), arr2.value(), arr1.tag(), arr1.value());
    ASSERT_EQ(cmpTag, value::TypeTags::Nothing);
    ASSERT_EQ(cmpVal, 0);
}

TEST_F(SbeValueTest, TagValueViewFactories) {
    {
        auto v = value::TagValueView::nothing();
        ASSERT_EQ(v.tag, value::TypeTags::Nothing);
        ASSERT_EQ(v.value, 0u);
    }
    {
        auto v = value::TagValueView::null();
        ASSERT_EQ(v.tag, value::TypeTags::Null);
        ASSERT_EQ(v.value, 0u);
    }
    {
        auto vt = value::TagValueView::boolean(true);
        ASSERT_EQ(vt.tag, value::TypeTags::Boolean);
        ASSERT_EQ(vt.value, value::bitcastFrom<bool>(true));

        auto vf = value::TagValueView::boolean(false);
        ASSERT_EQ(vf.tag, value::TypeTags::Boolean);
        ASSERT_EQ(vf.value, value::bitcastFrom<bool>(false));
    }
    {
        auto v = value::TagValueView::numberInt32(42);
        ASSERT_EQ(v.tag, value::TypeTags::NumberInt32);
        ASSERT_EQ(v.value, value::bitcastFrom<int32_t>(42));

        auto neg = value::TagValueView::numberInt32(-1);
        ASSERT_EQ(neg.tag, value::TypeTags::NumberInt32);
        ASSERT_EQ(neg.value, value::bitcastFrom<int32_t>(-1));
    }
    {
        auto v = value::TagValueView::numberInt64(std::numeric_limits<int64_t>::max());
        ASSERT_EQ(v.tag, value::TypeTags::NumberInt64);
        ASSERT_EQ(v.value, value::bitcastFrom<int64_t>(std::numeric_limits<int64_t>::max()));
    }
    {
        auto v = value::TagValueView::numberDouble(3.14);
        ASSERT_EQ(v.tag, value::TypeTags::NumberDouble);
        ASSERT_EQ(v.value, value::bitcastFrom<double>(3.14));
    }
}

TEST(SbeNumericCastTest, TagValueViewOverload) {
    using namespace value;

    TagValueView v32{TypeTags::NumberInt32, bitcastFrom<int32_t>(7)};
    ASSERT_EQ(numericCast<int32_t>(v32), 7);
    ASSERT_EQ(numericCast<int64_t>(v32), int64_t{7});
    ASSERT_EQ(numericCast<double>(v32), 7.0);
    ASSERT_EQ(numericCast<Decimal128>(v32), Decimal128(7));

    TagValueView v64{TypeTags::NumberInt64, bitcastFrom<int64_t>(100LL)};
    ASSERT_EQ(numericCast<int64_t>(v64), 100LL);
    ASSERT_EQ(numericCast<double>(v64), 100.0);

    TagValueView vd{TypeTags::NumberDouble, bitcastFrom<double>(2.5)};
    ASSERT_EQ(numericCast<double>(vd), 2.5);

    TagValueOwned dec = TagValueOwned::fromRaw(makeCopyDecimal(Decimal128("3.14")));
    TagValueView vDec{dec.tag(), dec.value()};
    ASSERT_EQ(numericCast<Decimal128>(vDec), Decimal128("3.14"));
}

TEST(SbeNumericCastTest, NumberDecimalToNonDecimalTypeTasserts) {
    using namespace value;

    TagValueOwned dec = TagValueOwned::fromRaw(makeCopyDecimal(Decimal128("3.14")));
    ASSERT_TASSERT_CODE(numericCast<int32_t>(dec.tag(), dec.value()), 13833603);
    ASSERT_TASSERT_CODE(numericCast<int64_t>(dec.tag(), dec.value()), 13833603);
    ASSERT_TASSERT_CODE(numericCast<double>(TagValueView{dec.tag(), dec.value()}), 13833603);
}

TEST(SbeNumericCastTest, NonNumericTypeTasserts) {
    using namespace value;

    ASSERT_TASSERT_CODE(numericCast<int64_t>(TypeTags::Null, 0), 13833604);
    ASSERT_TASSERT_CODE(numericCast<double>(TypeTags::Boolean, bitcastFrom<bool>(true)), 13833604);
    ASSERT_TASSERT_CODE(numericCast<Decimal128>(TagValueView{TypeTags::Nothing, 0}), 13833604);
}

TEST(SbeWidestNumericalTypeTest, NonNumericTypesTassert) {
    using namespace value;

    ASSERT_EQ(getWidestNumericalType(TypeTags::NumberInt32, TypeTags::Null), TypeTags::NumberInt32);
    ASSERT_TASSERT_CODE(getWidestNumericalType(TypeTags::Null, TypeTags::Null), 13833605);
    ASSERT_TASSERT_CODE(getWidestNumericalType(TypeTags::Nothing, TypeTags::StringSmall), 13833605);
}

TEST(SbeStringViewTest, NonStringTypeTasserts) {
    using namespace value;

    Value val = bitcastFrom<int32_t>(42);
    const Value constVal = val;
    ASSERT_TASSERT_CODE(getRawStringView(TypeTags::NumberInt32, val), 13833600);
    ASSERT_TASSERT_CODE(getRawStringView(TypeTags::NumberInt32, constVal), 13833601);
    ASSERT_TASSERT_CODE(getStringLength(TypeTags::NumberInt32, constVal), 13833602);
    ASSERT_TASSERT_CODE(getStringView(TypeTags::NumberInt32, constVal), 13833601);
    ASSERT_TASSERT_CODE(getStringOrSymbolView(TypeTags::NumberInt32, constVal), 13833601);
}

TEST(SbeBsonConversionTest, ConvertToViewPreservesDbPointerNamespaceWithEmbeddedNul) {
    BSONObjBuilder builder;
    builder.appendDBRef("a", std::string_view("db\0suffix", 9), OID("507f1f77bcf86cd799439011"));
    const auto doc = builder.obj();

    const auto view = sbe::bson::convertToView(doc.firstElement());

    ASSERT_EQ(view.tag, value::TypeTags::bsonDBPointer);
    ASSERT_EQ(value::getBsonDBPointerView(view.value).ns, std::string_view("db\0suffix", 9));
}

TEST(SbeApproximateSizeFiguresTest, ValueWithNothingTrackedHasEqualFigures) {
    const std::string longString(100, 'x');
    auto str = value::TagValueOwned::fromRaw(value::makeNewString(longString));
    ASSERT_EQ(str.tag(), value::TypeTags::StringBig);

    const auto [full, unique] = value::getApproximateSizeFigures(str.tag(), str.value());
    ASSERT_EQ(full, static_cast<size_t>(value::getApproximateSize(str.tag(), str.value())));
    ASSERT_EQ(unique, full);

    const auto [numberFull, numberUnique] = value::getApproximateSizeFigures(
        value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1));
    ASSERT_EQ(numberFull,
              static_cast<size_t>(value::getApproximateSize(value::TypeTags::NumberInt32,
                                                            value::bitcastFrom<int32_t>(1))));
    ASSERT_EQ(numberUnique, numberFull);
}

TEST(SbeApproximateSizeFiguresTest, ContainersAddUpTheFiguresOfTheirElements) {
    const std::string longString(100, 'x');

    auto inner = value::TagValueOwned::array();
    value::getArrayView(inner.value())
        ->push_back(value::TagValueOwned::fromRaw(value::makeNewString(longString)));

    auto obj = value::TagValueOwned::fromRaw(value::makeNewObject());
    auto* object = value::getObjectView(obj.value());
    object->push_back("a", value::TagValueOwned::fromRaw(value::makeNewString(longString)));
    object->push_back("b", value::TagValueOwned::numberInt32(7));
    object->push_back("inner", std::move(inner));

    // 'full' is what getApproximateSize() reports, and with nothing tracked 'unique' is the same.
    const auto [full, unique] = value::getApproximateSizeFigures(obj.tag(), obj.value());
    ASSERT_EQ(full, static_cast<size_t>(value::getApproximateSize(obj.tag(), obj.value())));
    ASSERT_EQ(unique, full);
}

// Array and Object are covered above; this covers the other two container kinds.
TEST(SbeApproximateSizeFiguresTest, InternalHashSetAndMultiMapFiguresMatchApproximateSize) {
    const std::string longString(100, 'x');
    const auto checkFiguresMatch = [](const value::TagValueOwned& v) {
        const auto [full, unique] = value::getApproximateSizeFigures(v.tag(), v.value());
        ASSERT_EQ(full, static_cast<size_t>(value::getApproximateSize(v.tag(), v.value())));
        ASSERT_EQ(unique, full);
    };

    auto hashSet = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
    auto* set = value::getInternalHashSetView(hashSet.value());
    set->push_back(value::TagValueOwned::fromRaw(value::makeNewString(longString)));
    set->push_back(value::TagValueOwned::numberInt32(7));
    checkFiguresMatch(hashSet);

    auto multiMap = value::TagValueOwned::fromRaw(value::makeNewMultiMap());
    value::getMultiMapView(multiMap.value())
        ->insert({value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1)},
                 value::makeNewString(longString));
    checkFiguresMatch(multiMap);
}

}  // namespace mongo::sbe
