// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/transformation_typing.h"

#include "mongo/db/query/compiler/type_system/type_system_test_util.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"

namespace mongo::pipeline::type_system::transformation {
namespace {

using document_transformation::ModifiedPrefixPolicy;

Type objectOrArray() {
    return unionType(Type::anyObject(), Type::someArray());
}

// The prefix 'a' of {$project: {'a.b': 1}}.
Type inclusionOverPrefix(Type prefix) {
    return getTransformedPrefixType(std::move(prefix),
                                    ModifiedPrefixPolicy::kPreserveArraysAndOmitScalars);
}

// The prefix 'a' of {$project: {'a.b': 0}}.
Type exclusionOverPrefix(Type prefix) {
    return getTransformedPrefixType(std::move(prefix),
                                    ModifiedPrefixPolicy::kPreserveArraysAndScalars);
}

// The prefix 'a' of {$project: {'a.c': '$c'}} or {$set: {'a.c': '$c'}}.
Type computationOverPrefix(Type prefix) {
    return getTransformedPrefixType(std::move(prefix),
                                    ModifiedPrefixPolicy::kPreserveArraysAndCreateObjects);
}

TEST(TransformedPrefixTypeTest, InclusionRemovesScalarsAndMissing) {
    ASSERT_EQ(inclusionOverPrefix(allValues(BSONType::numberInt)).toDebugString(), "missing");
    ASSERT_EQ(inclusionOverPrefix(Type::missing()).toDebugString(), "missing");
}

TEST(TransformedPrefixTypeTest, InclusionKeepsObjectsAndArraysWithoutTheirContents) {
    ASSERT_EQ(
        inclusionOverPrefix(openObject({{"b", allValues(BSONType::numberInt)}})).toDebugString(),
        "object(S)");
    ASSERT_EQ(inclusionOverPrefix(Type::anyArray()).toDebugString(), "array(S)");
}

TEST(TransformedPrefixTypeTest, InclusionOfMixedPrefixIsObjectOrArrayOrMissing) {
    auto prefix = unionType(objectOrArray(), allValues(BSONType::numberInt));
    ASSERT_EQ(inclusionOverPrefix(prefix).toDebugString(), "missing|object(S)|array(S)");
}

TEST(TransformedPrefixTypeTest, InclusionOfObjectPrefixIsNeverMissing) {
    ASSERT_EQ(inclusionOverPrefix(Type::anyObject()).toDebugString(), "object(S)");
}

TEST(TransformedPrefixTypeTest, ExclusionPreservesScalarsAndMissing) {
    ASSERT_EQ(exclusionOverPrefix(allValues(BSONType::numberInt)).toDebugString(), "int");
    ASSERT_EQ(exclusionOverPrefix(Type::missing()).toDebugString(), "missing");
}

TEST(TransformedPrefixTypeTest, ExclusionOfUnconstrainedPrefixKeepsEveryAlternative) {
    ASSERT_EQ(exclusionOverPrefix(Type::any()).toDebugString(), "~(object(S)|array(S))");
}

TEST(TransformedPrefixTypeTest, ComputationReplacesScalarsAndMissingWithObjects) {
    ASSERT_EQ(computationOverPrefix(allValues(BSONType::numberInt)).toDebugString(), "object(S)");
    ASSERT_EQ(computationOverPrefix(Type::missing()).toDebugString(), "object(S)");
}

TEST(TransformedPrefixTypeTest, ComputationDoesNotTurnArraysIntoObjects) {
    ASSERT_EQ(computationOverPrefix(Type::anyArray()).toDebugString(), "array(S)");
}

TEST(TransformedPrefixTypeTest, ComputationOfMixedPrefixIsObjectOrArray) {
    auto prefix = unionType(Type::someArray(), allValues(BSONType::numberInt));
    ASSERT_EQ(computationOverPrefix(prefix).toDebugString(), "object(S)|array(S)");
}

// {$project: {'a.b': 1, 'a.c': '$c'}}: the inclusion omits a scalar 'a', the computation creates
// 'a' when it is not an object.
TEST(TransformedPrefixTypeTest, InclusionThenComputationOfScalarPrefixCreatesObject) {
    ASSERT_EQ(
        computationOverPrefix(inclusionOverPrefix(allValues(BSONType::numberInt))).toDebugString(),
        "object(S)");
}

TEST(TransformedPrefixTypeTest, InclusionThenComputationOfMissingPrefixCreatesObject) {
    ASSERT_EQ(computationOverPrefix(inclusionOverPrefix(Type::missing())).toDebugString(),
              "object(S)");
}

TEST(TransformedPrefixTypeTest, ComputationThenInclusionOfScalarPrefixKeepsTheCreatedObject) {
    ASSERT_EQ(
        inclusionOverPrefix(computationOverPrefix(allValues(BSONType::numberInt))).toDebugString(),
        "object(S)");
}

TEST(TransformedPrefixTypeTest, InclusionThenComputationOfMixedPrefixIsObjectOrArray) {
    auto prefix = unionType(Type::someArray(), allValues(BSONType::numberInt));
    ASSERT_EQ(computationOverPrefix(inclusionOverPrefix(prefix)).toDebugString(),
              "object(S)|array(S)");
}

// The modifications of a stage see the output of the previous modification of the same prefix, so
// the result must not depend on whether they are applied in sequence or on the original type.
TEST(TransformedPrefixTypeTest, ComputationThenInclusionOfMixedPrefixIsObjectOrArray) {
    auto prefix = unionType(Type::someArray(), allValues(BSONType::numberInt));
    ASSERT_EQ(inclusionOverPrefix(computationOverPrefix(prefix)).toDebugString(),
              "object(S)|array(S)");
}

// {$set: {'a.b': '$b', 'a.c': '$c'}}: the second computation sees the object created by the first.
TEST(TransformedPrefixTypeTest, RepeatedComputationIsIdempotent) {
    auto prefix = unionType(Type::someArray(), allValues(BSONType::numberInt));
    auto once = computationOverPrefix(prefix);
    ASSERT_EQ(computationOverPrefix(once).toDebugString(), once.toDebugString());
}

// {$project: {'a.b': 1, 'a.c': 1}}: the second inclusion sees the output of the first.
TEST(TransformedPrefixTypeTest, RepeatedInclusionIsIdempotent) {
    auto prefix = unionType(Type::someArray(), allValues(BSONType::numberInt));
    auto once = inclusionOverPrefix(prefix);
    ASSERT_EQ(inclusionOverPrefix(once).toDebugString(), once.toDebugString());
}

TEST(TransformedPrefixTypeTest, InclusionThenComputationOfObjectPrefixKeepsObject) {
    ASSERT_EQ(computationOverPrefix(inclusionOverPrefix(Type::anyObject())).toDebugString(),
              "object(S)");
}

TEST(TransformedPrefixTypeTest, InclusionThenComputationOfArrayPrefixKeepsArray) {
    ASSERT_EQ(computationOverPrefix(inclusionOverPrefix(Type::anyArray())).toDebugString(),
              "array(S)");
}

TEST(TransformedPrefixTypeTest, InclusionAloneOfMixedPrefixCanStillBeMissing) {
    auto prefix = unionType(Type::someArray(), allValues(BSONType::numberInt));
    ASSERT_EQ(inclusionOverPrefix(prefix).toDebugString(), "missing|array(S)");
}

TEST(TransformedPrefixTypeTest, EnsureObjectsWithArrayInput) {
    auto prefix = allValues(BSONType::array);
    ASSERT_EQ(
        getTransformedPrefixType(prefix, ModifiedPrefixPolicy::kEnsureObjects).toDebugString(),
        "object(S)");
}

TEST(TransformedPrefixTypeTest, EnsureObjectsYieldsObject) {
    auto prefix = allValues(BSONType::numberInt);
    ASSERT_EQ(
        getTransformedPrefixType(prefix, ModifiedPrefixPolicy::kEnsureObjects).toDebugString(),
        "object(S)");
}

TEST(TransformedPrefixTypeTest, NotSupportedYieldsAny) {
    auto prefix = allValues(BSONType::numberInt);
    ASSERT_EQ(getTransformedPrefixType(prefix, ModifiedPrefixPolicy::kNotSupported).toDebugString(),
              "any");
}

}  // namespace
}  // namespace mongo::pipeline::type_system::transformation
