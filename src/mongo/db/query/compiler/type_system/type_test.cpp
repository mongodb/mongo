// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/type.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/query/compiler/type_system/type_system_test_util.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"

namespace mongo::pipeline::type_system {

using namespace std::literals::string_view_literals;

namespace {

using TypeSet = detail::TypeSet;
using detail::equalityConstraintType;
using detail::orderingConstraintType;

constexpr std::array kAllTypes{
    BSONType::minKey,        BSONType::eoo,       BSONType::numberDouble, BSONType::string,
    BSONType::object,        BSONType::array,     BSONType::binData,      BSONType::undefined,
    BSONType::oid,           BSONType::boolean,   BSONType::date,         BSONType::null,
    BSONType::regEx,         BSONType::dbRef,     BSONType::code,         BSONType::symbol,
    BSONType::codeWScope,    BSONType::numberInt, BSONType::timestamp,    BSONType::numberLong,
    BSONType::numberDecimal, BSONType::maxKey};

void assertCoversEveryType(const TypeSet& typeSet) {
    for (auto type : kAllTypes) {
        ASSERT_TRUE(typeSet.hasType(type)) << typeName(type);
        ASSERT_TRUE(isAll(typeSet.getExtent(type))) << typeName(type);
    }
}

void assertCoversNoType(const TypeSet& typeSet) {
    for (auto type : kAllTypes) {
        ASSERT_FALSE(typeSet.hasType(type)) << typeName(type);
        ASSERT_TRUE(isAll(typeSet.getExtent(type))) << typeName(type);
    }
}

void assertCoversEveryTypeExcept(const TypeSet& typeSet, BSONType excluded) {
    for (auto type : kAllTypes) {
        if (type == excluded) {
            ASSERT_FALSE(typeSet.hasType(type)) << typeName(type);
            continue;
        }
        ASSERT_TRUE(typeSet.hasType(type)) << typeName(type);
        ASSERT_TRUE(isAll(typeSet.getExtent(type))) << typeName(type);
    }
}

TypeSet unionOfEveryType() {
    auto typeSet = TypeSet::never();
    for (auto type : kAllTypes) {
        typeSet = unionOf(typeSet, TypeSet(type, Extent::kAll));
    }
    return typeSet;
}

TEST(TypeSetTest, EveryTypeHasItsOwnBit) {
    for (auto type : kAllTypes) {
        TypeSet typeSet(type, Extent::kAll);
        for (auto other : kAllTypes) {
            if (other == type) {
                ASSERT_TRUE(typeSet.hasType(other));
                continue;
            }
            ASSERT_FALSE(typeSet.hasType(other));
        }
    }
}

TEST(TypeSetTest, FromBSONTypeCoveredInFull) {
    TypeSet typeSet(BSONType::numberInt, Extent::kAll);
    ASSERT_TRUE(typeSet.hasType(BSONType::numberInt));
    ASSERT_FALSE(typeSet.hasType(BSONType::numberLong));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::numberInt)));
}

TEST(TypeSetTest, FromBSONTypeCoveredAsSubset) {
    TypeSet typeSet(BSONType::string, Extent::kSubset);
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::numberInt)));
}

TEST(TypeSetTest, FromBSONTypeHoldingSingleValueCoveredInFull) {
    for (auto type :
         {BSONType::minKey, BSONType::eoo, BSONType::undefined, BSONType::null, BSONType::maxKey}) {
        TypeSet typeSet(type, Extent::kSubset);
        ASSERT_TRUE(typeSet.hasType(type)) << typeName(type);
        ASSERT_TRUE(isAll(typeSet.getExtent(type))) << typeName(type);
    }
}

TEST(TypeSetTest, SameCanonicalClassCoversOnlyComparableTypes) {
    for (auto type : kAllTypes) {
        const auto comparisonClass = equalityConstraintType(type);
        for (auto candidate : kAllTypes) {
            const bool sameClass = canonicalizeBSONType(type) == canonicalizeBSONType(candidate);
            ASSERT_EQ(comparisonClass.hasType(candidate), sameClass)
                << typeName(type) << " and " << typeName(candidate);
            if (sameClass) {
                ASSERT_EQ(comparisonClass.getExtent(candidate),
                          TypeSet(candidate, Extent::kSubset).getExtent(candidate))
                    << typeName(type) << " and " << typeName(candidate);
            }
        }
    }
}

TEST(TypeSetTest, SameCanonicalClassesWidensEachIncludedType) {
    const auto types = unionOf(TypeSet(BSONType::numberInt, Extent::kSubset),
                               TypeSet(BSONType::string, Extent::kSubset));
    ASSERT_EQ(equalityConstraintType(types),
              unionOf(equalityConstraintType(BSONType::numberInt),
                      equalityConstraintType(BSONType::string)));
}

TEST(TypeSetTest, SameCanonicalClassesLeavesAnyUnconstrained) {
    ASSERT_EQ(equalityConstraintType(TypeSet::any()), TypeSet::any());
}

TEST(TypeSetTest, OrderedComparisonTypesWithNumericAndUnionBounds) {
    const TypeSet beforeNumbers = unionOf(
        unionOf(TypeSet(BSONType::minKey, Extent::kAll), TypeSet(BSONType::eoo, Extent::kAll)),
        unionOf(TypeSet(BSONType::undefined, Extent::kAll), TypeSet(BSONType::null, Extent::kAll)));
    const TypeSet numbers = TypeSet::numbers(Extent::kAll);
    const TypeSet numberSubset = TypeSet::numbers(Extent::kSubset);
    const TypeSet stringSubset = unionOf(TypeSet(BSONType::string, Extent::kSubset),
                                         TypeSet(BSONType::symbol, Extent::kSubset));
    const TypeSet numberOrString = unionOf(numbers, TypeSet(BSONType::string, Extent::kAll));
    const TypeSet afterNumbers = complementOf(unionOf(beforeNumbers, numbers));

    for (bool inclusive : {false, true}) {
        ASSERT_EQ(orderingConstraintType(numbers, true, inclusive),
                  unionOf(beforeNumbers, numberSubset));
        ASSERT_EQ(orderingConstraintType(numberOrString, true, inclusive),
                  unionOf(unionOf(beforeNumbers, numbers), stringSubset));
        ASSERT_EQ(orderingConstraintType(numbers, false, inclusive),
                  unionOf(afterNumbers, numberSubset));
        ASSERT_EQ(orderingConstraintType(numberOrString, false, inclusive),
                  unionOf(afterNumbers, numberSubset));
    }
}

TEST(TypeSetTest, OrderedComparisonTypesWithNullBound) {
    const TypeSet beforeNull = unionOf(
        TypeSet(BSONType::minKey, Extent::kAll),
        unionOf(TypeSet(BSONType::eoo, Extent::kAll), TypeSet(BSONType::undefined, Extent::kAll)));
    const TypeSet null(BSONType::null, Extent::kAll);
    const TypeSet afterNull = complementOf(unionOf(beforeNull, null));

    ASSERT_EQ(orderingConstraintType(null, true, false), beforeNull);
    ASSERT_EQ(orderingConstraintType(null, true, true), unionOf(beforeNull, null));
    ASSERT_EQ(orderingConstraintType(null, false, false), afterNull);
    ASSERT_EQ(orderingConstraintType(null, false, true), unionOf(afterNull, null));
}

TEST(TypeSetTest, OrderedComparisonTypesWithEmptyBound) {
    for (bool less : {false, true}) {
        for (bool inclusive : {false, true}) {
            ASSERT_EQ(orderingConstraintType(TypeSet::never(), less, inclusive), TypeSet::never());
        }
    }
}

