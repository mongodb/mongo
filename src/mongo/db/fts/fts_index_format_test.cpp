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


#include <memory>
#include <set>

#include <fmt/format.h>

// IWYU pragma: no_include "boost/container/detail/flat_tree.hpp"
#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/string_data.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/bson/util/builder.h"
#include "mongo/db/fts/fts_index_format.h"
#include "mongo/db/fts/fts_spec.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <boost/container/flat_set.hpp>
#include <boost/container/vector.hpp>
#include <boost/move/utility_core.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest


namespace mongo {

namespace fts {

using std::string;
using unittest::assertGet;

namespace {

// Returns the number of bytes that the key generator charges against its byte limit for 'keys'.
size_t totalKeyBytes(const KeyStringSet& keys) {
    size_t total = 0;
    for (const auto& key : keys) {
        total += key.getSize() - 1;
    }
    return total;
}

KeyStringSet getKeysWithByteLimit(const FTSSpec& spec, const BSONObj& obj, size_t maxKeyBytes) {
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            obj,
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            maxKeyBytes);
    return keys;
}

// A document that generates more than one key, used to check the boundaries of the byte limit.
struct MultiKeyByteLimitCase {
    std::string name;
    BSONObj keyPattern;
    BSONObj obj;
};

std::vector<MultiKeyByteLimitCase> multiKeyByteLimitCases() {
    return {
        {"NonTextPrefixField",
         BSON("x" << 1 << "data" << "text"),
         BSON("x" << std::string(1000, 'x') << "data" << "alpha beta gamma delta")},
        {"NonTextSuffixField",
         BSON("data" << "text" << "x" << 1),
         BSON("x" << std::string(1000, 'x') << "data" << "alpha beta gamma delta")},
        {"NonTextPrefixAndSuffixFields",
         BSON("x" << 1 << "data" << "text" << "y" << 1),
         BSON("x" << std::string(1000, 'x') << "y" << std::string(1000, 'y') << "data"
                  << "alpha beta gamma delta")},
    };
}

struct FTSIndexFormatByteLimitTest : public testing::TestWithParam<MultiKeyByteLimitCase> {};

INSTANTIATE_TEST_SUITE_P(MultiKeyDocuments,
                         FTSIndexFormatByteLimitTest,
                         testing::ValuesIn(multiKeyByteLimitCases()),
                         [](const testing::TestParamInfo<MultiKeyByteLimitCase>& info) {
                             return info.param.name;
                         });

TEST_P(FTSIndexFormatByteLimitTest, BoundariesOfByteLimit) {
    const auto& obj = GetParam().obj;
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << GetParam().keyPattern))));

    // A limit of zero disables the check.
    const auto keys = getKeysWithByteLimit(spec, obj, /*maxKeyBytes=*/0);
    ASSERT_GT(keys.size(), 1U);

    const size_t totalBytes = totalKeyBytes(keys);
    size_t largestKeyBytes = 0;
    for (const auto& key : keys) {
        largestKeyBytes = std::max<size_t>(largestKeyBytes, key.getSize() - 1);
    }

    // A limit equal to the total size of all of the keys is not exceeded.
    EXPECT_EQ(keys.size(), getKeysWithByteLimit(spec, obj, totalBytes).size());

    // One byte short of the total is exceeded by the last key.
    ASSERT_THROWS_CODE(getKeysWithByteLimit(spec, obj, totalBytes - 1),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);

    // The limit applies to the sum across keys, not to each key on its own: a limit that fits the
    // largest key is still exceeded once the other keys are generated.
    ASSERT_THROWS_CODE(getKeysWithByteLimit(spec, obj, largestKeyBytes),
                       DBException,
                       ErrorCodes::CannotBuildIndexKeys);
}

}  // namespace

TEST(FTSIndexFormat, Simple1) {
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << BSON("data" << "text")))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << "cat sat"),
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);

    ASSERT_EQUALS(2U, keys.size());
    for (auto& keyString : keys) {
        auto key = key_string::toBson(keyString, Ordering::make(BSONObj()));
        ASSERT_EQUALS(2, key.nFields());
        ASSERT_EQUALS(BSONType::string, key.firstElement().type());
    }
}

