// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/util/str.h"

#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/ctype.h"
#include "mongo/util/hex.h"
#include "mongo/util/str_escape.h"

#include <algorithm>
#include <bitset>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo::str {
namespace {
using namespace std::literals::string_view_literals;

using std::string;

TEST(StringUtilsTest, Simple1) {
    ASSERT_EQUALS(0, LexNumCmp::cmp("a.b.c", "a.b.c", false));
}

void assertCmp(int expected, std::string_view s1, std::string_view s2, bool lexOnly = false) {
    LexNumCmp cmp(lexOnly);
    ASSERT_EQUALS(expected, cmp.cmp(s1, s2, lexOnly));
    ASSERT_EQUALS(expected, cmp.cmp(s1, s2));
    ASSERT_EQUALS(expected < 0, cmp(s1, s2));
}

TEST(StringUtilsTest, Simple2) {
    ASSERT(!ctype::isDigit((char)255));

    assertCmp(0, "a", "a");
    assertCmp(-1, "a", "aa");
    assertCmp(1, "aa", "a");
    assertCmp(-1, "a", "b");
    assertCmp(1, "100", "50");
    assertCmp(-1, "50", "100");
    assertCmp(1, "b", "a");
    assertCmp(0, "aa", "aa");
    assertCmp(-1, "aa", "ab");
    assertCmp(1, "ab", "aa");
    assertCmp(1, "0", "a");
    assertCmp(1, "a0", "aa");
    assertCmp(-1, "a", "0");
    assertCmp(-1, "aa", "a0");
    assertCmp(0, "0", "0");
    assertCmp(0, "10", "10");
    assertCmp(-1, "1", "10");
    assertCmp(1, "10", "1");
    assertCmp(1, "11", "10");
    assertCmp(-1, "10", "11");
    assertCmp(1, "f11f", "f10f");
    assertCmp(-1, "f10f", "f11f");
    assertCmp(-1, "f11f", "f111");
    assertCmp(1, "f111", "f11f");
    assertCmp(-1, "f12f", "f12g");
    assertCmp(1, "f12g", "f12f");
    assertCmp(1, "aa{", "aab");
    assertCmp(-1, "aa{", "aa1");
    assertCmp(-1, "a1{", "a11");
    assertCmp(1, "a1{a", "a1{");
    assertCmp(-1, "a1{", "a1{a");
    assertCmp(1, "21", "11");
    assertCmp(-1, "11", "21");

    assertCmp(-1, "a.0", "a.1");
    assertCmp(-1, "a.0.b", "a.1");

    assertCmp(-1, "b.", "b.|");
    assertCmp(-1, "b.0e", (string("b.") + (char)255).c_str());
    assertCmp(-1, "b.", "b.0e");

    assertCmp(0, "238947219478347782934718234", "238947219478347782934718234");
    assertCmp(0, "000238947219478347782934718234", "238947219478347782934718234");
    assertCmp(1, "000238947219478347782934718235", "238947219478347782934718234");
    assertCmp(-1, "238947219478347782934718234", "238947219478347782934718234.1");
    assertCmp(0, "238", "000238");
    assertCmp(0, "002384", "0002384");
    assertCmp(0, "00002384", "0002384");
    assertCmp(0, "0", "0");
    assertCmp(0, "0000", "0");
    assertCmp(0, "0", "000");
    assertCmp(-1, "0000", "0.0");
    assertCmp(1, "2380", "238");
    assertCmp(1, "2385", "2384");
    assertCmp(1, "2385", "02384");
    assertCmp(1, "2385", "002384");
    assertCmp(-1, "123.234.4567", "00238");
    assertCmp(0, "123.234", "00123.234");
    assertCmp(0, "a.123.b", "a.00123.b");
    assertCmp(1, "a.123.b", "a.b.00123.b");
    assertCmp(-1, "a.00.0", "a.0.1");
    assertCmp(0, "01.003.02", "1.3.2");
    assertCmp(-1, "1.3.2", "10.300.20");
    assertCmp(0, "10.300.20", "000000000000010.0000300.000000020");
    assertCmp(0, "0000a", "0a");
    assertCmp(-1, "a", "0a");
    assertCmp(-1, "000a", "001a");
    assertCmp(0, "010a", "0010a");

    assertCmp(-1, "a0", "a00");
    assertCmp(0, "a.0", "a.00");
    assertCmp(-1, "a.b.c.d0", "a.b.c.d00");
    assertCmp(1, "a.b.c.0.y", "a.b.c.00.x");

    assertCmp(-1, "a", "a-");
    assertCmp(1, "a-", "a");
    assertCmp(0, "a-", "a-");

    assertCmp(-1, "a", "a-c");
    assertCmp(1, "a-c", "a");
    assertCmp(0, "a-c", "a-c");

    assertCmp(1, "a-c.t", "a.t");
    assertCmp(-1, "a.t", "a-c.t");
    assertCmp(0, "a-c.t", "a-c.t");

    assertCmp(1, "ac.t", "a.t");
    assertCmp(-1, "a.t", "ac.t");
    assertCmp(0, "ac.t", "ac.t");
}

TEST(StringUtilsTest, LexOnly) {
    assertCmp(-1, "0", "00", true);
    assertCmp(1, "1", "01", true);
    assertCmp(-1, "1", "11", true);
    assertCmp(1, "2", "11", true);
}

TEST(StringUtilsTest, Substring1) {
    assertCmp(0, "1234", "1234", false);
    assertCmp(0, std::string_view("1234"), std::string_view("1234"), false);
    assertCmp(0, std::string_view("1234", 4), std::string_view("1234", 4), false);
    assertCmp(-1, std::string_view("123", 3), std::string_view("1234", 4), false);


    assertCmp(0, std::string_view("0001", 3), std::string_view("0000", 3), false);
}

TEST(StringUtilsTest, UnsignedHex) {
    ASSERT_EQUALS(unsignedHex(0), "0");
    ASSERT_EQUALS(unsignedHex(1), "1");
    ASSERT_EQUALS(unsignedHex(0x1337), "1337");
    ASSERT_EQUALS(unsignedHex(-11111), "FFFFD499");
    ASSERT_EQUALS(unsignedHex(-234987324), "F1FE60C4");
    ASSERT_EQUALS(unsignedHex(std::numeric_limits<int>::min()), "80000000");
    ASSERT_EQUALS(unsignedHex(std::numeric_limits<int>::max()), "7FFFFFFF");
    ASSERT_EQUALS(unsignedHex(std::numeric_limits<long long>::max()), "7FFFFFFFFFFFFFFF");
    ASSERT_EQUALS(unsignedHex(std::numeric_limits<long long>::min()), "8000000000000000");
}

TEST(StringUtilsTest, ZeroPaddedHex) {
    ASSERT_EQUALS(zeroPaddedHex(std::numeric_limits<uint32_t>::max()), "FFFFFFFF");
    ASSERT_EQUALS(zeroPaddedHex(uint32_t{123}), "0000007B");
    ASSERT_EQUALS(zeroPaddedHex(uint8_t{0}), "00");
    ASSERT_EQUALS(zeroPaddedHex(uint16_t{0}), "0000");
    ASSERT_EQUALS(zeroPaddedHex(uint32_t{0}), "00000000");
    ASSERT_EQUALS(zeroPaddedHex(uint64_t{0}), "0000000000000000");
}

TEST(StringUtilsTest, CanParseZero) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("0");
    ASSERT(result && *result == 0);
}

