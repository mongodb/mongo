/**
 *    Copyright (C) 2018-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */


#include <algorithm>
#include <boost/container/flat_set.hpp>
#include <boost/container/vector.hpp>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include <boost/container/flat_set.hpp>
#include <boost/container/vector.hpp>

#include "mongo/base/string_data.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/bson/ordering.h"
#include "mongo/db/geo/hash.h"
#include "mongo/db/index/2d_common.h"
#include "mongo/db/index/expression_keys_private.h"
#include "mongo/db/index/expression_params.h"
#include "mongo/db/storage/key_string.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_attr.h"
#include "mongo/logv2/log_component.h"
#include "mongo/stdx/type_traits.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/framework.h"
#include "mongo/util/shared_buffer_fragment.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest


using namespace mongo;

namespace {

std::string dumpKeyset(const KeyStringSet& keyStrings) {
    std::stringstream ss;
    ss << "[ ";
    for (auto& keyString : keyStrings) {
        auto key = key_string::toBson(keyString, Ordering::make(BSONObj()));
        ss << key.toString() << " ";
    }
    ss << "]";

    return ss.str();
}

bool assertKeysetsEqual(const KeyStringSet& expectedKeys, const KeyStringSet& actualKeys) {
    if (expectedKeys.size() != actualKeys.size()) {
        LOGV2(20645,
              "Expected: {dumpKeyset_expectedKeys}, Actual: {dumpKeyset_actualKeys}",
              "dumpKeyset_expectedKeys"_attr = dumpKeyset(expectedKeys),
              "dumpKeyset_actualKeys"_attr = dumpKeyset(actualKeys));
        return false;
    }

    if (!std::equal(expectedKeys.begin(), expectedKeys.end(), actualKeys.begin())) {
        LOGV2(20646,
              "Expected: {dumpKeyset_expectedKeys}, Actual: {dumpKeyset_actualKeys}",
              "dumpKeyset_expectedKeys"_attr = dumpKeyset(expectedKeys),
              "dumpKeyset_actualKeys"_attr = dumpKeyset(actualKeys));
        return false;
    }

    return true;
}

key_string::Value make2DKey(const TwoDIndexingParams& params,
                            int x,
                            int y,
                            BSONElement trailingFields) {
    BSONObjBuilder bob;
    BSONObj locObj = BSON_ARRAY(x << y);
    params.geoHashConverter->hash(locObj, nullptr).appendHashMin(&bob, "");
    bob.append(trailingFields);
    key_string::HeapBuilder keyString(
        key_string::Version::kLatestVersion, bob.obj(), Ordering::make(BSONObj()));
    return keyString.release();
}

// Returns the number of bytes that the key generator charges against its byte limit for 'keys'.
size_t totalKeyBytes(const KeyStringSet& keys) {
    size_t total = 0;
    for (const auto& key : keys) {
        total += key.getSize() - 1;
    }
    return total;
}

KeyStringSet get2DKeysWithByteLimit(SharedBufferFragmentBuilder& allocator,
                                    const BSONObj& obj,
                                    const BSONObj& infoObj,
                                    size_t maxKeyBytes) {
    TwoDIndexingParams params;
    ExpressionParams::parseTwoDParams(infoObj, &params);
    KeyStringSet keys;
    ExpressionKeysPrivate::get2DKeys(allocator,
                                     obj,
                                     params,
                                     &keys,
                                     key_string::Version::kLatestVersion,
                                     Ordering::make(BSONObj()),
                                     maxKeyBytes);
    return keys;
}

struct TwoDKeyGeneratorByteLimitTest : public unittest::Test {
    SharedBufferFragmentBuilder allocator{key_string::HeapBuilder::kHeapAllocatorDefaultBytes};