TEST(FTSIndexFormat, ExtraBack1) {
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << BSON("data" << "text"
                                                                      << "x" << 1)))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << "cat"
                                        << "x" << 5),
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);

    ASSERT_EQUALS(1U, keys.size());
    auto key = key_string::toBson(*keys.begin(), Ordering::make(BSONObj()));
    ASSERT_EQUALS(3, key.nFields());
    BSONObjIterator i(key);
    ASSERT_EQUALS(StringData("cat"), i.next().valueStringDataSafe());
    ASSERT(i.next().numberDouble() > 0);
    ASSERT_EQUALS(5, i.next().numberInt());
}

TEST(FTSIndexFormat, ExtraFront1) {
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << BSON("x" << 1 << "data"
                                                                   << "text")))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << "cat"
                                        << "x" << 5),
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);

    ASSERT_EQUALS(1U, keys.size());
    auto key = key_string::toBson(*keys.begin(), Ordering::make(BSONObj()));
    ASSERT_EQUALS(3, key.nFields());
    BSONObjIterator i(key);
    ASSERT_EQUALS(5, i.next().numberInt());
    ASSERT_EQUALS(StringData("cat"), i.next().valueStringDataSafe());
    ASSERT(i.next().numberDouble() > 0);
}

TEST(FTSIndexFormat, StopWords1) {
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << BSON("data" << "text")))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys1;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << "computer"),
                            &keys1,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);
    ASSERT_EQUALS(1U, keys1.size());

    KeyStringSet keys2;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << "any computer"),
                            &keys2,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);
    ASSERT_EQUALS(1U, keys2.size());
}

/**
 * Helper function to compare keys returned in getKeys() result
 * with expected values.
 */
void assertEqualsIndexKeys(std::set<std::string>& expectedKeys, const KeyStringSet& keys) {
    ASSERT_EQUALS(expectedKeys.size(), keys.size());
    for (auto& keyString : keys) {
        auto key = key_string::toBson(keyString, Ordering::make(BSONObj()));
        ASSERT_EQUALS(2, key.nFields());
        ASSERT_EQUALS(BSONType::string, key.firstElement().type());
        string s = key.firstElement().String();
        std::set<string>::const_iterator j = expectedKeys.find(s);
        if (j == expectedKeys.end()) {
            str::stream ss;
            ss << "unexpected key " << s << " in FTSIndexFormat::getKeys result. "
               << "expected keys:";
            for (std::set<string>::const_iterator k = expectedKeys.begin(); k != expectedKeys.end();
                 ++k) {
                ss << "\n    " << *k;
            }
            FAIL(std::string(ss));
        }
    }
}

/**
 * Tests keys for long terms using text index version 1.
 * Terms that are too long are not truncated in version 1.
 */
TEST(FTSIndexFormat, LongWordsTextIndexVersion1) {
    FTSSpec spec(assertGet(
        FTSSpec::fixSpec(BSON("key" << BSON("data" << "text") << "textIndexVersion" << 1))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    string longPrefix(1024U, 'a');
    // "aaa...aaacat"
    string longWordCat = longPrefix + "cat";
    // "aaa...aaasat"
    string longWordSat = longPrefix + "sat";
    string text = str::stream() << longWordCat << " " << longWordSat;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << text),
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);

    // Hard-coded expected computed keys for future-proofing.
    std::set<string> expectedKeys;
    // cat
    expectedKeys.insert(longWordCat);
    // sat
    expectedKeys.insert(longWordSat);

    assertEqualsIndexKeys(expectedKeys, keys);
}

/**
 * Tests keys for long terms using text index version 2.
 * In version 2, long terms (longer than 32 characters)
 * are hashed with murmur3 and appended to the first 32
 * characters of the term to form the index key.
 */