TEST(StringUtilsTest, CanParseDoubleZero) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("00");
    ASSERT(result && *result == 0);
}

TEST(StringUtilsTest, PositivePrefixFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("+0");
    ASSERT(!result);
}

TEST(StringUtilsTest, NegativePrefixFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("-0");
    ASSERT(!result);
}

TEST(StringUtilsTest, CanParseIntValue) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("10");
    ASSERT(result && *result == 10);
}

TEST(StringUtilsTest, CanParseIntValueWithLeadingZeros) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("0010");
    ASSERT(result && *result == 10);
}

TEST(StringUtilsTest, TrailingLetterFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("5a");
    ASSERT(!result);
}

TEST(StringUtilsTest, LeadingLetterFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("a5");
    ASSERT(!result);
}

TEST(StringUtilsTest, LetterWithinNumberFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("5a5");
    ASSERT(!result);
}

TEST(StringUtilsTest, HexStringFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("0xfeed");
    ASSERT(!result);
}

TEST(StringUtilsTest, BinaryStringFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("0b11010010");
    ASSERT(!result);
}

TEST(StringUtilsTest, LeadingWhitespaceFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer(" 10");
    ASSERT(!result);
}

TEST(StringUtilsTest, TrailingWhitespaceFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer("10 ");
    ASSERT(!result);
}

TEST(StringUtilsTest, WhitespaceWithinNumberFailsToParse) {
    boost::optional<size_t> result = parseUnsignedBase10Integer(" 10");
    ASSERT(!result);
}

TEST(StringUtilsTest, ConvertDoubleToStringWithProperPrecision) {
    ASSERT_EQUALS(std::string("1.9876543219876543"), convertDoubleToString(1.98765432198765432));
    ASSERT_EQUALS(std::string("1.987654321"), convertDoubleToString(1.987654321, 10));
    ASSERT_EQUALS(std::string("1.988"), convertDoubleToString(1.987654321, 4));
    ASSERT_EQUALS(std::string("6e-07"), convertDoubleToString(6E-7, 10));
    ASSERT_EQUALS(std::string("6e-07"), convertDoubleToString(6E-7, 6));
    ASSERT_EQUALS(std::string("0.1000000006"), convertDoubleToString(0.1 + 6E-10, 10));
    ASSERT_EQUALS(std::string("0.1"), convertDoubleToString(0.1 + 6E-8, 6));
}