    void testBoundariesOfByteLimit(const BSONObj& obj, const BSONObj& infoObj) {
        // A limit of zero disables the check.
        const auto keys = get2DKeysWithByteLimit(allocator, obj, infoObj, /*maxKeyBytes=*/0);
        ASSERT_GT(keys.size(), 1U);

        const size_t totalBytes = totalKeyBytes(keys);
        const size_t singleKeyBytes = keys.begin()->getSize() - 1;

        // A limit equal to the total size of all of the keys is not exceeded.
        ASSERT_EQ(keys.size(), get2DKeysWithByteLimit(allocator, obj, infoObj, totalBytes).size());

        // One byte short of the total is exceeded by the last key.
        ASSERT_THROWS_CODE(get2DKeysWithByteLimit(allocator, obj, infoObj, totalBytes - 1),
                           DBException,
                           ErrorCodes::CannotBuildIndexKeys);

        // The limit applies to the sum across keys, not to each key on its own: a limit that fits
        // one key is still exceeded once the second key is generated.
        ASSERT_THROWS_CODE(get2DKeysWithByteLimit(allocator, obj, infoObj, singleKeyBytes),
                           DBException,
                           ErrorCodes::CannotBuildIndexKeys);
    }
};

TEST_F(TwoDKeyGeneratorByteLimitTest, TrailingField) {
    testBoundariesOfByteLimit(
        BSON("a" << BSON_ARRAY(BSON_ARRAY(0 << 0) << BSON_ARRAY(1 << 1) << BSON_ARRAY(2 << 2))
                 << "b" << std::string(1000, 'x')),
        fromjson("{key: {a: '2d', b: 1}}"));
}

TEST_F(TwoDKeyGeneratorByteLimitTest, MultiValuedTrailingField) {
    // A trailing field with several values is encoded as an array in every key.
    testBoundariesOfByteLimit(BSON("a"
                                   << BSON_ARRAY(BSON_ARRAY(0 << 0) << BSON_ARRAY(1 << 1)) << "b"
                                   << BSON_ARRAY(std::string(1000, 'x') << std::string(1000, 'y')
                                                                        << std::string(1000, 'z'))),
                              fromjson("{key: {a: '2d', b: 1}}"));
}

TEST_F(TwoDKeyGeneratorByteLimitTest, LocationsAcrossArrayOfSubdocumentsAreCountedTogether) {
    // Each subdocument contributes its own location, so the keys come from separate elements
    // of the set of locations. The limit is per document, so it applies to their total.
    testBoundariesOfByteLimit(BSON("a" << BSON_ARRAY(BSON("loc" << BSON_ARRAY(0 << 0))
                                                     << BSON("loc" << BSON_ARRAY(1 << 1))
                                                     << BSON("loc" << BSON_ARRAY(2 << 2)))
                                       << "b" << std::string(1000, 'x')),
                              fromjson("{key: {'a.loc': '2d', b: 1}}"));
}

struct TwoDKeyGeneratorTest : public unittest::Test {
    SharedBufferFragmentBuilder allocator{key_string::HeapBuilder::kHeapAllocatorDefaultBytes};
};

TEST_F(TwoDKeyGeneratorTest, TrailingField) {
    BSONObj obj = fromjson("{a: [0, 0], b: 5}");
    BSONObj infoObj = fromjson("{key: {a: '2d', b: 1}}");
    TwoDIndexingParams params;
    ExpressionParams::parseTwoDParams(infoObj, &params);
    KeyStringSet actualKeys;
    ExpressionKeysPrivate::get2DKeys(allocator,
                                     obj,
                                     params,
                                     &actualKeys,
                                     key_string::Version::kLatestVersion,
                                     Ordering::make(BSONObj()),
                                     /*maxKeyBytes=*/0);

    KeyStringSet expectedKeys;
    BSONObj trailingFields = BSON("" << 5);
    expectedKeys.insert(make2DKey(params, 0, 0, trailingFields.firstElement()));

    ASSERT(assertKeysetsEqual(expectedKeys, actualKeys));
}

TEST_F(TwoDKeyGeneratorTest, ArrayTrailingField) {
    BSONObj obj = fromjson("{a: [0, 0], b: [5, 6]}");
    BSONObj infoObj = fromjson("{key: {a: '2d', b: 1}}");
    TwoDIndexingParams params;
    ExpressionParams::parseTwoDParams(infoObj, &params);
    KeyStringSet actualKeys;
    ExpressionKeysPrivate::get2DKeys(allocator,
                                     obj,
                                     params,
                                     &actualKeys,
                                     key_string::Version::kLatestVersion,
                                     Ordering::make(BSONObj()),
                                     /*maxKeyBytes=*/0);

    KeyStringSet expectedKeys;
    BSONObj trailingFields = BSON("" << BSON_ARRAY(5 << 6));
    expectedKeys.insert(make2DKey(params, 0, 0, trailingFields.firstElement()));

    ASSERT(assertKeysetsEqual(expectedKeys, actualKeys));
}

TEST_F(TwoDKeyGeneratorTest, ArrayOfObjectsTrailingField) {
    BSONObj obj = fromjson("{a: [0, 0], b: [{c: 5}, {c: 6}]}");
    BSONObj infoObj = fromjson("{key: {a: '2d', 'b.c': 1}}");
    TwoDIndexingParams params;
    ExpressionParams::parseTwoDParams(infoObj, &params);
    KeyStringSet actualKeys;
    ExpressionKeysPrivate::get2DKeys(allocator,
                                     obj,
                                     params,
                                     &actualKeys,
                                     key_string::Version::kLatestVersion,
                                     Ordering::make(BSONObj()),
                                     /*maxKeyBytes=*/0);

    KeyStringSet expectedKeys;
    BSONObj trailingFields = BSON("" << BSON_ARRAY(5 << 6));
    expectedKeys.insert(make2DKey(params, 0, 0, trailingFields.firstElement()));

    ASSERT(assertKeysetsEqual(expectedKeys, actualKeys));
}

// Each location in a location array generates its own key, and every key re-encodes the trailing
// fields. This test validates that the key generation byte limit is enforced.
TEST_F(TwoDKeyGeneratorTest, TrailingFieldRepeatedInEveryKeyExceedsByteLimit) {
    const size_t bigBytes = 64 * 1024;
    const size_t numLocations = 100;
    const size_t maxKeyBytes = 100 * 1024;

    BSONArrayBuilder locations;
    for (size_t i = 0; i < numLocations; ++i) {
        locations.append(BSON_ARRAY(static_cast<int>(i) << static_cast<int>(i)));
    }
    BSONObj obj = BSON("a" << locations.arr() << "b" << std::string(bigBytes, 'x'));
    BSONObj infoObj = fromjson("{key: {a: '2d', b: 1}}");
    TwoDIndexingParams params;
    ExpressionParams::parseTwoDParams(infoObj, &params);

    KeyStringSet keys;
    ASSERT_THROWS_CODE(ExpressionKeysPrivate::get2DKeys(allocator,
                                                        obj,
                                                        params,
                                                        &keys,
                                                        key_string::Version::kLatestVersion,
                                                        Ordering::make(BSONObj()),
                                                        maxKeyBytes),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST_F(TwoDKeyGeneratorTest, SingleLocationTrailingFieldByteLimit) {
    BSONObj obj = BSON("a" << BSON_ARRAY(0 << 0) << "b" << std::string(1000, 'x'));
    BSONObj infoObj = fromjson("{key: {a: '2d', b: 1}}");

    const auto keys = get2DKeysWithByteLimit(allocator, obj, infoObj, /*maxKeyBytes=*/0);
    ASSERT_EQ(1U, keys.size());
    const size_t keyBytes = totalKeyBytes(keys);

    ASSERT_EQ(1U, get2DKeysWithByteLimit(allocator, obj, infoObj, keyBytes).size());
    ASSERT_THROWS_CODE(get2DKeysWithByteLimit(allocator, obj, infoObj, keyBytes - 1),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST_F(TwoDKeyGeneratorTest, SmallKeysDoNotExceedByteLimit) {
    BSONArrayBuilder locations;
    for (int i = 0; i < 500; ++i) {
        locations.append(BSON_ARRAY(i % 90 << i / 90));
    }
    BSONObj obj = BSON("a" << locations.arr() << "b" << 1);
    const auto keys =
        get2DKeysWithByteLimit(allocator, obj, fromjson("{key: {a: '2d', b: 1}}"), 1024 * 1024);
    ASSERT_GT(keys.size(), 0U);
}

}  // namespace