TEST(FTSIndexFormat, LongWordTextIndexVersion2) {
    FTSSpec spec(assertGet(
        FTSSpec::fixSpec(BSON("key" << BSON("data" << "text") << "textIndexVersion" << 2))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    string longPrefix(1024U, 'a');
    // "aaa...aaacat"
    string longWordCat = longPrefix + "cat";
    // "aaa...aaasat"
    string longWordSat = longPrefix + "sat";
    // "aaa...aaamongodbfts"
    string longWordMongoDBFts = longPrefix + "mongodbfts";
    string text = str::stream() << longWordCat << " " << longWordSat << " " << longWordMongoDBFts;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << text),
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);

    // Hard-coded expected computed keys for future-proofing.
    std::set<string> expectedKeys;
    // cat
    expectedKeys.insert("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab8e78455d827ebb87cbe87f392bf45f6");
    // sat
    expectedKeys.insert("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaf2d6f58bb3b81b97e611ae7ccac6dea7");
    // mongodbfts
    expectedKeys.insert("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaae1d6b34f5d9c92acecd8cce32f747b27");

    assertEqualsIndexKeys(expectedKeys, keys);
}

/**
 * Tests keys for long terms using text index version 3.
 * In version 3, long terms (longer than 256 characters)
 * are hashed with md5 and appended to the first 224
 * characters of the term to form the index key.
 */