TEST(StringUtilsTest, EqualCaseInsensitive) {
    ASSERT(str::equalCaseInsensitive(std::string_view("abc"), "abc"));
    ASSERT(str::equalCaseInsensitive(std::string_view("abc"), "ABC"));
    ASSERT(str::equalCaseInsensitive(std::string_view("ABC"), "abc"));
    ASSERT(str::equalCaseInsensitive(std::string_view("ABC"), "ABC"));
    ASSERT(str::equalCaseInsensitive(std::string_view("ABC"), "AbC"));
    ASSERT(!str::equalCaseInsensitive(std::string_view("ABC"), "AbCd"));
    ASSERT(!str::equalCaseInsensitive(std::string_view("ABC"), "AdC"));
}

// Three distinct 2 octet characters
constexpr auto twoOctetCharacters = "\u00f1\u00e9\u00fc"sv;
// Three distinct 3 octet characters
constexpr auto threeOctetCharacters = "\u16a0\u16c1\u16cf"sv;
// Three distinct 4 octet characters
constexpr auto fourOctetCharacters = "\U00010330\U0001033c\U00010341"sv;
// Three distinct 5 octet sequences, which aren't valid UTF-8 codepoints
constexpr auto fiveOctetCharacters =
    "\xf8\x88\x80\x80\x80"
    "\xf8\x88\x80\x80\x81"
    "\xf8\x88\x80\x80\x82"sv;

// Four distinct continuation bytes
constexpr auto fourContinuations = "\x80\x81\x82\x83"sv;
// Five distinct continuation bytes
constexpr auto fiveContinuations = "\x80\x81\x82\x83\x84"sv;

TEST(StringUtilsTest, UTF8SafeSubstr) {
    struct Case {
        std::string_view input;
        size_t count;
        size_t expectedCount;
    };

    const Case cases[] = {
        // Empty string and ASCII works like normal truncation
        {""sv, 10, 0},
        {"abcdefg"sv, 5, 5},

        // End positions which land inside two-octet characters are moved to before the character
        {twoOctetCharacters, 0, 0},
        {twoOctetCharacters, 1, 0},
        {twoOctetCharacters, 2, 2},
        {twoOctetCharacters, 3, 2},
        {twoOctetCharacters, 4, 4},
        {twoOctetCharacters, 5, 4},
        {twoOctetCharacters, 6, 6},

        // End positions which land inside three-octet characters are moved to before the character
        {threeOctetCharacters, 0, 0},
        {threeOctetCharacters, 2, 0},
        {threeOctetCharacters, 3, 3},
        {threeOctetCharacters, 5, 3},
        {threeOctetCharacters, 6, 6},
        {threeOctetCharacters, 9, 9},

        // End positions which land inside four-octet characters are moved to before the character
        {fourOctetCharacters, 0, 0},
        {fourOctetCharacters, 3, 0},
        {fourOctetCharacters, 4, 4},
        {fourOctetCharacters, 7, 4},
        {fourOctetCharacters, 8, 8},
        {fourOctetCharacters, 12, 12},

        // UTF-8's length encoding can represent five+ octet characters, but they aren't actually
        // valid codepoints and so the end position is not changed for them
        {fiveOctetCharacters, 0, 0},
        {fiveOctetCharacters, 1, 1},
        {fiveOctetCharacters, 4, 4},
        {fiveOctetCharacters, 5, 5},
        {fiveOctetCharacters, 15, 15},

        // pos == 0 does not trim the start, so a leading run of continuation bytes with no
        // leading byte in the substring is kept like ordinary bytes
        {fourContinuations, 1, 1},
        {fourContinuations, 2, 2},
        {fourContinuations, 3, 3},
        {fourContinuations, 4, 4},
        {"\x80\x81\x82\x83z"sv, 4, 4},
        {"\x80\x81\x82\x83z"sv, 5, 5},

        // Complete codepoints followed by stray continuation bytes are retained
        {"a\x80\x80\x80"sv, 1, 1},
        {"a\x80\x80\x80"sv, 2, 2},
        {"a\x80\x80\x80"sv, 3, 3},
        {"\u00f1\x80Z"sv, 2, 2},
        {"\u00f1\x80Z"sv, 3, 3},

        // A leading byte without enough continuation bytes is removed
        {"a\xc3Z"sv, 2, 1},
        {"a\xf0\x90\x80Z"sv, 4, 1},

        // A leading byte exactly 3 bytes before the cut is the furthest one which can be split
        {"a\xf0\x90\x80\x80"sv, 4, 1},
        {"a\xf0\x90\x80\x80\x80"sv, 5, 5},

        // An incomplete codepoint at the tail of the input itself is kept when the end was not
        // cut, and trimmed when the end cut falls inside it
        {"a\xc3"sv, 2, 2},
        {"a\xf0\x90\x80"sv, 4, 4},
        {"a\xf0\x90\x80"sv, 1, 1},

        // Bytes 0xF8-0xFF never begin a valid codepoint, so are kept regardless of their position
        // relative to the cut
        {"a\xf8\x80\x80\x80\x80Z"sv, 2, 2},
        {"a\xf8\x80\x80\x80\x80Z"sv, 3, 3},
    };

    for (const auto& c : cases) {
        ASSERT_EQUALS(UTF8SafeSubstr(c.input, 0, c.count), c.input.substr(0, c.expectedCount))
            << "input: " << hexdump(c.input) << " count:" << c.count
            << " expectedCount:" << c.expectedCount;
    }

    // pos == 0 does not trim the start, so a leading run of continuation bytes is kept intact
    // when the end cut is beyond the end of the input
    ASSERT_EQUALS(UTF8SafeSubstr(std::string(2048, '\x80'), 0, 2000).size(), 2000u);
    ASSERT_EQUALS(UTF8SafeSubstr(std::string(2048, '\x80'), 0, std::string_view::npos).size(),
                  2048u);

    // Bytes 0xF8-0xFF never begin a valid codepoint, so are kept regardless of their position
    // relative to the cut
    const auto invalidLead = "a\xff\x80\x80\x80\x80\x80"sv;
    for (size_t maximum = 1; maximum < invalidLead.size(); ++maximum) {
        ASSERT_EQUALS(UTF8SafeSubstr(invalidLead, 0, maximum), invalidLead.substr(0, maximum));
    }
}

