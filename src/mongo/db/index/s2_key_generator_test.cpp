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

#include "mongo/db/index/s2_key_generator.h"

#include "mongo/base/string_data.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/bson/ordering.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/index/s2_common.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/logv2/log.h"
#include "mongo/stdx/type_traits.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/shared_buffer_fragment.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <ostream>
#include <string>
#include <vector>

#include <boost/container/flat_set.hpp>
#include <boost/container/small_vector.hpp>
#include <boost/container/vector.hpp>
#include <util/math/mathutil.h>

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

std::string dumpMultikeyPaths(const MultikeyPaths& multikeyPaths) {
    std::stringstream ss;

    ss << "[ ";
    for (const auto& multikeyComponents : multikeyPaths) {
        ss << "[ ";
        for (const auto& multikeyComponent : multikeyComponents) {
            ss << multikeyComponent << " ";
        }
        ss << "] ";
    }
    ss << "]";

    return ss.str();
}

bool areKeysetsEqual(const KeyStringSet& expectedKeys, const KeyStringSet& actualKeys) {
    if (expectedKeys.size() != actualKeys.size()) {
        LOGV2(20693,
              "Expected: {dumpKeyset_expectedKeys}, Actual: {dumpKeyset_actualKeys}",
              "dumpKeyset_expectedKeys"_attr = dumpKeyset(expectedKeys),
              "dumpKeyset_actualKeys"_attr = dumpKeyset(actualKeys));
        return false;
    }

    if (!std::equal(expectedKeys.begin(), expectedKeys.end(), actualKeys.begin())) {
        LOGV2(20694,
              "Expected: {dumpKeyset_expectedKeys}, Actual: {dumpKeyset_actualKeys}",
              "dumpKeyset_expectedKeys"_attr = dumpKeyset(expectedKeys),
              "dumpKeyset_actualKeys"_attr = dumpKeyset(actualKeys));
        return false;
    }

    return true;
}

void assertMultikeyPathsEqual(const MultikeyPaths& expectedMultikeyPaths,
                              const MultikeyPaths& actualMultikeyPaths) {
    if (expectedMultikeyPaths != actualMultikeyPaths) {
        FAIL(std::string(str::stream() << "Expected: " << dumpMultikeyPaths(expectedMultikeyPaths)
                                       << ", Actual: " << dumpMultikeyPaths(actualMultikeyPaths)));
    }
}

// Returns the number of bytes that the key generator charges against its byte limit for 'keys'.
size_t totalKeyBytes(const KeyStringSet& keys) {
    size_t total = 0;
    for (const auto& key : keys) {
        total += key.getSize() - 1;
    }
    return total;
}

KeyStringSet getS2KeysWithByteLimit(SharedBufferFragmentBuilder& allocator,
                                    const BSONObj& obj,
                                    const BSONObj& keyPattern,
                                    size_t maxKeyBytes) {
    BSONObj infoObj = BSON("key" << keyPattern << "2dsphereIndexVersion" << 3);
    S2IndexingParams params;
    index2dsphere::initialize2dsphereParams(infoObj, nullptr, &params);

    KeyStringSet keys;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &keys,
                             /*multikeyPaths=*/nullptr,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             maxKeyBytes);
    return keys;
}

BSONObj makePoint(int x, int y) {
    return BSON("type" << "Point"
                       << "coordinates" << BSON_ARRAY(x << y));
}

// A polygon whose covering has several cells, so it generates more than one key by itself.
BSONObj makePolygon() {
    return fromjson(
        "{type: 'Polygon', coordinates: [[[0.0, 0.0], [1.0, 0.0], [0.0, 1.0], [0.0, 0.0]]]}");
}

BSONArray makeIntArray(size_t length) {
    BSONArrayBuilder arr;
    for (size_t i = 0; i < length; ++i) {
        arr.append(static_cast<int>(i));
    }
    return arr.arr();
}

// A document that generates more than one key, used to check the boundaries of the byte limit.
struct MultiKeyByteLimitCase {
    std::string name;
    BSONObj obj;
    BSONObj keyPattern;
};

struct S2KeyGeneratorByteLimitTest : public testing::TestWithParam<MultiKeyByteLimitCase> {
    SharedBufferFragmentBuilder allocator{key_string::HeapBuilder::kHeapAllocatorDefaultBytes};
};

