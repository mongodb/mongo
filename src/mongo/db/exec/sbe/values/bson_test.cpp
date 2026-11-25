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

TEST(SbeBsonTest, MaterializesArraySetWhenArraySetExpressionsDisabled) {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", false);
    auto set = value::TagValueOwned::fromRaw(value::makeNewArraySet());
    value::getArraySetView(set.value())->push_back(value::TagValueOwned::numberInt32(1));

    BSONArrayBuilder arrayBuilder;
    appendValueToBsonArr(arrayBuilder, set.tag(), set.value());
    ASSERT_TRUE(BSON_ARRAY(BSON_ARRAY(1)).binaryEqual(arrayBuilder.arr()));

    BSONObjBuilder objectBuilder;
    appendValueToBsonObj(objectBuilder, "set", set.tag(), set.value());
    ASSERT_TRUE(BSON("set" << BSON_ARRAY(1)).binaryEqual(objectBuilder.obj()));
}

DEATH_TEST_REGEX(SbeBsonDeathTest, ArrayRejectsEmptyArraySet, "13990201") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewArraySet());
    BSONArrayBuilder builder;
    appendValueToBsonArr(builder, set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, ObjectRejectsEmptyArraySet, "13990202") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewArraySet());
    BSONObjBuilder builder;
    appendValueToBsonObj(builder, "set", set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, UniqueArrayRejectsArraySet, "13990201") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewArraySet());
    value::getArraySetView(set.value())
        ->push_back_raw(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1));
    UniqueBSONArrayBuilder builder;
    appendValueToBsonArr(builder, set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, UniqueObjectRejectsArraySet, "13990202") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto set = value::TagValueOwned::fromRaw(value::makeNewArraySet());
    value::getArraySetView(set.value())
        ->push_back_raw(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1));
    UniqueBSONObjBuilder builder;
    appendValueToBsonObj(builder, "set", set.tag(), set.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, RejectsArraySetNestedInArray, "13990201") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto array = value::TagValueOwned::fromRaw(value::makeNewArray());
    value::getArrayView(array.value())
        ->push_back(value::TagValueOwned::fromRaw(value::makeNewArraySet()));
    BSONObjBuilder builder;
    appendValueToBsonObj(builder, "array", array.tag(), array.value());
}

DEATH_TEST_REGEX(SbeBsonDeathTest, RejectsArraySetNestedInObject, "13990202") {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", true);
    auto object = value::TagValueOwned::fromRaw(value::makeNewObject());
    value::getObjectView(object.value())
        ->push_back("set", value::TagValueOwned::fromRaw(value::makeNewArraySet()));
    BSONArrayBuilder builder;
    appendValueToBsonArr(builder, object.tag(), object.value());
}

}  // namespace
}  // namespace mongo::sbe::bson