TEST(StringUtilsTest, TrimSplitUTF8Codepoints) {
    const auto str = "a\u00f1b"sv;

    // An end on a codepoint boundary is left alone
    ASSERT_EQUALS(trimSplitUTF8Codepoints(str), str);
    ASSERT_EQUALS(trimSplitUTF8Codepoints(str.substr(0, 1)), "a"sv);
    ASSERT_EQUALS(trimSplitUTF8Codepoints(str.substr(0, 0)), ""sv);

    // An end inside a codepoint moves back before its leading byte
    ASSERT_EQUALS(trimSplitUTF8Codepoints(str.substr(0, 2)), "a"sv);

    // An incomplete codepoint at the end of the input is trimmed
    ASSERT_EQUALS(trimSplitUTF8Codepoints(str.substr(1, 1)), ""sv);

    // A run of continuation bytes followed by a complete codepoint is treated as the tail of a
    // codepoint which started before the input and is removed
    ASSERT_EQUALS(trimSplitUTF8Codepoints(str.substr(2, 2)), "b"sv);
    ASSERT_EQUALS(trimSplitUTF8Codepoints("\x80\x80\x80z"sv), "z"sv);
    ASSERT_EQUALS(trimSplitUTF8Codepoints("\x80\x80\u00f1"sv), "\u00f1"sv);
    ASSERT_EQUALS(trimSplitUTF8Codepoints("\x80\x80\x80\U0001033c"sv), "\U0001033c"sv);

    // A run of continuation bytes with no leading byte is the tail of a codepoint which started
    // before the input and is removed
    ASSERT_EQUALS(trimSplitUTF8Codepoints("\x80\x80\x80"sv), ""sv);

    // At most kMaxUTF8CodePointLength - 1 leading continuation bytes are removed
    ASSERT_EQUALS(trimSplitUTF8Codepoints("\x80\x80\x80\x80z"sv), "\x80z"sv);
}

TEST(StringUtilsTest, UTF8SafeSubstrStartBoundary) {
    struct Case {
        std::string_view input;
        // pos, count passed to UTF8SafeSubstr
        std::pair<size_t, size_t> substr;
        // pos, count of the expected result, as a substring of input
        std::pair<size_t, size_t> expected;
    };

    constexpr auto oneTwoOne = "a\u00f1b"sv;
    constexpr auto npos = std::string_view::npos;

    const Case cases[] = {
        // A pos inside a codepoint is moved forward past it
        {twoOctetCharacters, {1, npos}, {2, 4}},
        {twoOctetCharacters, {2, npos}, {2, 4}},
        {twoOctetCharacters, {3, npos}, {4, 2}},
        {twoOctetCharacters, {4, npos}, {4, 2}},

        // The trailing bytes of the codepoint containing pos are dropped even when the
        // codepoint's leading byte is not part of the substring
        {twoOctetCharacters, {5, npos}, {6, 0}},
        {fourOctetCharacters, {2, npos}, {4, 8}},
        {fourOctetCharacters, {7, npos}, {8, 4}},

        // pos at a codepoint boundary is left alone
        {twoOctetCharacters, {0, npos}, {0, 6}},
        {oneTwoOne, {1, npos}, {1, 3}},
        {oneTwoOne, {3, npos}, {3, 1}},

        // pos and count can be combined
        {twoOctetCharacters, {1, 3}, {2, 2}},
        {twoOctetCharacters, {1, 1}, {2, 0}},

        // Up to 3 continuation bytes at the start of the substring are dropped whether or not
        // they follow a valid leading byte
        {fourContinuations, {1, npos}, {4, 0}},
        {fiveContinuations, {2, 2}, {2, 0}},
        {fiveContinuations, {1, npos}, {4, 1}},

        // Continuation bytes following an invalid lead byte are dropped the same way
        {"a\xf8\x80\x80\x80\x80Z"sv, {2, npos}, {5, 2}},
        {"a\xf8\x80\x80\x80Z"sv, {2, npos}, {5, 1}},

        // A pos which lands inside an incomplete codepoint at the end of the input keeps the
        // bytes after the incomplete codepoint
        {"a\xf0\x90\x80Z"sv, {2, npos}, {4, 1}},

        // pos == size() returns an empty string
        {twoOctetCharacters, {twoOctetCharacters.size(), npos}, {twoOctetCharacters.size(), 0}},

        // count == npos does not trim the end: an incomplete codepoint at the tail of the input
        // itself is kept
        {"a\xc3"sv, {1, npos}, {1, 1}},
        {"a\xf0\x90\x80"sv, {1, npos}, {1, 3}},
        {"a\xc3z"sv, {1, 1}, {1, 0}},
    };

    for (const auto& c : cases) {
        ASSERT_EQUALS(UTF8SafeSubstr(c.input, c.substr.first, c.substr.second),
                      c.input.substr(c.expected.first, c.expected.second))
            << "input:" << hexdump(c.input) << " actual:" << c.substr.first << ","
            << c.substr.second << " expected:" << c.expected.first << "," << c.expected.second;
    }
}