std::vector<MultiKeyByteLimitCase> multiKeyByteLimitCases() {
    return {
        // The cartesian product of a geo field, a large scalar and an array field.
        {"ArrayFieldAfterNonGeoField",
         BSON("loc" << makePoint(0, 0) << "big" << std::string(1000, 'x') << "arr"
                    << makeIntArray(4)),
         fromjson("{loc: '2dsphere', big: 1, arr: 1}")},
        // Each cell of the covering becomes a key, and each key re-encodes the field before the geo
        // field.
        {"NonGeoPrefixField",
         BSON("loc" << makePolygon() << "big" << std::string(1000, 'x')),
         fromjson("{big: 1, loc: '2dsphere'}")},
        // Each cell of the covering becomes a key, and each key re-encodes the field after the geo
        // field.
        {"NonGeoSuffixField",
         BSON("loc" << makePolygon() << "big" << std::string(1000, 'x')),
         fromjson("{loc: '2dsphere', big: 1}")},
        // Each subdocument contributes its own geo element, so the keys come from several elements
        // of the field. The limit is per document, so it applies to their total.
        {"GeoElementsInArrayOfSubdocumentsAreCountedTogether",
         BSON("a" << BSON_ARRAY(BSON("geo" << makePoint(0, 0))
                                << BSON("geo" << makePoint(3, 3)) << BSON("geo" << makePoint(6, 6)))
                  << "big" << std::string(1000, 'x')),
         fromjson("{'a.geo': '2dsphere', big: 1}")},
    };
}

INSTANTIATE_TEST_SUITE_P(MultiKeyDocuments,
                         S2KeyGeneratorByteLimitTest,
                         testing::ValuesIn(multiKeyByteLimitCases()),
                         [](const testing::TestParamInfo<MultiKeyByteLimitCase>& info) {
                             return info.param.name;
                         });

TEST_P(S2KeyGeneratorByteLimitTest, BoundariesOfByteLimit) {
    const auto& obj = GetParam().obj;
    const auto& keyPattern = GetParam().keyPattern;

    // A limit of zero disables the check.
    const auto keys = getS2KeysWithByteLimit(allocator, obj, keyPattern, /*maxKeyBytes=*/0);
    ASSERT_GT(keys.size(), 1U);

    const size_t totalBytes = totalKeyBytes(keys);
    size_t largestKeyBytes = 0;
    for (const auto& key : keys) {
        largestKeyBytes = std::max<size_t>(largestKeyBytes, key.getSize() - 1);
    }

    // A limit equal to the total size of all of the keys is not exceeded.
    EXPECT_EQ(keys.size(), getS2KeysWithByteLimit(allocator, obj, keyPattern, totalBytes).size());

    // One byte short of the total is exceeded by the last key.
    ASSERT_THROWS_CODE(getS2KeysWithByteLimit(allocator, obj, keyPattern, totalBytes - 1),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);

    // The limit applies to the sum across keys, not to each key on its own: a limit that fits the
    // largest key is still exceeded once the other keys are generated.
    ASSERT_THROWS_CODE(getS2KeysWithByteLimit(allocator, obj, keyPattern, largestKeyBytes),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);
}

struct S2KeyGeneratorTest : public unittest::Test {
    SharedBufferFragmentBuilder allocator{key_string::HeapBuilder::kHeapAllocatorDefaultBytes};

    long long getCellID(int x, int y, bool multiPoint = false) {
        BSONObj obj;
        if (multiPoint) {
            obj = BSON("a" << BSON("type" << "MultiPoint"
                                          << "coordinates" << BSON_ARRAY(BSON_ARRAY(x << y))));
        } else {
            obj = BSON("a" << BSON("type" << "Point"
                                          << "coordinates" << BSON_ARRAY(x << y)));
        }
        BSONObj keyPattern = fromjson("{a: '2dsphere'}");
        BSONObj infoObj = fromjson("{key: {a: '2dsphere'}, '2dsphereIndexVersion': 3}");
        S2IndexingParams params;
        const CollatorInterface* collator = nullptr;
        index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

        KeyStringSet keys;
        // There's no need to compute the prefixes of the indexed fields that cause the index to be
        // multikey when computing the cell id of the geo field.
        MultikeyPaths* multikeyPaths = nullptr;
        index2dsphere::getS2Keys(allocator,
                                 obj,
                                 keyPattern,
                                 params,
                                 &keys,
                                 multikeyPaths,
                                 key_string::Version::kLatestVersion,
                                 SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                                 Ordering::make(BSONObj()),
                                 /*maxKeyBytes=*/0);

        ASSERT_EQUALS(1U, keys.size());
        auto key = key_string::toBson(*keys.begin(), Ordering::make(BSONObj()));
        return key.firstElement().Long();
    }
};