TEST(TypeSetTest, OrderedComparisonTypesCoversEachCanonicalClass) {
    for (BSONType bound : kAllTypes) {
        for (bool less : {false, true}) {
            for (bool inclusive : {false, true}) {
                const auto result =
                    orderingConstraintType(TypeSet(bound, Extent::kAll), less, inclusive);
                for (BSONType candidate : kAllTypes) {
                    const auto candidateType = TypeSet(candidate, Extent::kSubset);
                    const int candidateOrder = canonicalizeBSONType(candidate);
                    const int boundOrder = canonicalizeBSONType(bound);
                    const bool beforeBoundary =
                        less ? candidateOrder < boundOrder : candidateOrder > boundOrder;
                    const bool atBoundary = candidateOrder == boundOrder;
                    const bool expected = beforeBoundary ||
                        (atBoundary && (inclusive || !candidateType.isSingletonType()));
                    ASSERT_EQ(result.hasType(candidate), expected)
                        << typeName(bound) << ", " << typeName(candidate) << ", less " << less
                        << ", inclusive " << inclusive;
                    if (expected) {
                        ASSERT_EQ(result.getExtent(candidate),
                                  beforeBoundary ? Extent::kAll
                                                 : candidateType.getExtent(candidate))
                            << typeName(bound) << ", " << typeName(candidate) << ", less " << less
                            << ", inclusive " << inclusive;
                    }
                }
            }
        }
    }
}

TEST(TypeSetTest, OrderedComparisonTypesWithUnionBounds) {
    for (BSONType first : kAllTypes) {
        for (BSONType second : kAllTypes) {
            const TypeSet firstBound(first, Extent::kAll);
            const TypeSet secondBound(second, Extent::kAll);
            for (bool less : {false, true}) {
                for (bool inclusive : {false, true}) {
                    ASSERT_EQ(
                        orderingConstraintType(unionOf(firstBound, secondBound), less, inclusive),
                        unionOf(orderingConstraintType(firstBound, less, inclusive),
                                orderingConstraintType(secondBound, less, inclusive)))
                        << typeName(first) << ", " << typeName(second) << ", less " << less
                        << ", inclusive " << inclusive;
                }
            }
        }
    }
}

TEST(TypeSetTest, SameCanonicalClassRejectsInvalidBSONTypes) {
    for (auto type : {static_cast<BSONType>(-2),
                      static_cast<BSONType>(20),
                      static_cast<BSONType>(126),
                      static_cast<BSONType>(128)}) {
        ASSERT_THROWS_CODE(
            equalityConstraintType(type), AssertionException, ErrorCodes::InvalidBSONType);
    }
}

TEST(TypeSetTest, ExtentIsSubsetIfAnyTypeIsCoveredAsSubset) {
    ASSERT_TRUE(isAll(TypeSet::any().getExtent()));
    ASSERT_TRUE(isAll(TypeSet::never().getExtent()));
    ASSERT_TRUE(isAll(TypeSet(BSONType::null, Extent::kSubset).getExtent()));
    ASSERT_TRUE(isSubset(TypeSet::numbers(Extent::kSubset).getExtent()));
    ASSERT_TRUE(isSubset(unionOf(TypeSet(BSONType::numberInt, Extent::kAll),
                                 TypeSet(BSONType::string, Extent::kSubset))
                             .getExtent()));
}

TEST(TypeSetTest, AnyCoversEveryTypeInFull) {
    assertCoversEveryType(TypeSet::any());
}

TEST(TypeSetTest, AnyEqualsUnionOfEveryType) {
    ASSERT_EQ(unionOfEveryType(), TypeSet::any());
}

TEST(TypeSetTest, NeverCoversNoType) {
    assertCoversNoType(TypeSet::never());
}

TEST(TypeSetTest, HasOnlyTypeIgnoresExtent) {
    ASSERT_TRUE(TypeSet(BSONType::object, Extent::kAll).hasOnlyType(BSONType::object));
    ASSERT_TRUE(TypeSet(BSONType::object, Extent::kSubset).hasOnlyType(BSONType::object));
}

TEST(TypeSetTest, HasOnlyTypeRejectsSetsCoveringOtherTypes) {
    ASSERT_FALSE(TypeSet::any().hasOnlyType(BSONType::object));
    ASSERT_FALSE(TypeSet::never().hasOnlyType(BSONType::object));
    ASSERT_FALSE(TypeSet(BSONType::string, Extent::kAll).hasOnlyType(BSONType::object));
    ASSERT_FALSE(
        unionOf(TypeSet(BSONType::object, Extent::kAll), TypeSet(BSONType::array, Extent::kAll))
            .hasOnlyType(BSONType::object));
}

TEST(TypeSetTest, IsSingletonTypeRequiresExactlyOneSingleton) {
    for (auto type :
         {BSONType::eoo, BSONType::undefined, BSONType::null, BSONType::minKey, BSONType::maxKey}) {
        ASSERT_TRUE(TypeSet(type, Extent::kAll).isSingletonType());
        ASSERT_TRUE(Type(type, Extent::kAll).isSingletonType());
    }
    ASSERT_FALSE(TypeSet::never().isSingletonType());
    ASSERT_FALSE(TypeSet::any().isSingletonType());
    ASSERT_FALSE(TypeSet(BSONType::numberInt, Extent::kSubset).isSingletonType());
    ASSERT_FALSE(
        unionOf(TypeSet(BSONType::null, Extent::kAll), TypeSet(BSONType::numberInt, Extent::kAll))
            .isSingletonType());
    ASSERT_FALSE(
        unionOf(TypeSet(BSONType::null, Extent::kAll), TypeSet(BSONType::minKey, Extent::kAll))
            .isSingletonType());
}

TEST(TypeSetTest, IsNeverHoldsOnlyForEmptySet) {
    ASSERT_TRUE(TypeSet::never().isNever());
    ASSERT_FALSE(TypeSet::any().isNever());
    ASSERT_FALSE(TypeSet(BSONType::object, Extent::kAll).isNever());
}

TEST(TypeSetTest, SetsCoveringTheSameValuesCompareEqual) {
    ASSERT_EQ(TypeSet(BSONType::string, Extent::kAll), TypeSet(BSONType::string, Extent::kAll));
}

TEST(TypeSetTest, FullAndSubsetSameTypeCompareUnequal) {
    ASSERT_NE(TypeSet(BSONType::string, Extent::kAll), TypeSet(BSONType::string, Extent::kSubset));
}

TEST(TypeSetTest, FromValueIsASubset) {
    auto typeSet = TypeSet::fromValue(Value("abc"sv));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_FALSE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, FromMissingValueCoversMissing) {
    auto typeSet = TypeSet::fromValue(Value());
    ASSERT_TRUE(typeSet.hasType(BSONType::eoo));
    ASSERT_FALSE(typeSet.hasType(BSONType::null));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::eoo)));
}

TEST(TypeSetTest, FromValueHoldingSingleValueCoversInFull) {
    for (auto value :
         {Value(), Value(BSONNULL), Value(BSONUndefined), Value(MINKEY), Value(MAXKEY)}) {
        auto typeSet = TypeSet::fromValue(value);
        ASSERT_TRUE(isAll(typeSet.getExtent(value.getType()))) << typeName(value.getType());
    }
}

TEST(TypeSetTest, ComplementOfTypeHoldingSingleValueExcludesIt) {
    auto typeSet = complementOf(TypeSet(BSONType::eoo, Extent::kSubset));
    ASSERT_FALSE(typeSet.hasType(BSONType::eoo));
    ASSERT_TRUE(typeSet.hasType(BSONType::null));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::null)));
}

TEST(TypeSetTest, FromMatcherTypeSetWithNamedTypes) {
    MatcherTypeSet matcherTypeSet;
    matcherTypeSet.bsonTypes = {BSONType::string, BSONType::date};
    auto typeSet = TypeSet::fromMatcherTypeSet(matcherTypeSet);
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(typeSet.hasType(BSONType::date));
    ASSERT_FALSE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, FromMatcherTypeSetWithNumberAlias) {
    MatcherTypeSet matcherTypeSet;
    matcherTypeSet.allNumbers = true;
    auto typeSet = TypeSet::fromMatcherTypeSet(matcherTypeSet);
    ASSERT_TRUE(typeSet.hasType(BSONType::numberDouble));
    ASSERT_TRUE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(typeSet.hasType(BSONType::numberLong));
    ASSERT_TRUE(typeSet.hasType(BSONType::numberDecimal));
    ASSERT_FALSE(typeSet.hasType(BSONType::string));
}