TEST(StringUtilsTest, GetCodePointLength) {
    for (int i = 0x0; i < 0x100; ++i) {
        size_t n = 0;
        for (std::bitset<8> bs(i); n < bs.size() && bs[7 - n]; ++n) {
        }
        if (n == 1)
            continue;  // Avoid the invariant on 0b10xx'xxxx continuation bytes.
        if (n == 0)
            n = 1;  // 7-bit single byte code point.
        ASSERT_EQUALS(getCodePointLength(static_cast<char>(i)), n) << fmt::format(" i:0x{:02x}", i);
    }
}

TEST(StringUtilsTest, UassertNoEmbeddedNulBytes) {
    // These shouldn't throw.
    uassertNoEmbeddedNulBytes({nullptr, 0});
    uassertNoEmbeddedNulBytes(""sv);
    uassertNoEmbeddedNulBytes("hello"sv);
    uassertNoEmbeddedNulBytes("hello\0"sv.substr(0, 5));

    // These should throw.
    ASSERT_THROWS_CODE(uassertNoEmbeddedNulBytes("\0"sv), DBException, 9527900);
    ASSERT_THROWS_CODE(uassertNoEmbeddedNulBytes("\0hello"sv), DBException, 9527900);
    ASSERT_THROWS_CODE(uassertNoEmbeddedNulBytes("hello\0"sv), DBException, 9527900);
    ASSERT_THROWS_CODE(uassertNoEmbeddedNulBytes("hello\0world"sv), DBException, 9527900);
}

TEST(StringUtilsTest, CopyAsCString) {
    char dest[100];  // big enough for anything we would reasonably add here.

    // Print address not contents on failures.
    auto ptr = [](const char* p) {
        return static_cast<const void*>(p);
    };
    auto testValid = [&](std::string_view noNul, int line) {
        // Make sure we write a nul byte. Without this, the test could pass if dest happened to have
        // uninitialized zero bytes.
        std::fill_n(dest, sizeof(dest), 0xff);

        ASSERT_EQ(ptr(copyAsCString(dest, noNul)), ptr(dest + noNul.size() + 1)) << "line:" << line;
        ASSERT_EQ(dest[noNul.size()], '\0') << "line:" << line;
        ASSERT_EQ(std::string_view(dest, noNul.size()), noNul) << "line:" << line;
    };

    // These shouldn't throw.
    testValid({nullptr, 0}, __LINE__);
    testValid(""sv, __LINE__);
    testValid("hello"sv, __LINE__);
    testValid("hello world"sv.substr(0, 5), __LINE__);

    // These should throw.
    ASSERT_THROWS_CODE(copyAsCString(dest, "\0"sv), DBException, 9527900);
    ASSERT_THROWS_CODE(copyAsCString(dest, "\0hello"sv), DBException, 9527900);
    ASSERT_THROWS_CODE(copyAsCString(dest, "hello\0"sv), DBException, 9527900);
    ASSERT_THROWS_CODE(copyAsCString(dest, "hello\0world"sv), DBException, 9527900);
}

/**
 * The Unicode REPLACEMENT_CHARACTER (U+FFFD).
 * https://en.wikipedia.org/wiki/Specials_(Unicode_block)#Replacement_character
 */
const std::string replacementCharacter = u8"\ufffd"_as_char_ptr;

/** Repeat the `s` string, `x` times. */
std::string repeat(std::string_view s, size_t x) {
    std::string result;
    result.reserve(x * s.size());
    auto it = std::back_inserter(result);
    for (size_t i = 0; i < x; ++i)
        it = std::copy(s.begin(), s.end(), it);
    return result;
}