TEST_F(S2KeyGeneratorTest, GetS2KeysFromSubobjectWithArrayOfGeoAndNonGeoSubobjects) {
    BSONObj keyPattern = fromjson("{'a.b.nongeo': 1, 'a.b.geo': '2dsphere'}");
    BSONObj genKeysFrom = fromjson(
        "{a: {b: [{nongeo: 1, geo: {type: 'Point', coordinates: [0, 0]}}, "
        "{nongeo: 2, geo: {type: 'Point', coordinates: [3, 3]}}]}}");
    BSONObj infoObj =
        fromjson("{key: {'a.b.nongeo': 1, 'a.b.geo': '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             genKeysFrom,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString1(key_string::Version::kLatestVersion,
                                       BSON("" << 1 << "" << getCellID(0, 0)),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString2(key_string::Version::kLatestVersion,
                                       BSON("" << 1 << "" << getCellID(3, 3)),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString3(key_string::Version::kLatestVersion,
                                       BSON("" << 2 << "" << getCellID(0, 0)),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString4(key_string::Version::kLatestVersion,
                                       BSON("" << 2 << "" << getCellID(3, 3)),
                                       Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{
        keyString1.release(), keyString2.release(), keyString3.release(), keyString4.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{{1U}, {1U}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, GetS2KeysFromArrayOfNonGeoSubobjectsWithArrayValues) {
    BSONObj keyPattern = fromjson("{'a.nongeo': 1, geo: '2dsphere'}");
    BSONObj genKeysFrom = fromjson(
        "{a: [{nongeo: [1, 2]}, {nongeo: [2, 3]}], "
        "geo: {type: 'Point', coordinates: [0, 0]}}");
    BSONObj infoObj =
        fromjson("{key: {'a.nongeo': 1, geo: '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             genKeysFrom,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString1(key_string::Version::kLatestVersion,
                                       BSON("" << 1 << "" << getCellID(0, 0)),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString2(key_string::Version::kLatestVersion,
                                       BSON("" << 2 << "" << getCellID(0, 0)),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString3(key_string::Version::kLatestVersion,
                                       BSON("" << 3 << "" << getCellID(0, 0)),
                                       Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString1.release(), keyString2.release(), keyString3.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{{0U, 1U}, MultikeyComponents{}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, GetS2KeysFromMultiPointInGeoField) {
    BSONObj keyPattern = fromjson("{nongeo: 1, geo: '2dsphere'}");
    BSONObj genKeysFrom =
        fromjson("{nongeo: 1, geo: {type: 'MultiPoint', coordinates: [[0, 0], [1, 0], [1, 1]]}}");
    BSONObj infoObj = fromjson("{key: {nongeo: 1, geo: '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             genKeysFrom,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    const bool multiPoint = true;
    key_string::HeapBuilder keyString1(key_string::Version::kLatestVersion,
                                       BSON("" << 1 << "" << getCellID(0, 0, multiPoint)),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString2(key_string::Version::kLatestVersion,
                                       BSON("" << 1 << "" << getCellID(1, 0, multiPoint)),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString3(key_string::Version::kLatestVersion,
                                       BSON("" << 1 << "" << getCellID(1, 1, multiPoint)),
                                       Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString1.release(), keyString2.release(), keyString3.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, {0U}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationAppliedToNonGeoStringFieldAfterGeoField) {
    BSONObj obj = fromjson("{a: {type: 'Point', coordinates: [0, 0]}, b: 'string'}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', b: 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', b: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << getCellID(0, 0) << ""
                                              << "gnirts"),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, MultikeyComponents{}},
                             actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationAppliedToNonGeoStringFieldBeforeGeoField) {
    BSONObj obj = fromjson("{a: 'string', b: {type: 'Point', coordinates: [0, 0]}}");
    BSONObj keyPattern = fromjson("{a: 1, b: '2dsphere'}");
    BSONObj infoObj = fromjson("{key: {a: 1, b: '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << "gnirts"
                                              << "" << getCellID(0, 0)),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, MultikeyComponents{}},
                             actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationAppliedToAllNonGeoStringFields) {
    BSONObj obj = fromjson("{a: 'string', b: {type: 'Point', coordinates: [0, 0]}, c: 'string2'}");
    BSONObj keyPattern = fromjson("{a: 1, b: '2dsphere', c: 1}");
    BSONObj infoObj = fromjson("{key: {a: 1, b: '2dsphere', c: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << "gnirts"
                                              << "" << getCellID(0, 0) << ""
                                              << "2gnirts"),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(
        MultikeyPaths{MultikeyComponents{}, MultikeyComponents{}, MultikeyComponents{}},
        actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationAppliedToNonGeoStringFieldWithMultiplePathComponents) {
    BSONObj obj = fromjson("{a: {type: 'Point', coordinates: [0, 0]}, b: {c: {d: 'string'}}}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', 'b.c.d': 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', 'b.c.d': 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << getCellID(0, 0) << ""
                                              << "gnirts"),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, MultikeyComponents{}},
                             actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationAppliedToStringsInArray) {
    BSONObj obj = fromjson("{a: {type: 'Point', coordinates: [0, 0]}, b: ['string', 'string2']}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', b: 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', b: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString1(key_string::Version::kLatestVersion,
                                       BSON("" << getCellID(0, 0) << ""
                                               << "gnirts"),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString2(key_string::Version::kLatestVersion,
                                       BSON("" << getCellID(0, 0) << ""
                                               << "2gnirts"),
                                       Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString1.release(), keyString2.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, {0U}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationAppliedToStringsInAllArrays) {
    BSONObj obj = fromjson(
        "{a: {type: 'Point', coordinates: [0, 0]}, b: ['string', 'string2'], c: ['abc', 'def']}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', b: 1, c: 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', b: 1, c: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString1(key_string::Version::kLatestVersion,
                                       BSON("" << getCellID(0, 0) << ""
                                               << "gnirts"
                                               << ""
                                               << "cba"),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString2(key_string::Version::kLatestVersion,
                                       BSON("" << getCellID(0, 0) << ""
                                               << "gnirts"
                                               << ""
                                               << "fed"),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString3(key_string::Version::kLatestVersion,
                                       BSON("" << getCellID(0, 0) << ""
                                               << "2gnirts"
                                               << ""
                                               << "cba"),
                                       Ordering::make(BSONObj()));
    key_string::HeapBuilder keyString4(key_string::Version::kLatestVersion,
                                       BSON("" << getCellID(0, 0) << ""
                                               << "2gnirts"
                                               << ""
                                               << "fed"),
                                       Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{
        keyString1.release(), keyString2.release(), keyString3.release(), keyString4.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, {0U}, {0U}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationDoesNotAffectNonStringFields) {
    BSONObj obj = fromjson("{a: {type: 'Point', coordinates: [0, 0]}, b: 5}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', b: 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', b: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << getCellID(0, 0) << "" << 5),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, MultikeyComponents{}},
                             actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, CollationAppliedToStringsInNestedObjects) {
    BSONObj obj = fromjson("{a: {type: 'Point', coordinates: [0, 0]}, b: {c: 'string'}}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', b: 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', b: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    index2dsphere::initialize2dsphereParams(infoObj, &collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << getCellID(0, 0) << "" << BSON("c" << "gnirts")),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, MultikeyComponents{}},
                             actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, NoCollation) {
    BSONObj obj = fromjson("{a: {type: 'Point', coordinates: [0, 0]}, b: 'string'}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', b: 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', b: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    const CollatorInterface* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << getCellID(0, 0) << ""
                                              << "string"),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, MultikeyComponents{}},
                             actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, EmptyArrayForLeadingFieldIsConsideredMultikey) {
    BSONObj obj = fromjson("{a: [], b: {type: 'Point', coordinates: [0, 0]}}");
    BSONObj keyPattern = fromjson("{a: 1, b: '2dsphere'}");
    BSONObj infoObj = fromjson("{key: {a: 1, b: '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    const CollatorInterface* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << BSONUndefined << "" << getCellID(0, 0)),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{{0U}, MultikeyComponents{}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, EmptyArrayForTrailingFieldIsConsideredMultikey) {
    BSONObj obj = fromjson("{a: {type: 'Point', coordinates: [0, 0]}, b: []}");
    BSONObj keyPattern = fromjson("{a: '2dsphere', b: 1}");
    BSONObj infoObj = fromjson("{key: {a: '2dsphere', a: 1}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    const CollatorInterface* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << getCellID(0, 0) << "" << BSONUndefined),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{MultikeyComponents{}, {0U}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, SingleElementTrailingArrayIsConsideredMultikey) {
    BSONObj obj = fromjson("{a: {c: [99]}, b: {type: 'Point', coordinates: [0, 0]}}");
    BSONObj keyPattern = fromjson("{'a.c': 1, b: '2dsphere'}");
    BSONObj infoObj = fromjson("{key: {'a.c': 1, b: '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    const CollatorInterface* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << 99 << "" << getCellID(0, 0)),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{{1U}, MultikeyComponents{}}, actualMultikeyPaths);
}

TEST_F(S2KeyGeneratorTest, MidPathSingleElementArrayIsConsideredMultikey) {
    BSONObj obj = fromjson("{a: [{c: 99}], b: {type: 'Point', coordinates: [0, 0]}}");
    BSONObj keyPattern = fromjson("{'a.c': 1, b: '2dsphere'}");
    BSONObj infoObj = fromjson("{key: {'a.c': 1, b: '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    const CollatorInterface* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    KeyStringSet actualKeys;
    MultikeyPaths actualMultikeyPaths;
    index2dsphere::getS2Keys(allocator,
                             obj,
                             keyPattern,
                             params,
                             &actualKeys,
                             &actualMultikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);

    key_string::HeapBuilder keyString(key_string::Version::kLatestVersion,
                                      BSON("" << 99 << "" << getCellID(0, 0)),
                                      Ordering::make(BSONObj()));
    KeyStringSet expectedKeys{keyString.release()};

    ASSERT_TRUE(areKeysetsEqual(expectedKeys, actualKeys));
    assertMultikeyPathsEqual(MultikeyPaths{{0U}, MultikeyComponents{}}, actualMultikeyPaths);
}

// Test which verifies that the rounding functions used by s2 follow 'round to even' rounding
// behavior.
TEST_F(S2KeyGeneratorTest, VerifyS2RoundingBehavior) {
    const double roundDownToEven = 2.5;
    ASSERT_EQ(2, MathUtil::FastIntRound(roundDownToEven));
    ASSERT_EQ(2LL, MathUtil::FastInt64Round(roundDownToEven));

    const double roundUpToEven = 3.5;
    ASSERT_EQ(4, MathUtil::FastIntRound(roundUpToEven));
    ASSERT_EQ(4LL, MathUtil::FastInt64Round(roundUpToEven));

    const double roundDownToEvenNegative = -3.5;
    ASSERT_EQ(-4, MathUtil::FastIntRound(roundDownToEvenNegative));
    ASSERT_EQ(-4LL, MathUtil::FastInt64Round(roundDownToEvenNegative));

    const double roundUpToEvenNegative = -2.5;
    ASSERT_EQ(-2, MathUtil::FastIntRound(roundUpToEvenNegative));
    ASSERT_EQ(-2LL, MathUtil::FastInt64Round(roundUpToEvenNegative));

    const double point = 944920918.5;
    ASSERT_EQ(944920918, MathUtil::FastIntRound(point));
    ASSERT_EQ(944920918LL, MathUtil::FastInt64Round(point));
}

// A GeometryCollection containing a strict-winding polygon must not crash the server during
// 2dsphere index key generation. getNativeCRS() returns STRICT_SPHERE for such a collection, which
// triggers the "don't index big polygon" guard in S2GetKeysForElement before any null s2Polygon is
// dereferenced.
TEST_F(S2KeyGeneratorTest, StrictWindingPolygonInGeometryCollectionRejectsGracefully) {
    BSONObj keyPattern = fromjson("{geo: '2dsphere'}");
    BSONObj infoObj = fromjson("{key: {geo: '2dsphere'}, '2dsphereIndexVersion': 3}");
    S2IndexingParams params;
    const CollatorInterface* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    BSONObj doc = fromjson(
        "{geo: {type: 'GeometryCollection', geometries: ["
        "  {type: 'Polygon', coordinates: [[[0,0],[5,0],[5,5],[0,5],[0,0]]],"
        "   crs: {type: 'name', properties:"
        "         {name: 'urn:x-mongodb:crs:strictwinding:EPSG:4326'}}}"
        "]}}");

    KeyStringSet keys;
    MultikeyPaths multikeyPaths;
    ASSERT_THROWS_CODE(
        index2dsphere::getS2Keys(allocator,
                                 doc,
                                 keyPattern,
                                 params,
                                 &keys,
                                 &multikeyPaths,
                                 key_string::Version::kLatestVersion,
                                 SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                                 Ordering::make(BSONObj()),
                                 /*maxKeyBytes=*/0),
        DBException,
        16755);
}

// Regression test: a v4 2dsphere index with a strict-winding Polygon whose "coordinates" field is
// a scalar (not an array) must not crash the server. The v4 parse path tries GeoJSON first; when
// that fails it falls back to legacy point parsing. A bug left _polygon partially initialized
// (bigPolygon allocated but _loop == nullptr), which caused a null dereference in
// BigSimplePolygon::GetCapBound() during index key generation.
TEST_F(S2KeyGeneratorTest, V4IndexStrictWindingPolygonWithScalarCoordinatesAndLegacyPointFields) {
    BSONObj keyPattern = fromjson("{loc: '2dsphere'}");
    BSONObj infoObj = fromjson("{key: {loc: '2dsphere'}, '2dsphereIndexVersion': 4}");
    S2IndexingParams params;
    const CollatorInterface* collator = nullptr;
    index2dsphere::initialize2dsphereParams(infoObj, collator, &params);

    // The document has numeric first-two fields (triggers legacy point fallback in v4),
    // type Polygon with strict-winding CRS, and a non-array "coordinates" field.
    BSONObj doc = fromjson(
        "{loc: {a: 1, b: 2, type: 'Polygon',"
        " crs: {type: 'name', properties:"
        "       {name: 'urn:x-mongodb:crs:strictwinding:EPSG:4326'}},"
        " coordinates: 0}}");

    KeyStringSet keys;
    MultikeyPaths multikeyPaths;
    // GeoJSON parsing fails (coordinates is not an array), _polygon is reset, legacy point
    // fallback succeeds on the numeric first-two fields {a:1, b:2} — one key generated.
    index2dsphere::getS2Keys(allocator,
                             doc,
                             keyPattern,
                             params,
                             &keys,
                             &multikeyPaths,
                             key_string::Version::kLatestVersion,
                             SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                             Ordering::make(BSONObj()),
                             /*maxKeyBytes=*/0);
    ASSERT_EQUALS(1U, keys.size());
}

// Every key generated for a document re-encodes the non-array fields of the index, and the keys of
// array fields are combined with the keys of the other fields. This test validates that the key
// generation byte limit is enforced.
TEST_F(S2KeyGeneratorTest, NonGeoFieldRepeatedInEveryKeyExceedsByteLimit) {
    const size_t bigBytes = 64 * 1024;
    const size_t arrLen = 100;
    const size_t maxKeyBytes = 100 * 1024;

    BSONObj keyPattern = fromjson("{loc: '2dsphere', big: 1, arr: 1}");
    BSONObj obj = BSON("loc" << makePoint(0, 0) << "big" << std::string(bigBytes, 'x') << "arr"
                             << makeIntArray(arrLen));

    ASSERT_THROWS_CODE(getS2KeysWithByteLimit(allocator, obj, keyPattern, maxKeyBytes),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST_F(S2KeyGeneratorTest, SingleKeyByteLimit) {
    BSONObj keyPattern = fromjson("{loc: '2dsphere', big: 1}");
    BSONObj obj = BSON("loc" << makePoint(0, 0) << "big" << std::string(1000, 'x'));

    const auto keys = getS2KeysWithByteLimit(allocator, obj, keyPattern, /*maxKeyBytes=*/0);
    EXPECT_EQ(1U, keys.size());
    const size_t keyBytes = totalKeyBytes(keys);

    EXPECT_EQ(1U, getS2KeysWithByteLimit(allocator, obj, keyPattern, keyBytes).size());
    ASSERT_THROWS_CODE(getS2KeysWithByteLimit(allocator, obj, keyPattern, keyBytes - 1),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST_F(S2KeyGeneratorTest, SmallKeysDoNotExceedByteLimit) {
    // The keys are small, so a realistic limit is not exceeded however many there are.
    const auto keys =
        getS2KeysWithByteLimit(allocator,
                               BSON("loc" << makePoint(0, 0) << "arr" << makeIntArray(500)),
                               fromjson("{loc: '2dsphere', arr: 1}"),
                               1024 * 1024);
    EXPECT_GT(keys.size(), 0U);
}

}  // namespace