TEST(TypeSetTest, FromEmptyMatcherTypeSetCoversNoType) {
    assertCoversNoType(TypeSet::fromMatcherTypeSet(MatcherTypeSet()));
}

TEST(TypeSetTest, UnionOfDistinctTypesKeepsEachExtent) {
    auto typeSet = unionOf(TypeSet(BSONType::string, Extent::kSubset),
                           TypeSet(BSONType::numberInt, Extent::kAll));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::numberInt)));
}

TEST(TypeSetTest, UnionOfFullAndSubsetSameTypeIsFull) {
    auto typeSet = unionOf(TypeSet(BSONType::string, Extent::kSubset),
                           TypeSet(BSONType::string, Extent::kAll));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, UnionOfSubsetSameTypeStaysSubset) {
    auto typeSet = unionOf(TypeSet(BSONType::string, Extent::kSubset),
                           TypeSet(BSONType::string, Extent::kSubset));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, UnionOfFullSameTypeStaysFull) {
    auto typeSet =
        unionOf(TypeSet(BSONType::string, Extent::kAll), TypeSet(BSONType::string, Extent::kAll));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, UnionWithNeverIsUnchanged) {
    auto typeSet = unionOf(TypeSet(BSONType::string, Extent::kSubset), TypeSet::never());
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_FALSE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, UnionWithAnyIsAny) {
    for (auto typeSet : {TypeSet(BSONType::string, Extent::kAll),
                         TypeSet(BSONType::string, Extent::kSubset),
                         TypeSet::never(),
                         TypeSet::any()}) {
        ASSERT_EQ(TypeSet::any(), unionOf(typeSet, TypeSet::any()));
    }
}

TEST(TypeSetTest, IntersectionOfFullAndSubsetSameTypeIsSubset) {
    auto typeSet = intersectionOf(TypeSet(BSONType::string, Extent::kAll),
                                  TypeSet(BSONType::string, Extent::kSubset));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, IntersectionOfSubsetSameTypeStaysSubset) {
    auto typeSet = intersectionOf(TypeSet(BSONType::string, Extent::kSubset),
                                  TypeSet(BSONType::string, Extent::kSubset));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, IntersectionOfFullSameTypeStaysFull) {
    auto typeSet = intersectionOf(TypeSet(BSONType::string, Extent::kAll),
                                  TypeSet(BSONType::string, Extent::kAll));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, IntersectionOfDistinctTypesCoversNoType) {
    assertCoversNoType(intersectionOf(TypeSet(BSONType::string, Extent::kSubset),
                                      TypeSet(BSONType::numberInt, Extent::kAll)));
}

TEST(TypeSetTest, IntersectionWithAnyIsUnchanged) {
    for (auto typeSet : {TypeSet(BSONType::string, Extent::kAll),
                         TypeSet(BSONType::string, Extent::kSubset),
                         TypeSet::never(),
                         TypeSet::any()}) {
        ASSERT_EQ(typeSet, intersectionOf(typeSet, TypeSet::any()));
    }
}

TEST(TypeSetTest, IntersectionWithNeverCoversNoType) {
    assertCoversNoType(intersectionOf(TypeSet(BSONType::string, Extent::kAll), TypeSet::never()));
}

TEST(TypeSetTest, ComplementOfAnyCoversNoType) {
    assertCoversNoType(complementOf(TypeSet::any()));
}

TEST(TypeSetTest, ComplementOfNeverCoversEveryType) {
    assertCoversEveryType(complementOf(TypeSet::never()));
}

TEST(TypeSetTest, ComplementOfUnionOfEveryTypeEqualsNever) {
    ASSERT_EQ(complementOf(unionOfEveryType()), TypeSet::never());
}

TEST(TypeSetTest, ComplementOfFullTypeExcludesOnlyThatType) {
    assertCoversEveryTypeExcept(complementOf(TypeSet(BSONType::string, Extent::kAll)),
                                BSONType::string);
}

TEST(TypeSetTest, ComplementOfSubsetTypeKeepsItASubset) {
    auto typeSet = complementOf(TypeSet(BSONType::string, Extent::kSubset));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
    ASSERT_TRUE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::numberInt)));
}

TEST(TypeSetTest, ComplementOfPartlySubsetUnionRemovesOnlyTheFullType) {
    auto typeSet = complementOf(unionOf(TypeSet(BSONType::string, Extent::kSubset),
                                        TypeSet(BSONType::numberInt, Extent::kAll)));
    ASSERT_FALSE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
    ASSERT_TRUE(typeSet.hasType(BSONType::eoo));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::eoo)));
}