/** Function to convert a Unicode code point to a UTF-8 encoded string */
std::string codePointToUTF8(unsigned int codePoint) {
    std::string result;
    if (codePoint <= 0x7F) {
        result += static_cast<char>(codePoint);
    } else if (codePoint <= 0x7FF) {
        result += static_cast<char>(0xC0 | (codePoint >> 6));
        result += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else if (codePoint <= 0xFFFF) {
        result += static_cast<char>(0xE0 | (codePoint >> 12));
        result += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        result += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else if (codePoint <= 0x10FFFF) {
        result += static_cast<char>(0xF0 | (codePoint >> 18));
        result += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
        result += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        result += static_cast<char>(0x80 | (codePoint & 0x3F));
    }
    return result;
}

/** Double-check the encoding of the replacementCharacter */
TEST(UnicodeReplacementCharacter, Bytes) {
    ASSERT_EQ(replacementCharacter, (std::string{'\xef', '\xbf', '\xbd'}));
}

const std::vector<std::string> validUTF8Strings{
    "A",
    "\xc2\xa2",          // CENT SIGN: ¢
    "\xe2\x82\xac",      // Euro: €
    "\xf0\x9d\x90\x80",  // Blackboard A: 𝐀
    "\n",
    u8"こんにちは"_as_char_ptr,
    u8"😊"_as_char_ptr,
    "",
};

// Maps invalid UTF-8 to the appropriate scrubbed version.
const std::map<std::string, std::string> scrubMap{
    // Abrupt end
    {"\xc2", repeat(replacementCharacter, 1)},
    {"\xe2\x82", repeat(replacementCharacter, 2)},
    {"\xf0\x9d\x90", repeat(replacementCharacter, 3)},

    // Test having spaces at the end and beginning of scrubbed lines
    {" \xc2 ", " \xef\xbf\xbd "},
    {"\xe2\x82 ", "\xef\xbf\xbd\xef\xbf\xbd "},
    {"\xf0\x9d\x90 ", "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd "},

    // Too long
    {"\xf8\x80\x80\x80\x80", repeat(replacementCharacter, 5)},
    {"\xfc\x80\x80\x80\x80\x80", repeat(replacementCharacter, 6)},
    {"\xfe\x80\x80\x80\x80\x80\x80", repeat(replacementCharacter, 7)},
    {"\xff\x80\x80\x80\x80\x80\x80\x80", repeat(replacementCharacter, 8)},

    {"\x80", repeat(replacementCharacter, 1)},         // Can't start with continuation byte.
    {"\xc3\x28", "\xef\xbf\xbd\x28"},                  // First byte indicates 2-byte sequence, but
                                                       // second byte is not in form 10xxxxxx
    {"\xe2\x28\xa1", "\xef\xbf\xbd\x28\xef\xbf\xbd"},  // first byte indicates 3-byte sequence, but
                                                       // second byte is not in form 10xxxxxx
    {"\xde\xa0\x80",
     "\xde\xa0\xef\xbf\xbd"},  // Surrogate pairs are not valid for UTF-8 (high surrogate)
    {"\xf0\x9d\xdc\x80", "\xef\xbf\xbd\xef\xbf\xbd\xdc\x80"},  // Surrogate pairs are not valid

    // These are invalid UTF-8 strings that currently pass that shouldn't.
    // See SERVER-95394.
    // {"\xf5\x80\x80\x80", repeat(replacementCharacter, 4)},  // U+140000 > U+10FFFF
    // {"\xc0\x80", repeat(replacementCharacter, 2)},          // 2-byte version of ASCII NUL
    // {"\xc1\x80", repeat(replacementCharacter, 2)},           // 2-byte version of ASCII NUL
    // {"\0x88\0x80"}        // Invalid start-byte (0x88 > 0x7f)
};

TEST(StringEscapeTest, ScrubInvalidUTF8) {
    for (auto& in : validUTF8Strings)
        assertCmp(0, str::scrubInvalidUTF8(in), in);
    for (auto& [in, expect] : scrubMap)
        assertCmp(0, str::scrubInvalidUTF8(in), expect);
    for (unsigned i = 0; i < 0x1'0000; ++i) {
        std::string s = codePointToUTF8(i);
        assertCmp(0, scrubInvalidUTF8(s), s);
    }
}

TEST(StringEscapeTest, ValidUTF8) {
    for (auto& str : validUTF8Strings) {
        ASSERT(str::validUTF8(str));
    }
    for (const auto& pair : scrubMap) {
        ASSERT(!str::validUTF8(pair.first));
    }
}

namespace detail {
template <typename T>
struct assert_helper {
    template <typename U>
    static boost::optional<T> to_optional(U value) {
        return boost::optional<T>(T(value));
    }

    template <typename U>
    static boost::optional<T> to_optional(boost::optional<U> value) {
        return value.map([](auto s) { return T(s); });
    }

    static boost::optional<T> to_optional(boost::none_t) {
        return boost::none;
    }
};
}  // namespace detail

#define EXPECT_OPTEQ(lhs, rhs)                                        \
    EXPECT_EQ(detail::assert_helper<std::string>::to_optional((lhs)), \
              detail::assert_helper<std::string>::to_optional((rhs)))

TEST(SplitTest, Example) {
    auto it = split_iter("one.two.three.four", '.');
    EXPECT_OPTEQ("one", it.next());
    EXPECT_OPTEQ("two", it.next());
    EXPECT_OPTEQ("three", it.next());
    EXPECT_OPTEQ("four", it.next());
    EXPECT_OPTEQ(boost::none, it.next());
    EXPECT_OPTEQ(boost::none, it.next());
}

TEST(SplitTest, Empty) {
    auto it = split_iter("", '.');
    EXPECT_OPTEQ(boost::none, it.next());
    EXPECT_OPTEQ(boost::none, it.next());
}

TEST(SplitTest, DelimiterNotFound) {
    auto it = split_iter("one.two.three.four", '$');
    EXPECT_OPTEQ("one.two.three.four", it.next());
    EXPECT_OPTEQ(boost::none, it.next());
    EXPECT_OPTEQ(boost::none, it.next());
}

TEST(SplitTest, DelimOnly) {
    auto it = split_iter(".", '.');
    EXPECT_OPTEQ("", it.next());
    EXPECT_OPTEQ("", it.next());
    EXPECT_OPTEQ(boost::none, it.next());

    it = split_iter("...", '.');
    EXPECT_OPTEQ("", it.next());
    EXPECT_OPTEQ("", it.next());
    EXPECT_OPTEQ("", it.next());
    EXPECT_OPTEQ("", it.next());
    EXPECT_OPTEQ(boost::none, it.next());
}

TEST(SplitTest, SplitStringDelimEquivalence) {
    auto splitStringDelimCollect = [](std::string_view input, char delim) {
        std::vector<std::string> splitVec;
        splitStringDelim(std::string(input), &splitVec, delim);
        return splitVec;
    };

    auto splitIterCollect = [](std::string_view input, char delim) {
        const auto views = split_iter(input, delim).collect();
        std::vector<std::string> owned;
        for (const auto& view : views) {
            owned.push_back(std::string(view));
        }
        return owned;
    };

#define INSTANCE(input, delim) \
    ASSERT_EQ((splitStringDelimCollect((input), (delim))), (splitIterCollect((input), (delim))))

    INSTANCE("", '$');
    INSTANCE("", '/');
    INSTANCE("one.two.three.four", '.');
    INSTANCE("one.two.three.four", '$');
    INSTANCE("one/two/three$four", '$');
    INSTANCE("one/two/three$four", '/');
    INSTANCE("one/two/three$four", '-');
    INSTANCE("one/two/three$four", 'o');
    INSTANCE("one/two/three$four", 'r');
    INSTANCE("one/two/three$four", '-');
}

TEST(SplitTest, Collect) {
    EXPECT_EQ(std::vector<std::string_view>{}, split_iter("", '.').collect());
    EXPECT_EQ(std::vector<std::string_view>{"foo"}, split_iter("foo", '.').collect());
    EXPECT_EQ((std::vector<std::string_view>{"", ""}), split_iter(".", '.').collect());
    EXPECT_EQ((std::vector<std::string_view>{"one", "two", "three", "four"}),
              split_iter("one.two.three.four", '.').collect());
}

TEST(StringUtilsTest, EqualsBasicCases) {
    ASSERT_TRUE(equals("", "", 0));

    ASSERT_TRUE(equals("a", "a", 1));
    ASSERT_TRUE(equals("ax", "ay", 1));
    ASSERT_FALSE(equals("ax", "ay", 2));

    ASSERT_TRUE(equals("1234567", "1234567", 7));
    ASSERT_TRUE(equals("1234567x", "1234567y", 7));
    ASSERT_FALSE(equals("1234567x", "1234567y", 8));

    ASSERT_TRUE(equals("12345678", "12345678", 8));
    ASSERT_TRUE(equals("12345678x", "12345678y", 8));
    ASSERT_FALSE(equals("12345678x", "12345678y", 9));
}

TEST(StringUtilsTest, EqualsEmbeddedNulls) {
    // clang-format butchers some of the string literals in this test.
    // clang-format off
    // One or more input strings are just nulls.
    ASSERT_TRUE(equals("\0", "\0", 0));
    ASSERT_TRUE(equals("\0", "\0", 1));
    ASSERT_FALSE(equals("1", "\0", 1));
    ASSERT_FALSE(equals("\0", "1", 1));

    // One or more input strings has a leading null.
    ASSERT_TRUE(equals("\0" "2", "\0" "2", 2));
    ASSERT_FALSE(equals("\0" "2", "\0" "3", 2));
    ASSERT_FALSE(equals("\0" "2", "12", 2));
    ASSERT_FALSE(equals("12", "\0" "2", 2));

    // One or more input strings has a trailing null.
    ASSERT_TRUE(equals("1\0", "1\0", 2));
    ASSERT_FALSE(equals("1\0", "2\0", 2));
    ASSERT_FALSE(equals("1\0", "12", 2));
    ASSERT_FALSE(equals("12", "1\0", 2));

    // One or more input strings has a null in the middle.
    ASSERT_TRUE(equals("1\0" "3", "1\0" "3", 3));
    ASSERT_FALSE(equals("1\0" "3", "1\0" "4", 3));
    ASSERT_FALSE(equals("1\0" "3", "123", 3));
    ASSERT_FALSE(equals("123", "1\0" "3", 2));

    // Embedded nulls in longer strings.
    ASSERT_TRUE(equals("\0\0\0\0\0\0\0\0", "\0\0\0\0\0\0\0\0", 8));
    ASSERT_FALSE(equals("\0\0\0\0\0\0\0\0", "\0\0\0\0\0\0\0x", 8));
    ASSERT_FALSE(equals("x\0\0\0\0\0\0\0", "\0\0\0\0\0\0\0\0", 8));
    ASSERT_TRUE(equals("\0\0\0\0\0\0\0\0x", "\0\0\0\0\0\0\0\0x", 9));
    ASSERT_FALSE(equals("\0\0\0\0\0\0\0\0x", "\0\0\0\0\0\0\0\0y", 9));
    ASSERT_FALSE(equals("1234567\0" "9", "1234567\0" "x", 9));
    ASSERT_FALSE(equals("1234\0" "6789", "123x\0" "6789", 9));
    ASSERT_FALSE(equals("x2345678\0\0\0\0", "12345678\0\0\0\0", 12));
    ASSERT_TRUE(equals("12345678\0\0\0\0\0\0\0\0", "12345678\0\0\0\0\0\0\0\0", 16));
    ASSERT_FALSE(equals("12345678\0\0\0\0\0\0\0\0", "12345678\0\0\0\0\0\0\0x", 16));
    ASSERT_FALSE(equals("12345678\0" "90123456", "12345678\0" "9012345x", 17));
    // clang-format on
}

TEST(StringUtilsTest, EqualsDiffAtEachByte) {
    for (size_t n = 0; n <= 32; ++n) {
        for (size_t i = 0; i <= n; ++i) {
            if (i == n)
                continue;
            SCOPED_TRACE(fmt::format("n={}, i={}", n, i));
            std::string a(n, 'x');
            std::string b(n, 'x');

            // Equal in both directions.
            ASSERT(equals(a.data(), b.data(), n));
            ASSERT(equals(b.data(), a.data(), n));

            // Swap one byte of b, now unequal in both directions.
            b[i] = 'y';
            ASSERT_FALSE(equals(a.data(), b.data(), n));
            ASSERT_FALSE(equals(b.data(), a.data(), n));
        }
    }
}

TEST(StringUtilsTest, EqualsNullAtEachByte) {
    for (size_t n = 0; n <= 32; ++n) {
        for (size_t i = 0; i <= n; ++i) {
            if (i == n)
                continue;
            SCOPED_TRACE(fmt::format("n={}, i={}", n, i));
            std::string a(n, 'x');
            std::string b(n, 'x');

            ASSERT(equals(a.data(), b.data(), n));
            ASSERT(equals(b.data(), a.data(), n));

            b[i] = '\0';
            ASSERT_FALSE(equals(a.data(), b.data(), n));
            ASSERT_FALSE(equals(b.data(), a.data(), n));
        }
    }
}

TEST(StringUtilsTest, InlineStrnlen) {
    for (size_t maxlen = 0; maxlen <= 64; ++maxlen) {
        SCOPED_TRACE(fmt::format("maxlen={}", maxlen));
        std::string s(maxlen, 'x');
        // Not null-terminated, so maxlen is returned.
        ASSERT_EQ(inlineStrnlen(s.data(), maxlen), maxlen);

        for (size_t end = 0; end < maxlen; ++end) {
            // Null terminated at end, so end is returned.
            std::string terminated = s;
            SCOPED_TRACE(fmt::format("end={}", end));
            terminated[end] = '\0';
            ASSERT_EQ(inlineStrnlen(terminated.data(), maxlen), end);
        }
    }
}

TEST(StringUtilsTest, InlineStrnlenBasicCases) {
    // Empty ranges.
    ASSERT_EQ(inlineStrnlen("", 0), 0);
    ASSERT_EQ(inlineStrnlen("abc", 0), 0);

    // Null-terminated 0-length string.
    ASSERT_EQ(inlineStrnlen("\0", 1), 0);
    ASSERT_EQ(inlineStrnlen("\0abc", 5), 0);

    // Multiple null bytes.
    ASSERT_EQ(inlineStrnlen("abc\0def\0ghi", 11), 3);

    // Cases where maxlen cuts the scan short of a later NUL.
    ASSERT_EQ(inlineStrnlen("abcdefgh\0", 4), 4);
    ASSERT_EQ(inlineStrnlen("abcdefgh\0", 8), 8);
    ASSERT_EQ(inlineStrnlen("abcdefgh\0", 9), 8);
}

TEST(StringUtilsTest, InlineStrnlenDoesNotMisidentifyNulls) {
    constexpr size_t maxlen = 16;
    for (int b = 1; b <= 255; ++b) {
        for (size_t i = 0; i < maxlen; ++i) {
            SCOPED_TRACE(fmt::format("b={}, i={}", b, i));
            std::string s(maxlen, 'x');
            s[i] = static_cast<char>(b);
            // No null anywhere, so it returns maxlen.
            ASSERT_EQ(inlineStrnlen(s.data(), maxlen), maxlen);
        }
    }
}

}  // namespace
}  // namespace mongo::str
