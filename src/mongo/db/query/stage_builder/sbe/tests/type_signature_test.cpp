// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/type_signature.h"

#include "mongo/unittest/unittest.h"

namespace mongo::stage_builder {
namespace {

static_assert(TypeSignature{} == TypeSignature::kAnyType);
static_assert(TypeSignature{TypeSignature::AllTypesTag{}} == TypeSignature::kAnyType);
static_assert(TypeSignature::kNoType.isEmpty());
static_assert(
    getTypeSignature(sbe::value::TypeTags::NumberInt32).isSubset(TypeSignature::kNumericType));
static_assert(getTypeSignature(sbe::value::TypeTags::NumberInt32,
                               sbe::value::TypeTags::NumberInt64,
                               sbe::value::TypeTags::NumberDouble,
                               sbe::value::TypeTags::NumberDecimal) == TypeSignature::kNumericType);
static_assert(TypeSignature::kNumericType.include(TypeSignature::kNoType) ==
              TypeSignature::kNumericType);
static_assert(TypeSignature::kAnyType.exclude(TypeSignature::kAnyScalarType) ==
              TypeSignature::kBlockType.include(TypeSignature::kCellType));
static_assert(TypeSignature::kNumericType.intersect(TypeSignature::kStringType).isEmpty());
static_assert(TypeSignature::kCollatableType.containsAny(TypeSignature::kStringType));

TEST(TypeSignatureTest, DefaultConstructedIsAnyType) {
    TypeSignature defaultInitialized;
    ASSERT_EQ(defaultInitialized, TypeSignature::kAnyType);
    ASSERT_EQ(TypeSignature{}, TypeSignature::kAnyType);
    ASSERT_EQ(TypeSignature(), TypeSignature::kAnyType);
    ASSERT_FALSE(TypeSignature{}.isEmpty());
}

TEST(TypeSignatureTest, DefaultConstructedMemberIsAnyType) {
    struct Holder {
        TypeSignature sig;
    };
    ASSERT_EQ(Holder{}.sig, TypeSignature::kAnyType);
}

TEST(TypeSignatureTest, NoTypeIsStillEmpty) {
    ASSERT_TRUE(TypeSignature::kNoType.isEmpty());
    ASSERT_NE(TypeSignature::kNoType, TypeSignature{});
}

TEST(TypeSignatureTest, OptTypeSignatureOfDefaultHasValue) {
    // A default-constructed signature must not be mistaken for the sentinel meaning "no value".
    OptTypeSignature fromDefault{TypeSignature{}};
    ASSERT_TRUE(fromDefault.has_value());
    ASSERT_EQ(*fromDefault, TypeSignature::kAnyType);

    OptTypeSignature absent;
    ASSERT_FALSE(absent.has_value());
}

}  // namespace
}  // namespace mongo::stage_builder