TEST(FTSIndexFormat, LongWordTextIndexVersion3) {
    FTSSpec spec(assertGet(
        FTSSpec::fixSpec(BSON("key" << BSON("data" << "text") << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    string longPrefix(1024U, 'a');
    // "aaa...aaacat"
    string longWordCat = longPrefix + "cat";
    // "aaa...aaasat"
    string longWordSat = longPrefix + "sat";
    string text = str::stream() << longWordCat << " " << longWordSat;
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            BSON("data" << text),
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);

    // Hard-coded expected computed keys for future-proofing.
    std::set<string> expectedKeys;
    // cat
    expectedKeys.insert(
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa256a476d3197f1d31d1834fe91b9ef46");
    // sat
    expectedKeys.insert(
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab8c685737a761255443de66dae5d7d0a");

    assertEqualsIndexKeys(expectedKeys, keys);
}

TEST(FTSIndexFormat, GetKeysWithLeadingEmptyArrayThrows) {
    BSONObj keyPattern = fromjson("{'a.b': 1, data: 'text'}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    BSONObj objToIndex = fromjson("{a: {b: []}, data: 'foo'}");
    ASSERT_THROWS_CODE(FTSIndexFormat::getKeys(allocator,
                                               spec,
                                               objToIndex,
                                               &keys,
                                               key_string::Version::kLatestVersion,
                                               Ordering::make(BSONObj()),
                                               /*maxKeyBytes=*/0),
                       AssertionException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST(FTSIndexFormat, GetKeysWithTrailingEmptyArrayThrows) {
    BSONObj keyPattern = fromjson("{data: 'text', 'a.b': 1}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    BSONObj objToIndex = fromjson("{a: {b: []}, data: 'foo'}");
    ASSERT_THROWS_CODE(FTSIndexFormat::getKeys(allocator,
                                               spec,
                                               objToIndex,
                                               &keys,
                                               key_string::Version::kLatestVersion,
                                               Ordering::make(BSONObj()),
                                               /*maxKeyBytes=*/0),
                       AssertionException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST(FTSIndexFormat, GetKeysWithLeadingSingleElementArrayThrows) {
    BSONObj keyPattern = fromjson("{'a.b': 1, data: 'text'}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    BSONObj objToIndex = fromjson("{a: [{b: 9}], data: 'foo'}");
    ASSERT_THROWS_CODE(FTSIndexFormat::getKeys(allocator,
                                               spec,
                                               objToIndex,
                                               &keys,
                                               key_string::Version::kLatestVersion,
                                               Ordering::make(BSONObj()),
                                               /*maxKeyBytes=*/0),
                       AssertionException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST(FTSIndexFormat, GetKeysWithTrailingSingleElementArrayThrows) {
    BSONObj keyPattern = fromjson("{data: 'text', 'a.b': 1}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    BSONObj objToIndex = fromjson("{a: [{b: 9}], data: 'foo'}");
    ASSERT_THROWS_CODE(FTSIndexFormat::getKeys(allocator,
                                               spec,
                                               objToIndex,
                                               &keys,
                                               key_string::Version::kLatestVersion,
                                               Ordering::make(BSONObj()),
                                               /*maxKeyBytes=*/0),
                       AssertionException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST(FTSIndexFormat, GetKeysWithMultiElementArrayThrows) {
    BSONObj keyPattern = fromjson("{'a.b': 1, 'a.c': 'text'}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    BSONObj objToIndex = fromjson("{a: [{b: 9, c: 'foo'}, {b: 10, c: 'bar'}]}");
    ASSERT_THROWS_CODE(FTSIndexFormat::getKeys(allocator,
                                               spec,
                                               objToIndex,
                                               &keys,
                                               key_string::Version::kLatestVersion,
                                               Ordering::make(BSONObj()),
                                               /*maxKeyBytes=*/0),
                       AssertionException,
                       ErrorCodes::CannotBuildIndexKeys);
}

TEST(FTSIndexFormat, GetKeysWithPositionalPathAllowed) {
    BSONObj keyPattern = fromjson("{'a.0': 1, 'a.b': 'text'}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    BSONObj objToIndex = fromjson("{a: [{b: 'foo'}, {b: 'bar'}]}");
    FTSIndexFormat::getKeys(allocator,
                            spec,
                            objToIndex,
                            &keys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);
    ASSERT_EQ(2U, keys.size());

    {
        auto key = key_string::toBson(*keys.begin(), Ordering::make(BSONObj()));
        ASSERT_EQ(3, key.nFields());
        BSONObjIterator it{key};
        ASSERT_BSONELT_EQ(it.next(), fromjson("{'': {b: 'foo'}}").firstElement());
        ASSERT_BSONELT_EQ(it.next(), fromjson("{'': 'bar'}").firstElement());
    }

    {
        auto next = ++keys.begin();
        auto key = key_string::toBson(*next, Ordering::make(BSONObj()));
        ASSERT_EQ(3, key.nFields());
        BSONObjIterator it{key};
        ASSERT_BSONELT_EQ(it.next(), fromjson("{'': {b: 'foo'}}").firstElement());
        ASSERT_BSONELT_EQ(it.next(), fromjson("{'': 'foo'}").firstElement());
    }
}

TEST(FTSIndexFormat, GetKeysLegacyWithEmbeddedDots) {
    // Legacy behavior: fields with embedded dots in the prefix/suffix are indexed.
    BSONObj keyPattern = fromjson("{'field.with.dots': 1, 'content': 'text'}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);

    KeyStringSet legacyKeys;
    KeyStringSet currentKeys;

    // Document with literal field name containing dots.
    BSONObj objToIndex = fromjson(
        "{\"field.with.dots\": 99, content: 'searchable text', field: {with: {dots: 42}}}");

    FTSIndexFormat::getKeysLegacy_forValidationOnly(allocator,
                                                    spec,
                                                    objToIndex,
                                                    &legacyKeys,
                                                    key_string::Version::kLatestVersion,
                                                    Ordering::make(BSONObj()),
                                                    boost::none);

    FTSIndexFormat::getKeys(allocator,
                            spec,
                            objToIndex,
                            &currentKeys,
                            key_string::Version::kLatestVersion,
                            Ordering::make(BSONObj()),
                            /*maxKeyBytes=*/0);

    // Both should generate keys (for 'searchable' and 'text').
    ASSERT_EQ(2U, legacyKeys.size());
    ASSERT_EQ(2U, currentKeys.size());

    // Check the prefix field value differs.
    auto legacyKey = key_string::toBson(*legacyKeys.begin(), Ordering::make(BSONObj()));
    auto currentKey = key_string::toBson(*currentKeys.begin(), Ordering::make(BSONObj()));

    // Legacy should have 99 (literal field), current should have 42 (nested field).
    ASSERT_EQ(3, legacyKey.nFields());
    ASSERT_EQ(3, currentKey.nFields());

    BSONObjIterator legacyIt{legacyKey};
    BSONObjIterator currentIt{currentKey};

    // First element is the prefix field.
    ASSERT_EQ(99, legacyIt.next().numberInt());
    ASSERT_EQ(42, currentIt.next().numberInt());
}

TEST(FTSIndexFormat, GetKeysLegacyWithSuffixField) {
    // Test legacy behavior with suffix fields containing dots.
    BSONObj keyPattern = fromjson("{'text': 'text', 'suffix.field': 1}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);

    KeyStringSet legacyKeys;
    BSONObj objToIndex =
        fromjson("{\"suffix.field\": 'literal', text: 'content', suffix: {field: 'nested'}}");

    FTSIndexFormat::getKeysLegacy_forValidationOnly(allocator,
                                                    spec,
                                                    objToIndex,
                                                    &legacyKeys,
                                                    key_string::Version::kLatestVersion,
                                                    Ordering::make(BSONObj()),
                                                    boost::none);

    ASSERT_EQ(1U, legacyKeys.size());

    auto key = key_string::toBson(*legacyKeys.begin(), Ordering::make(BSONObj()));
    ASSERT_EQ(3, key.nFields());

    BSONObjIterator it{key};
    it.next();  // Skip term
    it.next();  // Skip weight

    // Suffix field should be 'literal' (from literal field name).
    ASSERT_EQ(std::string("literal"), it.next().String());
}

TEST(FTSIndexFormat, GetKeysLegacyMultiplePrefixFields) {
    // Test with multiple prefix fields, some with embedded dots.
    BSONObj keyPattern = fromjson("{'a': 1, 'b.c': 1, 'd': 'text'}");
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << keyPattern << "textIndexVersion" << 3))));
    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);

    KeyStringSet legacyKeys;
    BSONObj objToIndex = fromjson("{a: 1, \"b.c\": 2, d: 'word', b: {c: 3}}");

    FTSIndexFormat::getKeysLegacy_forValidationOnly(allocator,
                                                    spec,
                                                    objToIndex,
                                                    &legacyKeys,
                                                    key_string::Version::kLatestVersion,
                                                    Ordering::make(BSONObj()),
                                                    boost::none);

    ASSERT_EQ(1U, legacyKeys.size());

    auto key = key_string::toBson(*legacyKeys.begin(), Ordering::make(BSONObj()));
    ASSERT_EQ(4, key.nFields());  // a, b.c, term, weight

    BSONObjIterator it{key};
    ASSERT_EQ(1, it.next().numberInt());  // a
    ASSERT_EQ(2, it.next().numberInt());  // b.c (legacy finds literal field)
}

// One key is generated per unique term, and every key re-encodes the non-text fields of the index.
// This validates that the key generation byte limit is enforced.
TEST(FTSIndexFormat, NonTextFieldRepeatedInEveryKeyExceedsByteLimit) {
    const size_t bigBytes = 64 * 1024;
    const size_t numTerms = 100;
    const size_t maxKeyBytes = 100 * 1024;

    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << BSON("x" << 1 << "data" << "text")))));

    std::string text;
    for (size_t i = 0; i < numTerms; ++i) {
        text += "term" + std::to_string(i) + " ";
    }

    SharedBufferFragmentBuilder allocator(BufBuilder::kDefaultInitSizeBytes);
    KeyStringSet keys;
    ASSERT_THROWS_CODE(
        FTSIndexFormat::getKeys(allocator,
                                spec,
                                BSON("x" << std::string(bigBytes, 'x') << "data" << text),
                                &keys,
                                key_string::Version::kLatestVersion,
                                Ordering::make(BSONObj()),
                                maxKeyBytes),
        DBException,
        ErrorCodes::CannotBuildIndexKeys);
}

TEST(FTSIndexFormat, ManyTermsWithoutLargeFieldsDoNotExceedByteLimit) {
    const size_t numTerms = 500;
    FTSSpec spec(assertGet(FTSSpec::fixSpec(BSON("key" << BSON("x" << 1 << "data" << "text")))));

    std::string text;
    for (size_t i = 0; i < numTerms; ++i) {
        text += "term" + std::to_string(i) + " ";
    }

    // The keys are small, so a realistic limit is not exceeded however many terms there are.
    const auto keys = getKeysWithByteLimit(spec, BSON("x" << 1 << "data" << text), 1024 * 1024);
    EXPECT_GT(keys.size(), 0U);
}

}  // namespace fts
}  // namespace mongo