TEST(TypeSetTest, ComplementOfComplementRestoresSubsetType) {
    auto negated = complementOf(TypeSet(BSONType::string, Extent::kSubset));
    auto typeSet = complementOf(negated);
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_FALSE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(isSubset(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, ComplementOfComplementRestoresFullType) {
    auto negated = complementOf(TypeSet(BSONType::string, Extent::kAll));
    auto typeSet = complementOf(negated);
    ASSERT_TRUE(typeSet.hasType(BSONType::string));
    ASSERT_FALSE(typeSet.hasType(BSONType::numberInt));
    ASSERT_TRUE(isAll(typeSet.getExtent(BSONType::string)));
}

TEST(TypeSetTest, AnyRendersAsAny) {
    ASSERT_EQ(TypeSet::any().toDebugString(), "any");
}

TEST(TypeSetTest, NeverRendersAsNever) {
    ASSERT_EQ(TypeSet::never().toDebugString(), "never");
}

TEST(TypeSetTest, ComplementOfAnyRendersAsNever) {
    ASSERT_EQ(complementOf(TypeSet::any()).toDebugString(), "never");
}

TEST(TypeSetTest, FullTypeRendersItsName) {
    ASSERT_EQ(TypeSet(BSONType::string, Extent::kAll).toDebugString(), "string");
}

TEST(TypeSetTest, SubsetTypeIsSuffixed) {
    ASSERT_EQ(TypeSet(BSONType::string, Extent::kSubset).toDebugString(), "string(S)");
}

TEST(TypeSetTest, MissingTypeRendersAsMissing) {
    ASSERT_EQ(TypeSet(BSONType::eoo, Extent::kAll).toDebugString(), "missing");
}

TEST(TypeSetTest, UnionRendersInSortOrder) {
    auto typeSet = unionOf(
        TypeSet(BSONType::object, Extent::kAll),
        unionOf(TypeSet(BSONType::string, Extent::kAll), TypeSet(BSONType::null, Extent::kAll)));
    ASSERT_EQ(typeSet.toDebugString(), "null|string|object");
}

TEST(TypeSetTest, EveryNumericTypeCollapsesToNumber) {
    MatcherTypeSet matcherTypeSet;
    matcherTypeSet.allNumbers = true;
    ASSERT_EQ(TypeSet::fromMatcherTypeSet(matcherTypeSet).toDebugString(), "number");
}

TEST(TypeSetTest, SomeNumericTypesRenderIndividually) {
    auto typeSet = unionOf(TypeSet(BSONType::numberInt, Extent::kAll),
                           TypeSet(BSONType::numberLong, Extent::kAll));
    ASSERT_EQ(typeSet.toDebugString(), "int|long");
}

TEST(TypeSetTest, NumericTypesDisagreeingOnExtentRenderIndividually) {
    auto typeSet = unionOf(TypeSet(BSONType::numberDouble, Extent::kSubset),
                           unionOf(TypeSet(BSONType::numberInt, Extent::kAll),
                                   unionOf(TypeSet(BSONType::numberLong, Extent::kAll),
                                           TypeSet(BSONType::numberDecimal, Extent::kAll))));
    ASSERT_EQ(typeSet.toDebugString(), "double(S)|int|long|decimal");
}

TEST(TypeSetTest, SubsetNumericTypeAmongFullOnesRendersIndividually) {
    auto typeSet = unionOf(TypeSet(BSONType::numberInt, Extent::kSubset),
                           unionOf(TypeSet(BSONType::numberDouble, Extent::kAll),
                                   unionOf(TypeSet(BSONType::numberLong, Extent::kAll),
                                           TypeSet(BSONType::numberDecimal, Extent::kAll))));
    ASSERT_EQ(typeSet.toDebugString(), "double|int(S)|long|decimal");
}

TEST(TypeSetTest, EveryNumericTypeAsSubsetCollapsesToSubsetNumber) {
    auto typeSet = unionOf(TypeSet(BSONType::numberDouble, Extent::kSubset),
                           unionOf(TypeSet(BSONType::numberInt, Extent::kSubset),
                                   unionOf(TypeSet(BSONType::numberLong, Extent::kSubset),
                                           TypeSet(BSONType::numberDecimal, Extent::kSubset))));
    ASSERT_EQ(typeSet.toDebugString(), "number(S)");
}

TEST(TypeSetTest, ComplementOfOneTypeRendersAsNegation) {
    auto typeSet = complementOf(TypeSet(BSONType::array, Extent::kAll));
    ASSERT_EQ(typeSet.toDebugString(), "~array");
}

TEST(TypeSetTest, ComplementOfUnionIsParenthesised) {
    auto typeSet = complementOf(
        unionOf(TypeSet(BSONType::null, Extent::kAll), TypeSet(BSONType::array, Extent::kAll)));
    ASSERT_EQ(typeSet.toDebugString(), "~(null|array)");
}

TEST(TypeSetTest, ComplementOfSubsetTypeKeepsSuffix) {
    auto typeSet = complementOf(TypeSet(BSONType::string, Extent::kSubset));
    ASSERT_EQ(typeSet.toDebugString(), "~string(S)");
}

TEST(TypeSetTest, TypesSortingAtOrBelowNumbersRenderAsUnion) {
    MatcherTypeSet matcherTypeSet;
    matcherTypeSet.allNumbers = true;
    auto typeSet = unionOf(TypeSet::fromMatcherTypeSet(matcherTypeSet),
                           unionOf(TypeSet(BSONType::minKey, Extent::kAll),
                                   unionOf(TypeSet(BSONType::eoo, Extent::kAll),
                                           unionOf(TypeSet(BSONType::undefined, Extent::kAll),
                                                   TypeSet(BSONType::null, Extent::kAll)))));
    ASSERT_EQ(typeSet.toDebugString(), "minKey|missing|undefined|null|number");
}

TEST(TypeTest, RendersItsTypeSet) {
    ASSERT_EQ(Type(BSONType::string, Extent::kAll).toDebugString(), "string");
}

TEST(TypeTest, ComplementRendersAsNegation) {
    auto type = complementOf(Type(BSONType::array, Extent::kAll));
    ASSERT_EQ(type.toDebugString(), "~array");
}

Type object(Extent extent) {
    return Type(BSONType::object, extent);
}

/// Identifies the field storage of the shape without holding a reference to it.
const void* getFieldStorage(const Type& type) {
    return type.getShape_forTest().fields.getStorage_forTest();
}

/// Returns true if the shape leaves every object covered, so it carries no information.
bool describesEveryObject(const Type& type) {
    const auto& shape = type.getShape_forTest();
    return type.hasType(BSONType::object) && shape.fields.empty() && isOpen(shape.open);
}

Type allNumbers() {
    return Type::anyNumber();
}

TEST(TypeTest, OpenObjectWithoutFieldsDescribesOnlySomeObjects) {
    auto type = Type::object({}, Open::kYes);
    // The object() factory always covers a subset, even if fields are empty.
    ASSERT_TRUE(isSubset(type.getExtent(BSONType::object)));
    ASSERT_TRUE(describesEveryObject(type));
    ASSERT_TRUE(isOpen(type.getShape_forTest().open));
}

TEST(TypeTest, ClosedObjectWithoutFieldsDescribesOnlySomeObjects) {
    auto type = Type::object({}, Open::kNo);
    ASSERT_TRUE(isSubset(type.getExtent(BSONType::object)));
    ASSERT_FALSE(describesEveryObject(type));
    ASSERT_FALSE(isOpen(type.getShape_forTest().open));
}

TEST(TypeTest, ObjectWithKnownFieldsIsASubset) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_TRUE(isSubset(type.getExtent(BSONType::object)));
}

TEST(TypeTest, ExtentIsSubsetIfAnyTypeIsCoveredAsSubset) {
    ASSERT_TRUE(isAll(unionOf(Type::anyObject(), Type::anyArray()).getExtent()));
    ASSERT_TRUE(isSubset(unionOf(Type::anyObject(), Type::someArray()).getExtent()));
    ASSERT_TRUE(isSubset(
        unionOf(openObject({{"x", allValues(BSONType::string)}}), Type::anyArray()).getExtent()));
}

TEST(TypeTest, ShapeIsDroppedWhenTheObjectTypeIsNotCovered) {
    auto type = intersectionOf(openObject({{"x", allValues(BSONType::string)}}),
                               allValues(BSONType::string));
    ASSERT_FALSE(type.hasType(BSONType::object));
}

TEST(TypeTest, OpenObjectDoesNotStoreAFieldOfTypeAny) {
    auto type = openObject({{"x", Type::any()}});
    ASSERT_TRUE(describesEveryObject(type));
}

TEST(TypeTest, ClosedObjectDoesNotStoreAMissingField) {
    auto type = closedObject({{"x", Type::missing()}});
    ASSERT_FALSE(describesEveryObject(type));
    ASSERT_TRUE(type.getShape_forTest().fields.empty());
}

TEST(TypeTest, ClosedObjectStoresAFieldOfTypeAny) {
    auto type = closedObject({{"x", Type::any()}});
    ASSERT_EQ(type.getShape_forTest().fields.size(), 1u);
}

TEST(TypeTest, OpenObjectStoresAMissingField) {
    auto type = openObject({{"x", Type::missing()}});
    ASSERT_EQ(type.getShape_forTest().fields.size(), 1u);
}

TEST(TypeTest, FieldCoveringNoValueRemovesTheObjectType) {
    auto type = openObject({{"x", Type::never()}});
    ASSERT_FALSE(type.hasType(BSONType::object));
    ASSERT_EQ(type, Type::never());
}

TEST(TypeTest, FieldCoveringNoValueLeavesTheOtherTypesCovered) {
    auto type = unionOf(openObject({{"x", Type::never()}}), allValues(BSONType::string));
    ASSERT_EQ(type, allValues(BSONType::string));
}

TEST(TypeTest, NestedFieldCoveringNoValueRemovesTheOuterObjectType) {
    auto type = openObject({{"a", openObject({{"x", Type::never()}})}});
    ASSERT_EQ(type, Type::never());
}

TEST(TypeTest, ClosedObjectWithAllFieldsMissingNamesNoField) {
    auto type = closedObject({{"x", Type::missing()}, {"y", Type::missing()}});
    ASSERT_EQ(type, closedObject({}));
}

TEST(TypeTest, GetFieldReturnsTheTypeOfANamedField) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(type.getField("x"), allValues(BSONType::string));
}

TEST(TypeTest, GetFieldOnOpenObjectReturnsAnyForAnUnnamedField) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(type.getField("y"), Type::any());
}

TEST(TypeTest, GetFieldOnClosedObjectReturnsMissingForAnUnnamedField) {
    auto type = closedObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(type.getField("y"), Type::missing());
}

TEST(TypeTest, GetFieldOnBareObjectTypeReturnsAny) {
    ASSERT_EQ(object(Extent::kAll).getField("x"), Type::any());
}

TEST(TypeTest, GetFieldRequiresObjectType) {
    ASSERT_TASSERT_CODE(allValues(BSONType::string).getField("x"), 13459103);
}

TEST(TypeTest, CanPathBeArrayHandlesNonObjectTypes) {
    ASSERT_FALSE(canPathBeArray(allValues(BSONType::string), FieldRef("x")));
    ASSERT_FALSE(canPathBeArray(closedObject({}), FieldRef("x.y")));
    ASSERT_TRUE(canPathBeArray(allValues(BSONType::array), FieldRef("x")));

    auto mixed =
        unionOf(openObject({{"y", allValues(BSONType::array)}}), allValues(BSONType::string));
    ASSERT_TRUE(canPathBeArray(openObject({{"x", mixed}}), FieldRef("x.y")));
}

