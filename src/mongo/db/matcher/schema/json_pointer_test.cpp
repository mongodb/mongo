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

#include "mongo/base/string_data.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/matcher/schema/json_pointer.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/bson_test_util.h"
#include "mongo/unittest/framework.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/timer.h"

#include <algorithm>
#include <string>
#include <string_view>

#if defined(__linux__)
#include <ctime>
#endif

namespace mongo {
namespace {

template <class T>
void assertPointerEvaluatesTo(std::string pointerStr,
                              BSONObj toTest,
                              std::string testKey,
                              T testValue) {
    auto testObj = BSON(testKey << testValue);
    auto elt = testObj[testKey];
    auto pointer = JSONPointer(pointerStr);
    ASSERT_BSONELT_EQ(pointer.evaluate(toTest), elt);
}

TEST(JSONPointerTest, ParseInterestingCharacterFields) {
    BSONObj obj = BSON("" << 1 << "c%d" << 2 << "e^f" << 3 << "g|h" << 4 << "i\\\\j" << 5 << "k\"l"
                          << 6 << " " << 7);
    assertPointerEvaluatesTo("/", obj, "", 1);
    assertPointerEvaluatesTo("/c%d", obj, "c%d", 2);
    assertPointerEvaluatesTo("/e^f", obj, "e^f", 3);
    assertPointerEvaluatesTo("/g|h", obj, "g|h", 4);
    assertPointerEvaluatesTo("/i\\\\j", obj, "i\\\\j", 5);
    assertPointerEvaluatesTo("/k\"l", obj, "k\"l", 6);
    assertPointerEvaluatesTo("/ ", obj, " ", 7);
}

TEST(JSONPointerTest, EscapeCharacterParse) {
    BSONObj obj = BSON("a/b" << 1 << "m~n" << 2 << "o~/~p" << 3 << "~1" << 4 << "~00" << 5
                             << "test~0~//1~0" << 6);
    assertPointerEvaluatesTo("/a~1b", obj, "a/b", 1);
    assertPointerEvaluatesTo("/m~0n", obj, "m~n", 2);
    assertPointerEvaluatesTo("/o~0~1~0p", obj, "o~/~p", 3);
    assertPointerEvaluatesTo("/~01", obj, "~1", 4);
    assertPointerEvaluatesTo("/~000", obj, "~00", 5);
    assertPointerEvaluatesTo("/test~00~0~1~11~00", obj, "test~0~//1~0", 6);
}

TEST(JSONPointerTest, EscapeSequencesDecodeLeftToRight) {
    BSONObj obj =
        BSON("~/" << 1 << "/~" << 2 << "/0" << 3 << "~~" << 4 << "//" << 5 << "~1~0" << 6);
    assertPointerEvaluatesTo("/~0~1", obj, "~/", 1);
    assertPointerEvaluatesTo("/~1~0", obj, "/~", 2);
    assertPointerEvaluatesTo("/~10", obj, "/0", 3);
    assertPointerEvaluatesTo("/~0~0", obj, "~~", 4);
    assertPointerEvaluatesTo("/~1~1", obj, "//", 5);
    assertPointerEvaluatesTo("/~01~00", obj, "~1~0", 6);
}

TEST(JSONPointerTest, EscapesAreDecodedPerSegment) {
    JSONPointer pointer("/a~1b/c~0d/~01");
    auto ref = pointer.toFieldRef();
    ASSERT_EQ(ref.numParts(), 3U);
    ASSERT_EQ(ref.getPart(0), "a/b");
    ASSERT_EQ(ref.getPart(1), "c~d");
    ASSERT_EQ(ref.getPart(2), "~1");
}

TEST(JSONPointerTest, EmptyKeyTest) {
    BSONObj blankKeysObj = BSON("transit" << BSON("" << 1) << "" << BSON("" << 2));
    assertPointerEvaluatesTo("/transit/", blankKeysObj, "", 1);
    assertPointerEvaluatesTo("//", blankKeysObj, "", 2);
}

TEST(JSONPointerTest, MissingKeyReturnsEOO) {
    BSONObj obj = BSON("test" << 1);
    auto pointer = JSONPointer("/");
    ASSERT_FALSE(pointer.evaluate(obj));
    pointer = JSONPointer("/nonsense");
    ASSERT_FALSE(pointer.evaluate(obj));
    pointer = JSONPointer("/nonsense/");
    ASSERT_FALSE(pointer.evaluate(obj));
}

std::string makePointerOfDepth(size_t depth) {
    std::string pointer = "/a";
    for (size_t i = 1; i < depth; ++i) {
        pointer += "/a";
    }
    return pointer;
}

TEST(JSONPointerTest, InvalidPointerThrows) {
    ASSERT_THROWS_CODE(JSONPointer(""), AssertionException, 51064);
    ASSERT_THROWS_CODE(JSONPointer("random"), AssertionException, 51065);
    ASSERT_THROWS_CODE(JSONPointer("/random~"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/valid/ran~dom"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/ran~dom/valid"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/ran~0~dom/random"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/ran~1~dom/random"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/~"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/~~1"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/~0~"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/~1~2"), AssertionException, 51063);
    ASSERT_THROWS_CODE(JSONPointer("/a/~"), AssertionException, 51063);
}

TEST(JSONPointerTest, AcceptsPointerAtMaxDepth) {
    JSONPointer pointer{makePointerOfDepth(JSONPointer::kMaxJSONPointerDepth)};
    ASSERT_EQ(pointer.toString(), makePointerOfDepth(JSONPointer::kMaxJSONPointerDepth));
}

TEST(JSONPointerTest, RejectsPointerExceedingMaxDepth) {
    ASSERT_THROWS_CODE(JSONPointer(makePointerOfDepth(JSONPointer::kMaxJSONPointerDepth + 1)),
                       AssertionException,
                       51069);
}

TEST(JSONPointerTest, RejectsPointerExceedingMaxDepthNotLastComponent) {
    ASSERT_THROWS_CODE(JSONPointer(makePointerOfDepth(JSONPointer::kMaxJSONPointerDepth + 100)),
                       AssertionException,
                       51067);
}

TEST(JSONPointerTest, NestedFields) {
    BSONObj bottomLevel = BSON("bottomLevel" << 1);
    BSONObj midLevel = BSON("midSide" << 4 << "transit" << bottomLevel);
    BSONObj topLevel = BSON("topSide" << 5 << "topObj" << midLevel);
    assertPointerEvaluatesTo("/topSide", topLevel, "topSide", 5);
    assertPointerEvaluatesTo("/topObj/midSide", topLevel, "midSide", 4);
    assertPointerEvaluatesTo("/topObj/transit/bottomLevel", topLevel, "bottomLevel", 1);
    auto pointer = JSONPointer("/topObj/notPresent/bottomLevel");
    ASSERT_FALSE(pointer.evaluate(topLevel));
    pointer = JSONPointer("/topObj/transit/bottomLevel/");
    ASSERT_FALSE(pointer.evaluate(topLevel));
}

TEST(JSONPointerTest, NestedFieldsWithEscapeCharacters) {
    BSONObj bottomLevel = BSON("bottomLevel" << 1 << "m~n" << 2);
    BSONObj topLevel = BSON("topObj" << BSON("esc/pe" << bottomLevel << "transit" << bottomLevel));
    assertPointerEvaluatesTo("/topObj/transit/m~0n", topLevel, "m~n", 2);
    assertPointerEvaluatesTo("/topObj/esc~1pe/m~0n", topLevel, "m~n", 2);
}

TEST(JSONPointerTest, ArrayTraversalTest) {
    auto arrBottom = BSON_ARRAY(0 << 1 << 2 << 3 << 4 << 5);
    auto arrTop = BSON_ARRAY(6 << 7 << 8 << 9 << 10);
    auto bsonArray = BSON_ARRAY(BSON("builder0"
                                     << "value0")
                                << BSON("builder1"
                                        << "value1")
                                << BSON("builder2"
                                        << "value2")
                                << BSON("builder3"
                                        << "value3"));
    auto topLevel = BSON("transit" << BSON("arrBottom" << arrBottom) << "arrTop" << arrTop
                                   << "toBSONArray" << bsonArray);
    assertPointerEvaluatesTo("/transit/arrBottom/0", topLevel, "0", 0);
    assertPointerEvaluatesTo("/toBSONArray/0/builder0", topLevel, "builder0", "value0");
    assertPointerEvaluatesTo("/toBSONArray/3/builder3", topLevel, "builder3", "value3");
    assertPointerEvaluatesTo("/arrTop/0", topLevel, "0", 6);
}

TEST(JSONPointerTest, NumericFieldName) {
    auto topLevel = BSON("2"
                         << "text"
                         << "3"
                         << BSON_ARRAY("first"
                                       << "second"
                                       << "third"));
    assertPointerEvaluatesTo("/2", topLevel, "2", "text");
    assertPointerEvaluatesTo("/3/1", topLevel, "1", "second");
}

TEST(JSONPointerTest, DashCharacterBehavior) {
    auto topLevel =
        BSON("-" << 1 << "transit" << BSON("-" << 2) << "arr" << BSON_ARRAY(1 << 2 << 3 << 4 << 5));
    auto pointer = JSONPointer("/arr/-");
    ASSERT_FALSE(pointer.evaluate(topLevel));
    assertPointerEvaluatesTo("/-", topLevel, "-", 1);
    assertPointerEvaluatesTo("/transit/-", topLevel, "-", 2);
}

TEST(JSONPointerTest, ToStringParsesToSamePointer) {
    auto small = BSON("top" << BSON("fi~eld"
                                    << "second"));
    JSONPointer pointer{"/top/fi~0eld"};
    auto reclaimedString = pointer.toString();
    JSONPointer secondPointer{reclaimedString};
    ASSERT_BSONELT_EQ(pointer.evaluate(small), secondPointer.evaluate(small));
    ASSERT_EQ(reclaimedString, "/top/fi~0eld");
}

TEST(JSONPointerTest, ToFieldRefBuildsCorrectRef) {
    JSONPointer pointer{"/first/second"};
    FieldRef ref{"first.second"};
    ASSERT_EQ(pointer.toFieldRef(), ref);
}

// CPU time used by the calling thread. Unlike wall-clock time, it doesn't grow while the thread
// is descheduled, so a loaded machine doesn't skew the measurements below.
Nanoseconds threadCPUTime() {
#if defined(__linux__)
    struct timespec t;
    invariant(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0);
    return Seconds(t.tv_sec) + Nanoseconds(t.tv_nsec);
#else
    static const Timer timer;
    return timer.elapsed();
#endif
}

// Unescaping must be linear in the input length. These tests parse a single segment of escape pairs
// at two sizes and compare the times. Growing the input 10x should grow the time about 10x if
// parsing is linear and about 100x if it is quadratic; the 25x limit leaves headroom for cache and
// allocation effects on the larger input while still catching quadratic growth.
constexpr size_t kSmallEscapePairs = 32 * 1024;
constexpr size_t kInputGrowth = 10;
constexpr int kMaxTimeGrowth = 25;

// Each size is parsed several times and the fastest run is kept, which discards runs slowed by
// one-off effects such as page faults.
constexpr int kRunsPerSize = 5;

// Returns the fastest time to parse a pointer to a single segment of 'numPairs' copies of
// 'escape', checking that the segment decodes to 'numPairs' copies of 'unescaped'.
Nanoseconds fastestParseTime(std::string_view escape, char unescaped, size_t numPairs) {
    std::string pointerStr = "/";
    pointerStr.reserve(1 + escape.size() * numPairs);
    for (size_t i = 0; i < numPairs; ++i) {
        pointerStr.append(escape.data(), escape.size());
    }

    auto fastest = Nanoseconds::max();
    for (int run = 0; run < kRunsPerSize; ++run) {
        auto start = threadCPUTime();
        JSONPointer pointer(pointerStr);
        fastest = std::min(fastest, threadCPUTime() - start);

        auto ref = pointer.toFieldRef();
        ASSERT_EQ(ref.numParts(), 1U);
        auto part = ref.getPart(0);
        ASSERT_EQ(part.size(), numPairs);
        ASSERT_TRUE(std::all_of(part.begin(), part.end(), [&](char c) { return c == unescaped; }));
    }
    return fastest;
}

void assertEscapedSegmentParsesInLinearTime(std::string_view escape, char unescaped) {
    auto smallTime = fastestParseTime(escape, unescaped, kSmallEscapePairs);
    auto largeTime = fastestParseTime(escape, unescaped, kSmallEscapePairs * kInputGrowth);
    ASSERT_LT(largeTime, smallTime * kMaxTimeGrowth)
        << "parsing " << kInputGrowth << "x as many escape pairs took " << largeTime
        << " compared to " << smallTime;
}

TEST(JSONPointerTest, LongSegmentOfEscapedSlashesParsesInLinearTime) {
    assertEscapedSegmentParsesInLinearTime("~1", '/');
}

TEST(JSONPointerTest, LongSegmentOfEscapedTildesParsesInLinearTime) {
    assertEscapedSegmentParsesInLinearTime("~0", '~');
}

}  // namespace
}  // namespace mongo
