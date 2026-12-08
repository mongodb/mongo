// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/values/bson.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

namespace mongo::sbe::bson {
namespace {

TEST(SbeBsonTest, MaterializesInternalHashSetWhenInternalHashSetExpressionsDisabled) {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", false);
    auto set = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
    value::getInternalHashSetView(set.value())->push_back(value::TagValueOwned::numberInt32(1));

    BSONArrayBuilder arrayBuilder;
    appendValueToBsonArr(arrayBuilder, set.tag(), set.value());
    ASSERT_TRUE(BSON_ARRAY(BSON_ARRAY(1)).binaryEqual(arrayBuilder.arr()));

    BSONObjBuilder objectBuilder;
    appendValueToBsonObj(objectBuilder, "set", set.tag(), set.value());
    ASSERT_TRUE(BSON("set" << BSON_ARRAY(1)).binaryEqual(objectBuilder.obj()));
}

DEATH_TEST_REGEX(SbeBsonDeathTest, ArrayRejectsEmptyInternalHashSet, "13990201") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
    BSONArrayBuilder builder;
    appendValueToBsonArr(builder, set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, ObjectRejectsEmptyInternalHashSet, "13990202") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
    BSONObjBuilder builder;
    appendValueToBsonObj(builder, "set", set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, UniqueArrayRejectsInternalHashSet, "13990201") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
    value::getInternalHashSetView(set.value())
        ->push_back_raw(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1));
    UniqueBSONArrayBuilder builder;
    appendValueToBsonArr(builder, set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, UniqueObjectRejectsInternalHashSet, "13990202") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewInternalHashSet());
    value::getInternalHashSetView(set.value())
        ->push_back_raw(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1));
    UniqueBSONObjBuilder builder;
    appendValueToBsonObj(builder, "set", set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, RejectsInternalHashSetNestedInArray, "13990201") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto array = value::TagValueOwned::fromRaw(value::makeNewArray());
    value::getArrayView(array.value())
        ->push_back(value::TagValueOwned::fromRaw(value::makeNewInternalHashSet()));
    BSONObjBuilder builder;
    appendValueToBsonObj(builder, "array", array.tag(), array.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, RejectsInternalHashSetNestedInObject, "13990202") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto object = value::TagValueOwned::fromRaw(value::makeNewObject());
    value::getObjectView(object.value())
        ->push_back("set", value::TagValueOwned::fromRaw(value::makeNewInternalHashSet()));
    BSONArrayBuilder builder;
    appendValueToBsonArr(builder, object.tag(), object.value());
}

}  // namespace
}  // namespace mongo::sbe::bson