TEST(TypeTest, CanPathBeArrayStopsAtScalarField) {
    ASSERT_FALSE(canPathBeArray(openObject({{"x", allValues(BSONType::string)}}), FieldRef("x.y")));
}

TEST(TypeTest, CanPathBeArrayStopsAtNever) {
    ASSERT_FALSE(canPathBeArray(Type::never(), FieldRef("x.y")));
}

TEST(TypeTest, GetPathTypeTraversesNestedFieldsConservatively) {
    const auto inner = Type::object({{"b", Type(BSONType::string, Extent::kAll)}}, Open::kYes);
    const auto objectOrNumber =
        unionOf(Type::object({{"x", Type(BSONType::string, Extent::kAll)}}, Open::kNo),
                Type(BSONType::numberInt, Extent::kAll));
    const auto root = Type::object({{"a", inner},
                                    {"array", Type(BSONType::array, Extent::kAll)},
                                    {"scalar", Type(BSONType::string, Extent::kAll)},
                                    {"mixed", objectOrNumber}},
                                   Open::kYes);

    ASSERT_EQ(getPathType(root, FieldRef("a.b")), Type(BSONType::string, Extent::kAll));
    ASSERT_EQ(getPathType(root, FieldRef("unknown")), Type::any());
    ASSERT_EQ(getPathType(root, FieldRef("array.x")), Type::any());
    ASSERT_EQ(getPathType(root, FieldRef("scalar.x")), Type::missing());
    ASSERT_EQ(getPathType(root, FieldRef("mixed.x")).toDebugString(), "missing|string");
}

TEST(TypeTest, GetPathTypeOfNeverIsNever) {
    ASSERT_EQ(getPathType(Type::never(), FieldRef("a.b")).toDebugString(), "never");
}

TEST(TypeTest, GetPathTypeUnderMixedArrayPrefixIsAny) {
    const auto root = Type::object(
        {{"a", unionOf(Type::object({{"b", Type::null()}}, Open::kNo), Type::anyArray())}},
        Open::kYes);
    ASSERT_EQ(getPathType(root, FieldRef("a.b")), Type::any());
}

TEST(TypeTest, GetPathTypeUnionsMissingOfEachScalarPrefix) {
    const auto inner = unionOf(Type::object({{"c", Type::null()}}, Open::kNo), Type::anyScalar());
    const auto a =
        unionOf(Type::object({{"b", inner}}, Open::kNo), Type(BSONType::string, Extent::kAll));
    const auto root = Type::object({{"a", a}}, Open::kYes);
    ASSERT_EQ(getPathType(root, FieldRef("a.b.c")).toDebugString(), "missing|null");
}

TEST(TypeTest, SetFieldNarrowsTheNamedField) {
    auto type = object(Extent::kAll);
    type.setField("x", allValues(BSONType::string));
    ASSERT_EQ(type.getField("x"), allValues(BSONType::string));
    ASSERT_EQ(type.getField("y"), Type::any());
}

TEST(TypeTest, SetFieldToAnyOnOpenObjectDropsTheField) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    type.setField("x", Type::any());
    ASSERT_TRUE(describesEveryObject(type));
}

TEST(TypeTest, SetFieldToMissingOnClosedObjectDropsTheField) {
    auto type = closedObject({{"x", allValues(BSONType::string)}});
    type.setField("x", Type::missing());
    ASSERT_EQ(type, closedObject({}));
}

TEST(TypeTest, SetFieldToNeverRemovesTheObjectType) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    type.setField("y", Type::never());
    ASSERT_FALSE(type.hasType(BSONType::object));
    ASSERT_EQ(type, Type::never());
}

TEST(TypeTest, SetFieldOnUnsharedShapeReusesIt) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    const void* shape = getFieldStorage(type);
    type.setField("y", allValues(BSONType::numberInt));
    ASSERT_EQ(getFieldStorage(type), shape);
    ASSERT_EQ(type.getField("y"), allValues(BSONType::numberInt));
}

TEST(TypeTest, SetFieldOnSharedShapeClonesIt) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    auto shared = type;
    type.setField("x", allValues(BSONType::numberInt));
    ASSERT_NE(getFieldStorage(type), getFieldStorage(shared));
    ASSERT_EQ(shared.getField("x"), allValues(BSONType::string));
}

TEST(TypeTest, SetFieldToSameTypeKeepsShape) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    const void* shape = getFieldStorage(type);
    type.setField("x", allValues(BSONType::string));
    ASSERT_EQ(getFieldStorage(type), shape);
}

TEST(TypeTest, SetFieldOnCopyLeavesTheOriginalUnchanged) {
    auto original = openObject({{"x", allValues(BSONType::string)}});
    auto narrowed = original;
    narrowed.setField("x", allValues(BSONType::numberInt));
    ASSERT_EQ(original.getField("x"), allValues(BSONType::string));
    ASSERT_EQ(narrowed.getField("x"), allValues(BSONType::numberInt));
}

TEST(TypeTest, SetFieldOnCopyLeavesTheNestedFieldsOfTheOriginal) {
    auto original = openObject({{"a", openObject({{"b", allValues(BSONType::string)}})}});
    auto narrowed = original;
    narrowed.setField("a", openObject({{"b", allValues(BSONType::numberInt)}}));
    ASSERT_EQ(original.getField("a").getField("b"), allValues(BSONType::string));
    ASSERT_EQ(narrowed.getField("a").getField("b"), allValues(BSONType::numberInt));
}

TEST(TypeTest, SetFieldOnCopyKeepsTheShapeOfAnUntouchedNestedField) {
    auto original = openObject({{"a", openObject({{"b", allValues(BSONType::string)}})},
                                {"x", allValues(BSONType::string)}});
    const void* nested = getFieldStorage(original.getField("a"));
    auto narrowed = original;
    narrowed.setField("x", allValues(BSONType::numberInt));
    ASSERT_NE(getFieldStorage(narrowed), getFieldStorage(original));
    ASSERT_EQ(getFieldStorage(narrowed.getField("a")), nested);
}

TEST(TypeTest, SuccessiveSetFieldCallsCopyTheSharedShapeOnce) {
    auto original = openObject({{"x", allValues(BSONType::string)}});
    auto narrowed = original;
    narrowed.setField("a", allValues(BSONType::numberInt));
    const void* copied = getFieldStorage(narrowed);
    ASSERT_NE(copied, getFieldStorage(original));
    narrowed.setField("b", allValues(BSONType::numberInt));
    ASSERT_EQ(getFieldStorage(narrowed), copied);
    narrowed.setField("c", allValues(BSONType::numberInt));
    ASSERT_EQ(getFieldStorage(narrowed), copied);
}

TEST(TypeTest, SetFieldRequiresObjectType) {
    auto type = allValues(BSONType::string);
    ASSERT_TASSERT_CODE(type.setField("x", allValues(BSONType::numberInt)), 13459104);
}

TEST(TypeTest, UnionOfOpenObjectsIsOpen) {
    auto type = unionOf(openObject({{"x", allValues(BSONType::string)}}),
                        openObject({{"x", allValues(BSONType::numberInt)}}));
    ASSERT_TRUE(isOpen(type.getShape_forTest().open));
}

TEST(TypeTest, UnionOfClosedObjectsStaysClosed) {
    auto type = unionOf(closedObject({{"x", allValues(BSONType::string)}}),
                        closedObject({{"x", allValues(BSONType::numberInt)}}));
    ASSERT_FALSE(isOpen(type.getShape_forTest().open));
}

TEST(TypeTest, UnionOfClosedAndOpenObjectsIsOpen) {
    auto type = unionOf(closedObject({{"x", allValues(BSONType::string)}}),
                        openObject({{"y", allValues(BSONType::numberInt)}}));
    ASSERT_TRUE(isOpen(type.getShape_forTest().open));
}

TEST(TypeTest, UnionOfObjectsUnionsTheTypeOfEachField) {
    auto type = unionOf(openObject({{"x", allValues(BSONType::string)}}),
                        openObject({{"x", allValues(BSONType::numberInt)}}));
    ASSERT_EQ(type.getField("x"),
              unionOf(allValues(BSONType::string), allValues(BSONType::numberInt)));
}

TEST(TypeTest, UnionAllowsAFieldNamedByOneObjectToBeMissing) {
    auto type = unionOf(closedObject({{"x", allValues(BSONType::string)}}),
                        closedObject({{"y", allValues(BSONType::numberInt)}}));
    ASSERT_EQ(type.getField("x"), unionOf(allValues(BSONType::string), Type::missing()));
    ASSERT_EQ(type.getField("y"), unionOf(allValues(BSONType::numberInt), Type::missing()));
}

TEST(TypeTest, UnionWithBareFullObjectTypeDropsTheShape) {
    auto type = unionOf(openObject({{"x", allValues(BSONType::string)}}), object(Extent::kAll));
    ASSERT_TRUE(describesEveryObject(type));
    ASSERT_TRUE(isAll(type.getExtent(BSONType::object)));
}

TEST(TypeTest, UnionWithBareSubsetObjectTypeDropsTheShape) {
    auto type = unionOf(openObject({{"x", allValues(BSONType::string)}}), object(Extent::kSubset));
    ASSERT_TRUE(describesEveryObject(type));
}

TEST(TypeTest, UnionKeepsTheShapeOfWhicheverSideCoversObjects) {
    auto object = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(unionOf(allValues(BSONType::array), object),
              unionOf(object, allValues(BSONType::array)));
    ASSERT_EQ(unionOf(allValues(BSONType::array), object).getField("x"),
              allValues(BSONType::string));
}

TEST(TypeTest, UnionOfClosedObjectsWithoutFieldsNamesNoField) {
    auto type = unionOf(closedObject({}), closedObject({}));
    ASSERT_EQ(type, closedObject({}));
    ASSERT_TRUE(type.getShape_forTest().fields.empty());
}

TEST(TypeTest, IntersectionOfClosedObjectsWithoutFieldsNamesNoField) {
    auto type = intersectionOf(closedObject({}), closedObject({}));
    ASSERT_EQ(type, closedObject({}));
    ASSERT_TRUE(type.getShape_forTest().fields.empty());
}

TEST(TypeTest, UnionWithATypeNotCoveringObjectsKeepsTheShape) {
    auto object = openObject({{"x", allValues(BSONType::string)}});
    auto type = unionOf(object, allValues(BSONType::array));
    ASSERT_EQ(type.getField("x"), allValues(BSONType::string));
    ASSERT_TRUE(type.hasType(BSONType::array));
}

TEST(TypeTest, UnionOfNestedObjectsRecurses) {
    auto type = unionOf(openObject({{"a", openObject({{"b", allValues(BSONType::string)}})}}),
                        openObject({{"a", openObject({{"b", allValues(BSONType::numberInt)}})}}));
    ASSERT_EQ(type.getField("a").getField("b"),
              unionOf(allValues(BSONType::string), allValues(BSONType::numberInt)));
}

TEST(TypeTest, IntersectionOfOpenObjectsIsOpen) {
    auto type = intersectionOf(openObject({{"x", allValues(BSONType::string)}}),
                               openObject({{"y", allValues(BSONType::numberInt)}}));
    ASSERT_TRUE(isOpen(type.getShape_forTest().open));
    ASSERT_EQ(type.getField("x"), allValues(BSONType::string));
    ASSERT_EQ(type.getField("y"), allValues(BSONType::numberInt));
}

TEST(TypeTest, IntersectionOfOpenAndClosedObjectsIsClosed) {
    auto type =
        intersectionOf(openObject({{"x", unionOf(allValues(BSONType::string), Type::missing())}}),
                       closedObject({{"x", allValues(BSONType::string)}}));
    ASSERT_FALSE(isOpen(type.getShape_forTest().open));
    ASSERT_EQ(type.getField("x"), allValues(BSONType::string));
}

TEST(TypeTest, IntersectionOfObjectsIntersectsTheTypeOfEachField) {
    auto type = intersectionOf(
        openObject({{"x", unionOf(allValues(BSONType::string), allValues(BSONType::numberInt))}}),
        openObject({{"x", allValues(BSONType::string)}}));
    ASSERT_EQ(type.getField("x"), allValues(BSONType::string));
}

TEST(TypeTest, IntersectionWithAClosedObjectRemovingARequiredFieldRemovesTheObjectType) {
    auto type = intersectionOf(openObject({{"x", allValues(BSONType::string)}}),
                               closedObject({{"y", allValues(BSONType::numberInt)}}));
    ASSERT_FALSE(type.hasType(BSONType::object));
}

TEST(TypeTest, IntersectionOfClosedObjectsNamingDifferentFieldsRemovesTheObjectType) {
    auto type = intersectionOf(closedObject({{"x", allValues(BSONType::string)}}),
                               closedObject({{"y", allValues(BSONType::numberInt)}}));
    ASSERT_EQ(type, Type::never());
}

TEST(TypeTest, IntersectionWithBareObjectTypeKeepsTheShape) {
    auto type = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(intersectionOf(type, object(Extent::kAll)), type);
}

TEST(TypeTest, IntersectionRemovingTheObjectTypeIsNotTheIntersectionOfTheTypeSets) {
    auto lhs = openObject({{"x", allValues(BSONType::string)}});
    auto rhs = closedObject({{"y", allValues(BSONType::numberInt)}});
    ASSERT_TRUE(intersectionOf(lhs.getTypeSet_forTest(), rhs.getTypeSet_forTest())
                    .hasType(BSONType::object));
    ASSERT_FALSE(intersectionOf(lhs, rhs).hasType(BSONType::object));
}

TEST(TypeTest, IntersectionOfNestedObjectsRecurses) {
    auto type = intersectionOf(
        openObject(
            {{"a",
              openObject(
                  {{"b", unionOf(allValues(BSONType::string), allValues(BSONType::numberInt))}})}}),
        openObject({{"a", openObject({{"b", allValues(BSONType::string)}})}}));
    ASSERT_EQ(type.getField("a").getField("b"), allValues(BSONType::string));
}

TEST(TypeTest, ComplementDropsTheShape) {
    auto type = complementOf(openObject({{"x", allValues(BSONType::string)}}));
    ASSERT_TRUE(describesEveryObject(type));
}

TEST(TypeTest, ComplementLeavesObjectsPossible) {
    auto type = complementOf(openObject({{"x", allValues(BSONType::string)}}));
    ASSERT_TRUE(type.hasType(BSONType::object));
    ASSERT_TRUE(isSubset(type.getExtent(BSONType::object)));
}

TEST(TypeTest, ComplementOfComplementDoesNotRestoreTheShape) {
    auto object = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_NE(complementOf(complementOf(object)), object);
}

TEST(TypeTest, ObjectsDescribingTheSameValuesCompareEqual) {
    ASSERT_EQ(openObject({{"x", allValues(BSONType::string)}}),
              openObject({{"x", allValues(BSONType::string)}}));
}

TEST(TypeTest, ObjectsDisagreeingOnUnnamedFieldsCompareUnequal) {
    ASSERT_NE(openObject({{"x", allValues(BSONType::string)}}),
              closedObject({{"x", allValues(BSONType::string)}}));
}

TEST(TypeTest, NestedObjectsCompareByTheirFields) {
    ASSERT_EQ(openObject({{"a", openObject({{"b", allValues(BSONType::string)}})}}),
              openObject({{"a", openObject({{"b", allValues(BSONType::string)}})}}));
    ASSERT_NE(openObject({{"a", openObject({{"b", allValues(BSONType::string)}})}}),
              openObject({{"a", openObject({{"b", allValues(BSONType::numberInt)}})}}));
}

TEST(TypeTest, ClosedObjectRendersItsFields) {
    ASSERT_EQ(closedObject({{"x", allValues(BSONType::string)}}).toDebugString(), "{x: string}");
}

TEST(TypeTest, OpenObjectRendersAnEllipsis) {
    ASSERT_EQ(openObject({{"x", allValues(BSONType::string)}}).toDebugString(), "{x: string, ...}");
}

TEST(TypeTest, ClosedObjectWithoutFieldsRendersAsEmptyBraces) {
    ASSERT_EQ(closedObject({}).toDebugString(), "{}");
}

TEST(TypeTest, ObjectFieldsRenderInNameOrder) {
    ASSERT_EQ(
        closedObject({{"b", allValues(BSONType::string)}, {"a", allValues(BSONType::numberInt)}})
            .toDebugString(),
        "{a: int, b: string}");
}

TEST(TypeTest, NestedObjectRendersRecursively) {
    ASSERT_EQ(
        openObject({{"a", closedObject({{"b", allValues(BSONType::numberInt)}})}}).toDebugString(),
        "{a: {b: int}, ...}");
}

TEST(TypeTest, ObjectFieldsAreEscaped) {
    ASSERT_EQ(openObject({{"a ", Type::missing()}, {":\"", Type::missing()}}).toDebugString(),
              "{\":\\\"\": missing, \"a \": missing, ...}");
}

TEST(TypeTest, ObjectRendersInSortOrderWithinAUnion) {
    auto type =
        unionOf(closedObject({{"x", allValues(BSONType::string)}}), allValues(BSONType::array));
    ASSERT_EQ(type.toDebugString(), "{x: string}|array");
}

TEST(TypeTest, ObjectWithKnownFieldsAloneRendersItsFields) {
    auto type = intersectionOf(openObject({{"x", allValues(BSONType::string)}}),
                               complementOf(allValues(BSONType::array)));
    ASSERT_EQ(type.toDebugString(), "{x: string, ...}");
}

TEST(TypeTest, ObjectWithKnownFieldsAmongEveryOtherTypeRendersAsNegation) {
    auto type = unionOf(complementOf(object(Extent::kAll)), openObject({{"y", Type::missing()}}));
    // The syntax means "not an object or (if an object) an object of this shape".
    // This is shorter than the positive case, which is to construct a union of all BSON types,
    // with the shape in place of 'object'.
    ASSERT_EQ(type.toDebugString(), "~object|{y: missing, ...}");
}

TEST(TypeTest, NegationBesideObjectWithKnownFieldsKeepsSubsetSuffix) {
    auto nonObjects =
        complementOf(unionOf(object(Extent::kAll), Type(BSONType::array, Extent::kSubset)));
    auto type = unionOf(nonObjects, openObject({{"y", Type::missing()}}));
    // The syntax extends to multiple excluded types, same as normal union.
    ASSERT_EQ(type.toDebugString(), "~(object|array(S))|{y: missing, ...}");
}

TEST(TypeTest, NegationBesideObjectWithKnownFieldsRendersInSortOrder) {
    auto nonObjects = complementOf(unionOf(object(Extent::kAll), allValues(BSONType::null)));
    auto type = unionOf(nonObjects, openObject({{"y", Type::missing()}}));
    ASSERT_EQ(type.toDebugString(), "~(null|object)|{y: missing, ...}");
}

TEST(TypeTest, NestedNegationBesideObjectWithKnownFieldsRendersInsideField) {
    auto field = unionOf(complementOf(object(Extent::kAll)), openObject({{"y", Type::missing()}}));
    ASSERT_EQ(openObject({{"a", field}}).toDebugString(), "{a: ~object|{y: missing, ...}, ...}");
}

TEST(TypeTest, UnionOfTypesWithoutKnownFieldsHasNoShape) {
    auto type = unionOf(object(Extent::kAll), Type::any());
    ASSERT_TRUE(describesEveryObject(type));
    ASSERT_EQ(type, Type::any());
}

TEST(TypeTest, IntersectionOfTypesWithoutKnownFieldsHasNoShape) {
    auto type = intersectionOf(object(Extent::kAll), Type::any());
    ASSERT_TRUE(describesEveryObject(type));
    ASSERT_EQ(type, object(Extent::kAll));
}

TEST(TypeTest, UnionOfAnObjectWithItselfIsThatObject) {
    auto object = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(unionOf(object, object), object);
}

TEST(TypeTest, IntersectionOfAnObjectWithItselfIsThatObject) {
    auto object = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(intersectionOf(object, object), object);
}

TEST(TypeTest, UnionOfObjectWithItselfKeepsShape) {
    auto object = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(getFieldStorage(unionOf(object, object)), getFieldStorage(object));
}

TEST(TypeTest, IntersectionOfObjectWithItselfKeepsShape) {
    auto object = openObject({{"x", allValues(BSONType::string)}});
    ASSERT_EQ(getFieldStorage(intersectionOf(object, object)), getFieldStorage(object));
}

TEST(TypeTest, UnionOfObjectsIsCommutative) {
    auto lhs = closedObject({{"x", allValues(BSONType::string)}});
    auto rhs = openObject({{"y", allValues(BSONType::numberInt)}});
    ASSERT_EQ(unionOf(lhs, rhs), unionOf(rhs, lhs));
}

TEST(TypeTest, IntersectionOfObjectsIsCommutative) {
    auto lhs = openObject({{"x", allValues(BSONType::string)}});
    auto rhs = openObject({{"y", allValues(BSONType::numberInt)}});
    ASSERT_EQ(intersectionOf(lhs, rhs), intersectionOf(rhs, lhs));
}

TEST(TypeTest, IntersectionWithAnUnsharedShapeReusesIt) {
    auto lhs = openObject({{"x", allNumbers()}, {"y", allValues(BSONType::string)}});
    const void* shape = getFieldStorage(lhs);
    auto result =
        intersectionOf(std::move(lhs), openObject({{"x", allValues(BSONType::numberInt)}}));
    ASSERT_EQ(getFieldStorage(result), shape);
    ASSERT_EQ(result.getField("x"), allValues(BSONType::numberInt));
    ASSERT_EQ(result.getField("y"), allValues(BSONType::string));
}

TEST(TypeTest, IntersectionReusesWhicheverSideIsUnshared) {
    auto lhs = openObject({{"x", allNumbers()}, {"y", allValues(BSONType::string)}});
    auto shared = lhs;
    auto rhs = openObject({{"x", allValues(BSONType::numberInt)}});
    const void* rhsShape = getFieldStorage(rhs);
    auto result = intersectionOf(std::move(lhs), std::move(rhs));
    ASSERT_EQ(getFieldStorage(result), rhsShape);
    ASSERT_EQ(result.getField("x"), allValues(BSONType::numberInt));
    ASSERT_EQ(result.getField("y"), allValues(BSONType::string));
}

TEST(TypeTest, IntersectionWithASharedShapeLeavesTheOtherOwnerUnchanged) {
    auto lhs = openObject({{"x", allNumbers()}, {"y", allValues(BSONType::string)}});
    auto shared = lhs;
    const void* shape = getFieldStorage(lhs);
    auto result =
        intersectionOf(std::move(lhs), openObject({{"x", allValues(BSONType::numberInt)}}));
    ASSERT_NE(getFieldStorage(result), shape);
    ASSERT_EQ(getFieldStorage(shared), shape);
    ASSERT_EQ(shared.getField("x"), allNumbers());
}

TEST(TypeTest, UnionWithAnUnsharedShapeReusesIt) {
    auto lhs = openObject({{"x", allValues(BSONType::numberInt)}, {"y", allNumbers()}});
    const void* shape = getFieldStorage(lhs);
    auto result = unionOf(std::move(lhs), openObject({{"y", allValues(BSONType::string)}}));
    ASSERT_EQ(getFieldStorage(result), shape);
    ASSERT_EQ(result.getField("x"), Type::any());
    ASSERT_EQ(result.getField("y"), unionOf(allNumbers(), allValues(BSONType::string)));
}

TEST(TypeTest, IntersectionAgreesWhetherOrNotTheShapeIsShared) {
    auto rhs =
        openObject({{"x", allValues(BSONType::numberInt)}, {"z", allValues(BSONType::date)}});
    auto unshared = openObject({{"x", allNumbers()}, {"y", allValues(BSONType::string)}});
    auto shared = openObject({{"x", allNumbers()}, {"y", allValues(BSONType::string)}});
    auto otherOwner = shared;
    ASSERT_EQ(intersectionOf(std::move(unshared), rhs), intersectionOf(std::move(shared), rhs));
}

TEST(TypeTest, UnionAgreesWhetherOrNotTheShapeIsShared) {
    auto rhs =
        openObject({{"x", allValues(BSONType::numberInt)}, {"z", allValues(BSONType::date)}});
    auto unshared = openObject({{"x", allNumbers()}, {"y", allValues(BSONType::string)}});
    auto shared = openObject({{"x", allNumbers()}, {"y", allValues(BSONType::string)}});
    auto otherOwner = shared;
    ASSERT_EQ(unionOf(std::move(unshared), rhs), unionOf(std::move(shared), rhs));
}

/// Parses the 'json' string into a value holding the document.
Value parseDocument(const std::string& json) {
    return Value(Document(fromjson(json)));
}

TEST(TypeTest, HasValueWorksWithPrimitives) {
    ASSERT_TRUE(Type(BSONType::string, Extent::kAll).hasValue(Value("str"sv)));
    ASSERT_TRUE(Type(BSONType::string, Extent::kSubset).hasValue(Value("str"sv)));
    ASSERT_TRUE(Type::any().hasValue(Value("str"sv)));
    ASSERT_TRUE(Type::any().hasValue(Value(BSONNULL)));
    ASSERT_FALSE(allNumbers().hasValue(Value("str"sv)));
    ASSERT_FALSE(allNumbers().hasValue(Value(BSONNULL)));
    ASSERT_FALSE(Type::never().hasValue(Value("str"sv)));
    ASSERT_FALSE(Type::never().hasValue(Value(BSONNULL)));
}

TEST(TypeTest, ObjectWithoutShapeHasEveryDocument) {
    ASSERT_TRUE(Type::anyObject().hasValue(parseDocument("{a: 1, b: 'str'}")));
    ASSERT_TRUE(openObject({}).hasValue(parseDocument("{a: 1, b: 'str'}")));
    ASSERT_TRUE(object(Extent::kSubset).hasValue(parseDocument("{a: 1}")));
}

TEST(TypeTest, DoesNotHaveDocumentWithoutObjectType) {
    ASSERT_FALSE(allNumbers().hasValue(parseDocument("{}")));
    ASSERT_FALSE(complementOf(Type::anyObject()).hasValue(parseDocument("{a: 1}")));
}

TEST(TypeTest, NamedFieldIsCheckedAgainstDocument) {
    auto type = openObject({{"a", allNumbers()}});
    ASSERT_TRUE(type.hasValue(parseDocument("{a: 1}")));
    ASSERT_TRUE(type.hasValue(parseDocument("{a: 1, b: 'str'}")));
    ASSERT_FALSE(type.hasValue(parseDocument("{a: 'str'}")));
}

TEST(TypeTest, NamedFieldIsCheckedRecursively) {
    auto type = openObject({{"a", openObject({{"b", allNumbers()}})}});
    ASSERT_TRUE(type.hasValue(parseDocument("{a: {b: 1}}")));
    ASSERT_TRUE(type.hasValue(parseDocument("{a: {b: 1, c: 'str'}}")));
    ASSERT_FALSE(type.hasValue(parseDocument("{a: {b: 'str'}}")));
    ASSERT_FALSE(type.hasValue(parseDocument("{a: 1}")));
}

TEST(TypeTest, NamedFieldAbsentFromDocumentHoldsMissing) {
    ASSERT_FALSE(openObject({{"a", allNumbers()}}).hasValue(parseDocument("{b: 1}")));
    ASSERT_TRUE(openObject({{"a", unionOf(allNumbers(), Type::missing())}})
                    .hasValue(parseDocument("{b: 1}")));
    ASSERT_TRUE(openObject({{"a", Type::missing()}}).hasValue(parseDocument("{b: 1}")));
}

TEST(TypeTest, FieldLeftUnnamedByClosedObjectHoldsMissing) {
    auto type = closedObject({{"a", allNumbers()}});
    ASSERT_TRUE(type.hasValue(parseDocument("{a: 1}")));
    ASSERT_FALSE(type.hasValue(parseDocument("{a: 1, b: 'str'}")));
}

TEST(TypeTest, HasArrayWheneverFieldHasArrayType) {
    ASSERT_TRUE(openObject({{"a", Type(BSONType::array, Extent::kSubset)}})
                    .hasValue(parseDocument("{a: [1, 'str']}")));
    ASSERT_FALSE(openObject({{"a", allNumbers()}}).hasValue(parseDocument("{a: [1]}")));
}

TEST(TypeTest, FromValueOfDocumentHasClosedShapeOfItsFields) {
    ASSERT_EQ(Type::fromValue(parseDocument("{a: 1, b: {c: 'str'}, d: [1]}")).toDebugString(),
              "{a: int(S), b: {c: string(S)}, d: array(S)}");
}

TEST(TypeTest, FromValueOfDocumentWithoutPopulatedFieldsIsObjectSubset) {
    auto type =
        Type::fromValue(parseDocument("{a: 1, b: {c: 'str'}}"), /* populateObjectFields */ false);
    ASSERT_EQ(type.toDebugString(), "object(S)");
}

TEST(TypeTest, FromValueOfDeeplyNestedDocumentWithoutPopulatedFieldsIsObjectSubset) {
    auto type = Type::fromValue(parseDocument("{a: {b: {c: {d: [1, {e: 2}]}}}, f: null}"),
                                /* populateObjectFields */ false);
    ASSERT_EQ(type.toDebugString(), "object(S)");
}

TEST(TypeTest, FromValueOfEmptyDocumentWithoutPopulatedFieldsIsObjectSubset) {
    auto type = Type::fromValue(parseDocument("{}"), /* populateObjectFields */ false);
    ASSERT_EQ(type.toDebugString(), "object(S)");
}

TEST(TypeTest, FromValueOfDocumentWithDuplicateFieldWithoutPopulatedFieldsIsObjectSubset) {
    auto document = Value(BSON("a" << 1 << "a" << "str"));
    auto type = Type::fromValue(document, /* populateObjectFields */ false);
    ASSERT_EQ(type.toDebugString(), "object(S)");
}

TEST(TypeTest, FromValueOfScalarIgnoresPopulateObjectFields) {
    ASSERT_EQ(Type::fromValue(Value(5), /* populateObjectFields */ false).toDebugString(),
              "int(S)");
}

TEST(TypeTest, FromValueOfEmptyDocumentHasNoField) {
    ASSERT_EQ(Type::fromValue(parseDocument("{}")), closedObject({}));
}

TEST(TypeTest, FromValueOfDocumentWithDuplicateFieldHasNoShape) {
    auto document = Value(BSON("a" << 1 << "a" << "str"));
    auto type = Type::fromValue(document);
    ASSERT_EQ(type, Type(BSONType::object, Extent::kSubset));
    ASSERT_TRUE(type.hasValue(document));
}

TEST(TypeTest, FromValueOfDocumentWithNestedDuplicateFieldHasNoShape) {
    auto document = Value(BSON("b" << BSON("a" << 1 << "a" << "str")));
    auto type = Type::fromValue(document);
    // Just the nested type becomes generic.
    ASSERT_EQ(type.toDebugString(), "{b: object(S)}");
    ASSERT_TRUE(type.hasValue(document));
}

TEST(TypeTest, FromValueAlwaysHasTheValue) {
    std::vector<Value> values = scalarRepresentatives();
    for (const auto& document : generateCombinedCorpus({"x.y.z", "x.0.y", "x..y"})) {
        values.emplace_back(document);
    }
    for (const auto& value : values) {
        ASSERT_TRUE(Type::fromValue(value).hasValue(value)) << value.toString();
    }
}

}  // namespace

}  // namespace mongo::pipeline::type_system
