// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/bson/bson_validate.h"

#include "mongo/base/data_type_endian.h"
#include "mongo/base/data_view.h"
#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bson_depth.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/bsontypes_util.h"
#include "mongo/bson/column/bsoncolumn.h"
#include "mongo/bson/column/bsoncolumnbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/util/builder.h"
#include "mongo/crypto/fle_field_schema_gen.h"
#include "mongo/db/matcher/expression_type.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/decimal128.h"
#include "mongo/platform/random.h"
#include "mongo/stdx/type_traits.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/base64.h"
#include "mongo/util/time_support.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest


namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

void appendInvalidStringElement(const char* fieldName, BufBuilder* bb) {
    // like a BSONObj string, but without a NUL terminator.
    bb->appendChar(stdx::to_underlying(BSONType::string));
    bb->appendCStr(fieldName);
    bb->appendNum(4);
    bb->appendStrBytes("asdf");  // Missing required final NUL.
}

/**
 * Adds a BSONObj object with given field name and size.
 * Typically used to add an object field with an invalid size smaller than the
 * minimum 5 bytes expected by the the validator.
 */
void appendObjectNameAndSize(const char* fieldName, BufBuilder* bb, int objectSize) {
    bb->appendChar(stdx::to_underlying(BSONType::object));
    bb->appendCStr(fieldName);
    bb->appendNum(objectSize);
}

TEST(BSONValidate, Basic) {
    BSONObj x;
    ASSERT_TRUE(validateBSON(x).isOK());

    x = BSON("x" << 1);
    ASSERT_TRUE(validateBSON(x).isOK());
}

TEST(BSONValidate, RandomData) {
    PseudoRandom r(17);

    int numValid = 0;
    int numToRun = 1000;
    long long jsonSize = 0;

    for (int i = 0; i < numToRun; i++) {
        int size = 1234;

        char* x = new char[size];
        DataView(x).write(tagLittleEndian(size));

        for (int i = 4; i < size; i++) {
            x[i] = r.nextInt32(255);
        }

        x[size - 1] = 0;

        BSONObj o(std::span{x, static_cast<size_t>(size)});

        ASSERT_EQUALS(size, o.objsize());

        if (validateBSON(o).isOK()) {
            numValid++;
            jsonSize += o.jsonString().size();
            ASSERT_OK(validateBSON(o));
        } else {
            ASSERT_NOT_OK(validateBSON(o));
        }

        delete[] x;
    }

    LOGV2(20104,
          "RandomData: didn't crash valid/total: {numValid}/{numToRun} (want few valid ones) "
          "jsonSize: {jsonSize}",
          "numValid"_attr = numValid,
          "numToRun"_attr = numToRun,
          "jsonSize"_attr = jsonSize);
}

TEST(BSONValidate, MuckingData1) {
    BSONObj theObject;

    {
        BSONObjBuilder b;
        b.append("name", "eliot was here");
        b.append("yippee", "asd");
        BSONArrayBuilder a(b.subarrayStart("arr"));
        for (int i = 0; i < 100; i++) {
            a.append(BSON("x" << i << "who"
                              << "me"
                              << "asd"
                              << "asd"));
        }
        a.done();
        b.done();

        theObject = b.obj();
    }

    int numValid = 0;
    int numToRun = 1000;
    long long jsonSize = 0;

    for (int i = 4; i < theObject.objsize() - 1; i++) {
        BSONObj mine = theObject.copy();

        char* data = const_cast<char*>(mine.objdata());

        data[i] = 0xc8U;

        numToRun++;
        if (validateBSON(mine).isOK()) {
            numValid++;
            jsonSize += mine.jsonString().size();
            ASSERT_OK(validateBSON(mine));
        } else {
            ASSERT_NOT_OK(validateBSON(mine));
        }
    }

    LOGV2(20105,
          "MuckingData1: didn't crash valid/total: {numValid}/{numToRun} (want few valid ones)  "
          "jsonSize: {jsonSize}",
          "numValid"_attr = numValid,
          "numToRun"_attr = numToRun,
          "jsonSize"_attr = jsonSize);
}

TEST(BSONValidate, Fuzz) {
    int64_t seed = time(nullptr);
    LOGV2(20106, "BSONValidate Fuzz random seed: {seed}", "seed"_attr = seed);
    PseudoRandom randomSource(seed);

    BSONObj original =
        BSON("one" << 3 << "two" << 5 << "three" << BSONObj() << "four"
                   << BSON("five" << BSON("six" << 11)) << "seven"
                   << BSON_ARRAY("a" << "bb"
                                     << "ccc" << 5)
                   << "eight" << BSONDBRef("rrr", OID("01234567890123456789aaaa")) << "_id"
                   << OID("deadbeefdeadbeefdeadbeef") << "nine"
                   << BSONBinData("\x69\xb7", 2, BinDataGeneral) << "ten"
                   << Date_t::fromMillisSinceEpoch(44) << "eleven" << BSONRegEx("foooooo", "i"));

    int32_t fuzzFrequencies[] = {2, 10, 20, 100, 1000};
    for (size_t i = 0; i < sizeof(fuzzFrequencies) / sizeof(int32_t); ++i) {
        int32_t fuzzFrequency = fuzzFrequencies[i];

        // Copy the 'original' BSONObj to 'buffer'.
        std::vector<char> buffer(original.objdata(), original.objdata() + original.objsize());

        // Randomly flip bits in 'buffer', with probability determined by 'fuzzFrequency'. The
        // first four bytes, representing the size of the object, are excluded from bit
        // flipping.
        for (int32_t byteIdx = 4; byteIdx < original.objsize(); ++byteIdx) {
            for (int32_t bitIdx = 0; bitIdx < 8; ++bitIdx) {
                if (randomSource.nextInt32(fuzzFrequency) == 0) {
                    reinterpret_cast<unsigned char&>(buffer[byteIdx]) ^= (1U << bitIdx);
                }
            }
        }

        // There is no assert here because there is no other BSON validator oracle
        // to compare outputs against (BSONObj::valid() is a wrapper for validateBSON()).
        // Thus, the reason for this test is to ensure that validateBSON() doesn't trip
        // any ASAN or UBSAN check when fed fuzzed input.
        validateBSON(buffer.data(), buffer.size()).isOK();
    }
}

TEST(BSONValidateExtended, MD5Size) {
    // 16 byte string.
    auto properSizeMD5 = "aaaaaaaaaaaaaaaa";
    BSONObj x1 = BSON("md5" << BSONBinData(properSizeMD5, 16, MD5Type));
    ASSERT_OK(validateBSON(x1, mongo::BSONValidateModeEnum::kExtended));
    ASSERT_OK(validateBSON(x1, mongo::BSONValidateModeEnum::kFull));

    // 15 byte string.
    auto improperSizeMD5 = "aaaaaaaaaaaaaaa";
    BSONObj x2 = BSON("md5" << BSONBinData(improperSizeMD5, 15, MD5Type));
    Status status = validateBSON(x2, mongo::BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(x2, mongo::BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
}

struct BSONValidateArrayIndexingParam {
    std::string name;
    BSONObj obj;
    BSONValidateModeEnum mode;
    ErrorCodes::Error code;

    friend std::ostream& operator<<(std::ostream& os, const BSONValidateArrayIndexingParam& param) {
        os << "{name: " << param.name                   //
           << ", obj: " << param.obj                    //
           << ", mode: " << idl::serialize(param.mode)  //
           << ", code: " << param.code                  //
           << "}";
        return os;
    }
};

class BSONValidateArrayIndexing : public testing::TestWithParam<BSONValidateArrayIndexingParam> {
public:
    using AnyValue = std::variant<std::string, int, BSONObj, BSONArray>;

    struct NamedObj {
        std::string name;
        BSONObj obj;
    };

    struct ModeAndCode {
        BSONValidateModeEnum mode;
        ErrorCodes::Error code;
    };

private:
    static auto _combine(const std::vector<NamedObj>& namedObjs,
                         const std::vector<ModeAndCode>& modesAndCodes) {
        return testing::ConvertGenerator(
            testing::Combine(testing::ValuesIn(namedObjs), testing::ValuesIn(modesAndCodes)),
            [](const std::tuple<NamedObj, ModeAndCode>& proto) {
                const auto& [namedObj, modeAndCode] = proto;
                return BSONValidateArrayIndexingParam{
                    namedObj.name, namedObj.obj, modeAndCode.mode, modeAndCode.code};
            });
    }

    static BSONObj mkO(std::vector<std::pair<std::string_view, AnyValue>> fields) {
        BSONObjBuilder bob;
        for (auto&& [k, v] : fields)
            visit([&](auto&& alt) { bob.append(k, alt); }, v);
        return bob.obj();
    }

    static BSONArray mkA(std::vector<std::pair<std::string_view, AnyValue>> arr) {
        return BSONArray{mkO(std::move(arr))};
    }

public:
    static auto validTestValues() {
        return _combine(
            {
                {
                    "arr",
                    mkO({
                        {"obj",
                         mkA({
                             {"0", "1"},
                             {"1", "b"},
                         })},
                    }),
                },
                {
                    "longArray",
                    mkO({
                        {"obj",
                         mkA({
                             {"0", "a"},
                             {"1", "b"},
                             {"2", "c"},
                             {"3", "d"},
                             {"4", "e"},
                             {"5", "f"},
                             {"6", "g"},
                             {"7", "h"},
                             {"8", "i"},
                             {"9", "j"},
                             {"10", "k"},
                         })},
                    }),
                },
                {
                    "validNestedArraysAndObjects",
                    mkO({
                        {
                            "obj",
                            mkO({
                                {"arr",
                                 mkA({
                                     {"0",
                                      mkO({
                                          {"2", 1},
                                          {"1", 0},
                                          {"3",
                                           mkA({
                                               {"0", "a"},
                                               {"1", "b"},
                                           })},
                                          {"4", "b"},
                                      })},
                                 })},
                            }),
                        },
                    }),
                },
            },
            {
                {BSONValidateModeEnum::kDefault, ErrorCodes::OK},
                {BSONValidateModeEnum::kExtended, ErrorCodes::OK},
                {BSONValidateModeEnum::kFull, ErrorCodes::OK},
            });
    }

    static auto invalidTestValues() {
        return _combine(
            {
                {
                    "nonNumericalArray",
                    mkO({
                        {"obj",
                         mkA({
                             {"a", 1},
                             {"b", 2},
                         })},
                    }),
                },
                {
                    "nonSequentialArray",
                    mkO({
                        {"obj",
                         mkA({
                             {"1", "a"},
                             {"2", "b"},
                         })},
                    }),
                },
                {
                    "nestedArraysAndObjects",
                    mkO({
                        {"obj",
                         mkA({
                             {"0", "a"},
                             {"1",
                              mkA({
                                  {"0", "a"},
                                  {"2", "b"},
                              })},
                             {"2", "b"},
                         })},
                    }),
                },
                {
                    "longNonSequentialArray",
                    mkO({
                        {"obj",
                         mkA({
                             {"0", "a"},
                             {"1", "b"},
                             {"2", "c"},
                             {"3", "d"},
                             {"4", "e"},
                             {"5", "f"},
                             {"6", "g"},
                             {"7", "h"},
                             {"8", "i"},
                             {"9", "j"},
                             {"11", "k"},
                         })},
                    }),
                },
                {
                    "invalidNestedArraysAndObjects",
                    mkO({
                        {"obj",
                         mkO({
                             {"arr",
                              mkA({
                                  {"0",
                                   mkO({
                                       {"2", 1},
                                       {"3", 0},
                                       {"4",
                                        mkA({
                                            {"0", "a"},
                                            {"2", "b"},
                                        })},
                                       {"5", "b"},
                                   })},
                              })},
                         })},
                    }),
                },
            },
            {
                {BSONValidateModeEnum::kDefault, ErrorCodes::OK},
                {BSONValidateModeEnum::kExtended, ErrorCodes::OK},
                {BSONValidateModeEnum::kFull, ErrorCodes::NonConformantBSON},
            });
    }

    static std::string generateName(const testing::TestParamInfo<ParamType>& info) {
        return fmt::format("{}_{}", info.param.name, idl::serialize(info.param.mode));
    }
};

INSTANTIATE_TEST_SUITE_P(BSONArrayIndexesValid,
                         BSONValidateArrayIndexing,
                         BSONValidateArrayIndexing::validTestValues(),
                         BSONValidateArrayIndexing::generateName);

INSTANTIATE_TEST_SUITE_P(BSONArrayIndexesInvalid,
                         BSONValidateArrayIndexing,
                         BSONValidateArrayIndexing::invalidTestValues(),
                         BSONValidateArrayIndexing::generateName);

TEST_P(BSONValidateArrayIndexing, BSONArrayIndexes) {
    namespace m = unittest::match;
    const auto& p = GetParam();
    ASSERT_THAT(validateBSON(p.obj, p.mode), m::StatusIs(m::Eq(p.code), m::Any()));
}

TEST(BSONValidateExtended, BSONUTF8) {
    auto x1 = BSON("ValidString" << "\x00"
                                 << "ValidString2"
                                 << "str");
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended));
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull));

    // Invalid UTF-8 - 10000000; leading bit cannot be set for single byte UTF-8.
    x1 = BSON("InvalidOneByteString" << "\x80");
    auto status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull);
    ASSERT_EQ(status, ErrorCodes::NonConformantBSON);

    x1 = BSON("ValidTwoByteString" << "\x40\x40");
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended));
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull));

    // Invalid UTF-8 - 11011111 11001111; second bit of second byte cannot be set.
    x1 = BSON("InvalidTwoByteString" << "\xDF\xCF");
    status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull);
    ASSERT_EQ(status, ErrorCodes::NonConformantBSON);

    x1 = BSON("ValidThreeByteString" << "\x40\x40\x40");
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended));
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull));

    // Invalid UTF-8 - 11101111 10111111 11111111 - second bit of third byte cannot be set.
    x1 = BSON("InvalidThreeByteString" << "\xEF\xBF\xFF");
    status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull);
    ASSERT_EQ(status, ErrorCodes::NonConformantBSON);

    x1 = BSON("ValidFourByteString" << "\x40\x40\x40\x40");
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended));
    ASSERT_OK(validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull));

    // Invalid UTF-8 - 11110000 10011000 10011010 11111111 - second bit of fourth byte cannot be
    // set.
    x1 = BSON("InvalidFourByteString" << "\xF0\x98\x9A\xFF");
    status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(x1.objdata(), x1.objsize(), mongo::BSONValidateModeEnum::kFull);
    ASSERT_EQ(status, ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateFast, Empty) {
    BSONObj x;
    ASSERT_OK(validateBSON(x));
}

TEST(BSONValidateFast, RegEx) {
    BSONObjBuilder b;
    b.appendRegex("foo", "i");
    BSONObj x = b.obj();
    ASSERT_OK(validateBSON(x));
}

TEST(BSONValidateFast, Simple0) {
    BSONObj x;
    ASSERT_OK(validateBSON(x));

    x = BSON("foo" << 17 << "bar"
                   << "eliot");
    ASSERT_OK(validateBSON(x));
}

TEST(BSONValidateFast, Simple2) {
    char buf[64];
    for (int i = 1; i <= stdx::to_underlying(BSONType::jsTypeMax); i++) {
        BSONObjBuilder b;
        sprintf(buf, "foo%d", i);
        b.appendMinForType(buf, i);
        sprintf(buf, "bar%d", i);
        b.appendMaxForType(buf, i);
        BSONObj x = b.obj();
        ASSERT_OK(validateBSON(x));
    }
}


TEST(BSONValidateFast, Simple3) {
    BSONObjBuilder b;
    char buf[64];
    for (int i = 1; i <= stdx::to_underlying(BSONType::jsTypeMax); i++) {
        sprintf(buf, "foo%d", i);
        b.appendMinForType(buf, i);
        sprintf(buf, "bar%d", i);
        b.appendMaxForType(buf, i);
    }
    BSONObj x = b.obj();
    ASSERT_OK(validateBSON(x));
}

TEST(BSONValidateFast, NestedObject) {
    BSONObj x = BSON("a" << 1 << "b"
                         << BSON("c" << 2 << "d" << BSONArrayBuilder().obj() << "e"
                                     << BSON_ARRAY("1" << 2 << 3)));
    ASSERT_OK(validateBSON(x));
    ASSERT_NOT_OK(validateBSON(x.objdata(), x.objsize() / 2));
}

TEST(BSONValidateFast, AllTypesSimple) {
    BSONObj x = BSON(
        "1float" << 1.5  // 64-bit binary floating point
                 << "2string"
                 << "Hello"                                           // UTF-8 string
                 << "3document" << BSON("a" << 1)                     // Embedded document
                 << "4array" << BSON_ARRAY(1 << 2)                    // Array
                 << "5bindata" << BSONBinData("", 0, BinDataGeneral)  // Binary data
                 << "6undefined" << BSONUndefined  // Undefined (value) -- Deprecated
                 << "7objectid" << OID("deadbeefdeadbeefdeadbeef")  // ObjectId
                 << "8boolean" << true                              // Boolean
                 << "9datetime" << DATENOW                          // UTC datetime
                 << "10null" << BSONNULL                            // Null value
                 << "11regex" << BSONRegEx("reg.ex")                // Regular Expression
                 << "12dbref"
                 << BSONDBRef("db", OID("dbdbdbdbdbdbdbdbdbdbdbdb"))  // DBPointer -- Deprecated
                 << "13code" << BSONCode("(function(){})();")         // JavaScript code
                 << "14symbol" << BSONSymbol("symbol")                // Symbol. Deprecated
                 << "15code_w_s"
                 << BSONCodeWScope("(function(){})();",
                                   BSON("a" << 1))     // JavaScript code w/ scope
                 << "16int" << 42                      // 32-bit integer
                 << "17timestamp" << Timestamp(1, 2)   // Timestamp
                 << "18long" << 0x0123456789abcdefll   // 64-bit integer
                 << "19decimal" << Decimal128("0.30")  // 128-bit decimal floating point
    );
    ASSERT_OK(validateBSON(x));
}

TEST(BSONValidateFast, ErrorWithId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("_id", 1);
    appendInvalidStringElement("not_id", &bb);
    const BSONObj x = ob.done();
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(
        status.reason(),
        "Not null terminated string in element with field name 'not_id' in object with _id: 1");
}

TEST(BSONValidateFast, ErrorBeforeId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    appendInvalidStringElement("not_id", &bb);
    ob.append("_id", 1);
    const BSONObj x = ob.done();
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Not null terminated string in element with field name 'not_id' in object with "
                  "unknown _id");
}

TEST(BSONValidateFast, ErrorNoId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    appendInvalidStringElement("not_id", &bb);
    const BSONObj x = ob.done();
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Not null terminated string in element with field name 'not_id' in object with "
                  "unknown _id");
}

TEST(BSONValidateFast, ErrorIsInId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    appendInvalidStringElement("_id", &bb);
    const BSONObj x = ob.done();
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Not null terminated string in element with field name '_id' in object with "
                  "unknown _id");
}

TEST(BSONValidateFast, NonTopLevelId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("not_id1", BSON("_id" << "not the real _id"));
    appendInvalidStringElement("not_id2", &bb);
    const BSONObj x = ob.done();
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Not null terminated string in element with field name 'not_id2' in object with "
                  "unknown _id");
}

TEST(BSONValidateFast, UnterminatedStringErrorInNestedObjectWithId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("x", 2.0);
    appendInvalidStringElement("invalid", &bb);
    const BSONObj nestedInvalid = ob.done();
    const BSONObj x = BSON("_id" << 1 << "nested" << BSON_ARRAY("a" << "b" << nestedInvalid));
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Not null terminated string in element with field name 'nested.2.invalid' "
                  "in object with _id: 1");
}

TEST(BSONValidateFast, UnterminatedStringErrorInCodeWScope) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    appendInvalidStringElement("invalid", &bb);
    const BSONObj scope = ob.done();
    const BSONObj x = BSON("_id" << 1 << "cws" << BSONCodeWScope("code", scope));
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Not null terminated string in element with field name 'cws.invalid' "
                  "in object with _id: 1");
}

TEST(BSONValidateFast, UnterminatedStringErrorInNestedObjectWithoutId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("x", 2.0);
    appendInvalidStringElement("invalid", &bb);
    const BSONObj nestedInvalid = ob.done();
    const BSONObj x = BSON("nested" << BSON_ARRAY("a" << "b" << nestedInvalid));
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Not null terminated string in element with field name 'nested.2.invalid' "
                  "in object with unknown _id");
}

TEST(BSONValidateFast, InvalidObjectWithInvalidSizeInNestedObjectWithId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("x", 2.0);
    // Minimum size to pass validation is 5 bytes.
    appendObjectNameAndSize("invalid", &bb, 4);
    const BSONObj nestedInvalid = ob.done();
    const BSONObj x = BSON("_id" << 1 << "nested" << BSON_ARRAY("a" << "b" << nestedInvalid));
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Nested BSON object has to be at least 5 bytes: decoded length 4 in element "
                  "with field name 'nested.2.invalid' in object with _id: 1");
}

TEST(BSONValidateFast, InvalidObjectWithZeroSizeInNestedObjectWithId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("x", 2.0);
    appendObjectNameAndSize("invalid", &bb, 0);
    const BSONObj nestedInvalid = ob.done();
    const BSONObj x = BSON("_id" << 1 << "nested" << BSON_ARRAY("a" << "b" << nestedInvalid));
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Nested BSON object has to be at least 5 bytes: decoded length 0 in element "
                  "with field name 'nested.2.invalid' in object with _id: 1");
}

TEST(BSONValidateFast, InvalidObjectWithNegativeSizeInNestedObjectWithId) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("x", 2.0);
    appendObjectNameAndSize("invalid", &bb, -999);
    const BSONObj nestedInvalid = ob.done();
    const BSONObj x = BSON("_id" << 1 << "nested" << BSON_ARRAY("a" << "b" << nestedInvalid));
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Nested BSON object has to be at least 5 bytes: decoded length -999 in element "
                  "with field name 'nested.2.invalid' in object with _id: 1");
}

TEST(BSONValidateFast, InvalidObjectWithNegativeSizeInNestedObjectWithIdWithoutArray) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("x", 2.0);
    appendObjectNameAndSize("invalid", &bb, -888);
    const BSONObj nestedInvalid = ob.done();
    const BSONObj x = BSON("_id" << 1 << "nested" << nestedInvalid);
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Nested BSON object has to be at least 5 bytes: decoded length -888 in element "
                  "with field name 'nested.invalid' in object with _id: 1");
}

TEST(BSONValidateFast, InvalidObjectWithNegativeSizeInNestedObjectWithIdTopLevelField) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    ob.append("_id", 1);
    appendObjectNameAndSize("invalid", &bb, -777);
    const BSONObj x = ob.done();
    const Status status = validateBSON(x);
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(status.reason(),
                  "Nested BSON object has to be at least 5 bytes: decoded length -777 in element "
                  "with field name 'invalid' in object with _id: 1");
}

TEST(BSONValidateFast, StringHasSomething) {
    BufBuilder bb;
    BSONObjBuilder ob(bb);
    bb.appendChar(stdx::to_underlying(BSONType::string));
    bb.appendCStr("x");
    bb.appendNum(0);
    const BSONObj x = ob.done();
    ASSERT_EQUALS(5        // overhead
                      + 1  // type
                      + 2  // name
                      + 4  // size
                  ,
                  x.objsize());
    ASSERT_NOT_OK(validateBSON(x));
}

TEST(BSONValidateFast, BoolValuesAreValidated) {
    BSONObjBuilder bob;
    bob.append("x", false);
    const BSONObj obj = bob.done();
    ASSERT_OK(validateBSON(obj));
    const BSONElement x = obj["x"];
    // Legal, because we know that the BufBuilder gave
    // us back some heap memory, which isn't originally const.
    auto writable = const_cast<char*>(x.value());
    // The next few lines may look non-optimal and strange, however the assignment of a
    // signed char to int is not safe, generally speaking. Recall that the numeric_limits
    // library returns the limit as the type requested and that the signedness of char is
    // platform-dependent. We know in this case that all values of a byte need to be
    // tested, so we can hardcode the limits ourselves to sidestep casting issues and
    // warnings from clang-tidy.
    //
    // Loop iteration will be the following for platforms with:
    //    signed char: -128->127
    //  unsigned char: 128->255, 0->127
    int signed_char_min = -128;
    int signed_char_max = 127;
    for (int val = signed_char_min; val != signed_char_max + 1; ++val) {
        *writable = static_cast<char>(val);
        if ((val == 0) || (val == 1)) {
            ASSERT_OK(validateBSON(obj));
        } else {
            ASSERT_NOT_OK(validateBSON(obj));
        }
    }
}

TEST(BSONValidateFast, InvalidType) {
    // Encode an invalid BSON Object with an invalid type, x90.
    const char buffer[] = {'\x0c',
                           '\x00',
                           '\x00',
                           '\x00',
                           '\x90',
                           '\x41',
                           '\x00',
                           '\x10',
                           '\x00',
                           '\x00',
                           '\x00',
                           '\x00'};

    // Constructing the object is fine, but validating should fail.
    BSONObj obj(std::span{buffer, sizeof(buffer)});

    // Validate fails.
    ASSERT_NOT_OK(validateBSON(obj));

    // Make sure the binary buffer above indeed has the invalid type.
    ASSERT_THROWS_CODE(obj.woCompare(BSON("A" << 1)), DBException, 10320);
}

TEST(BSONValidateFast, PreciseValidationCorrectFieldNameSize) {
    auto scope = BSON("nested" << BSON("x" << 1) << "arr" << BSON_ARRAY(1));
    ASSERT_EQ(scope["nested"].fieldNameSize(), 7);
    ASSERT_EQ(scope["arr"].Obj()["0"].fieldNameSize(), 2);

    auto doc = BSON("a" << BSONCodeWScope("code", scope));
    ASSERT_OK(validateBSON(doc));
    ASSERT_EQ(doc["a"].fieldNameSize(), 2);
}

TEST(BSONValidateFast, ValidCodeWScope) {
    BSONObj obj = BSON("a" << BSONCodeWScope("code", BSON("c" << BSONObj())));
    ASSERT_OK(validateBSON(obj));
    obj = BSON("a" << BSONCodeWScope("code", BSON("c" << BSONArray() << "d" << BSONArray())));
    ASSERT_OK(validateBSON(obj));
}

BSONObj nest(int nesting) {
    return nesting < 1 ? BSON("i" << nesting) : BSON("i" << nesting << "o" << nest(nesting - 1));
}

TEST(BSONValidateFast, MaxNestingDepth) {
    BSONObj maxNesting = nest(BSONDepth::getMaxAllowableDepth());
    ASSERT_OK(validateBSON(maxNesting));

    BSONObj tooDeepNesting = nest(BSONDepth::getMaxAllowableDepth() + 1);
    Status status = validateBSON(tooDeepNesting);
    ASSERT_EQ(status.code(), ErrorCodes::Overflow);
}

// The validator scans field names with a vectorized probe over 16-byte chunks. These tests cover
// names around that boundary and positions near the end of the buffer, where the probe must fall
// back to the scalar scan instead of reading past the end.
TEST(BSONValidateFast, FieldNameLengthsAroundVectorChunk) {
    for (size_t nameLen = 1; nameLen <= 70; ++nameLen) {
        const std::string name(nameLen, 'f');
        BSONObj x = BSON(name << 1 << "z" << std::string(nameLen, 'v') << "n"
                              << BSON(name << BSON_ARRAY(1 << 2)));
        ASSERT_OK(validateBSON(x)) << "nameLen=" << nameLen;
        ASSERT_OK(validateBSON(x, BSONValidateModeEnum::kExtended)) << "nameLen=" << nameLen;
    }
}

TEST(BSONValidateFast, FieldNameLengthsManyFieldsMixed) {
    // Many fields with names of every length up to two chunks, so that each possible position of
    // the terminating NUL within a chunk is exercised repeatedly and at varying alignments.
    BSONObjBuilder b;
    for (size_t i = 0; i < 400; ++i) {
        const size_t nameLen = 1 + i % 40;
        std::string name(nameLen, static_cast<char>('a' + i % 26));
        name += std::to_string(i);  // keep names unique
        b.append(name, static_cast<int>(i));
    }
    BSONObj x = b.obj();
    ASSERT_OK(validateBSON(x));
    ASSERT_OK(validateBSON(x, BSONValidateModeEnum::kFull));
}

TEST(BSONValidateFast, FieldNameNearEndOfBufferUsesExactSizeAllocation) {
    // Copy into an exact-size heap allocation so sanitizers detect any read past the end of the
    // buffer, including by the vectorized name scan.
    for (size_t nameLen = 0; nameLen <= 40; ++nameLen) {
        const std::string name(nameLen, 'q');
        BSONObj x = BSON(name << 1);
        const size_t size = static_cast<size_t>(x.objsize());
        auto exact = std::make_unique<char[]>(size);
        memcpy(exact.get(), x.objdata(), size);
        ASSERT_OK(validateBSON(exact.get(), size)) << "nameLen=" << nameLen;
    }
}

// Returns an exact-size heap copy of 'bytes', so that sanitizers flag any read past its end.
std::unique_ptr<char[]> exactCopy(const std::string& bytes) {
    auto copy = std::make_unique<char[]>(bytes.size());
    memcpy(copy.get(), bytes.data(), bytes.size());
    return copy;
}

// Builds {<name>: null} as raw bytes: length, type, name, NUL, EOO.
std::string nullElementObject(const std::string& name) {
    std::string bytes(4, '\0');
    bytes += static_cast<char>(BSONType::null);
    bytes += name;
    bytes += '\0';
    bytes += '\0';  // EOO
    const auto len = static_cast<int32_t>(bytes.size());
    DataView(bytes.data()).write(tagLittleEndian(len));
    return bytes;
}

const BSONValidateModeEnum kAllValidateModes[] = {
    BSONValidateModeEnum::kDefault, BSONValidateModeEnum::kExtended, BSONValidateModeEnum::kFull};

TEST(BSONValidateFast, FieldNameWithoutTerminatorIsRejected) {
    // Replace the NUL that ends a field name while keeping the object's final EOO intact, so the
    // validator really scans the corrupted name. The scan starts at the type byte, so names of up
    // to 14 bytes end inside the first 16-byte chunk, up to 30 in the second, longer ones continue
    // with the scalar scan, and the shortest ones leave fewer than 16 bytes before the end.
    for (size_t nameLen = 0; nameLen <= 40; ++nameLen) {
        std::string bytes = nullElementObject(std::string(nameLen, 'q'));
        auto valid = exactCopy(bytes);
        for (auto mode : kAllValidateModes)
            ASSERT_OK(validateBSON(valid.get(), bytes.size(), mode)) << "nameLen=" << nameLen;

        // The scan now runs into the object's EOO, which leaves no room for the value.
        bytes[5 + nameLen] = 'x';
        auto corrupt = exactCopy(bytes);
        for (auto mode : kAllValidateModes)
            ASSERT_EQ(validateBSON(corrupt.get(), bytes.size(), mode).code(),
                      ErrorCodes::InvalidBSON)
                << "nameLen=" << nameLen << " mode=" << static_cast<int>(mode);
    }
}

TEST(BSONValidateFast, FieldNameScanAlignmentsAndByteValues) {
    // Every start alignment within a 16-byte chunk, every name length up to two chunks, and name
    // bytes with the high bit set or equal to 0x01, which must never be taken for a terminator.
    // The object is validated at the very end of an exact-size allocation.
    const char kNameBytes[] = {'a', '\x01', '\x7f', '\x80', '\xff'};
    for (size_t nameLen = 0; nameLen <= 34; ++nameLen) {
        std::string name;
        for (size_t i = 0; i < nameLen; ++i)
            name += kNameBytes[(i + nameLen) % sizeof(kNameBytes)];
        std::string bytes = nullElementObject(name);
        for (size_t offset = 0; offset < 16; ++offset) {
            auto buf = std::make_unique<char[]>(offset + bytes.size());
            memcpy(buf.get() + offset, bytes.data(), bytes.size());
            // Full mode would reject the non-UTF-8 names, so only check the structural modes.
            for (auto mode : {BSONValidateModeEnum::kDefault, BSONValidateModeEnum::kExtended})
                ASSERT_OK(validateBSON(buf.get() + offset, bytes.size(), mode))
                    << "nameLen=" << nameLen << " offset=" << offset;

            buf[offset + 5 + nameLen] = 'x';
            ASSERT_EQ(validateBSON(buf.get() + offset, bytes.size()).code(),
                      ErrorCodes::InvalidBSON)
                << "nameLen=" << nameLen << " offset=" << offset;
        }
    }
}

TEST(BSONValidateFast, RegexStringLengthsAroundVectorChunk) {
    // Regular expressions are two more NUL-terminated strings scanned the same way as field names.
    // Vary both the pattern and the options so each string crosses the 16-byte probe. Repeated 'x'
    // keeps the options valid for the extended and full modes.
    for (size_t patternLen = 0; patternLen <= 40; ++patternLen) {
        for (size_t optionsLen : {size_t{1}, size_t{14}, size_t{15}, size_t{16}, size_t{33}}) {
            BSONObjBuilder b;
            b.appendRegex("r", std::string(patternLen, 'p'), std::string(optionsLen, 'x'));
            BSONObj x = b.obj();
            std::string bytes(x.objdata(), x.objsize());
            auto valid = exactCopy(bytes);
            for (auto mode : kAllValidateModes)
                ASSERT_OK(validateBSON(valid.get(), bytes.size(), mode))
                    << "patternLen=" << patternLen << " optionsLen=" << optionsLen;

            // Layout: length(4), type(1), "r\0"(2), pattern, NUL, options, NUL, EOO.
            const size_t patternEnd = 7 + patternLen;
            const size_t optionsEnd = patternEnd + 1 + optionsLen;
            ASSERT_EQ(bytes[patternEnd], '\0');
            ASSERT_EQ(bytes[optionsEnd], '\0');
            ASSERT_EQ(optionsEnd + 2, bytes.size());

            // Unterminated options run into the EOO; unterminated pattern swallows the options,
            // so the options scan starts at the EOO. Both leave no room for the terminator.
            for (size_t corruptAt : {optionsEnd, patternEnd}) {
                std::string corrupted = bytes;
                corrupted[corruptAt] = 'x';
                auto corrupt = exactCopy(corrupted);
                for (auto mode : kAllValidateModes)
                    ASSERT_EQ(validateBSON(corrupt.get(), corrupted.size(), mode).code(),
                              ErrorCodes::InvalidBSON)
                        << "patternLen=" << patternLen << " optionsLen=" << optionsLen
                        << " corruptAt=" << corruptAt << " mode=" << static_cast<int>(mode);
            }
        }
    }
}

TEST(BSONValidateFast, EmptyAndTinyNestedObjects) {
    // Many objects end immediately after their header or after one short field, so most scans
    // start at an EOO byte.
    BSONObjBuilder b;
    for (int i = 0; i < 200; ++i) {
        BSONObjBuilder sub(b.subobjStart(std::to_string(i)));
        if (i % 2)
            sub.append("a", i);
        sub.append("e", BSONObj());
        sub.append("v", BSONArray());
    }
    BSONObj x = b.obj();
    ASSERT_OK(validateBSON(x));
    ASSERT_OK(validateBSON(x, BSONValidateModeEnum::kFull));
}

TEST(BSONValidateFast, ErrorTooShort) {
    BSONObj x;
    x = BSON("foo" << 17 << "bar"
                   << "eliot");
    ASSERT_OK(validateBSON(x));
    ASSERT_NOT_OK(validateBSON(x.objdata(), x.objsize() - 1));
    // Check if previous byte looks like EOO
    char badCopy[16384];
    memcpy(badCopy, x.objdata(), x.objsize() - 1);
    badCopy[x.objsize() - 2] = 0;
    ASSERT_NOT_OK(validateBSON(badCopy, x.objsize() - 1));
}

TEST(BSONValidateExtended, RegexOptions) {
    // Checks that RegEx with invalid options strings (either an unknown flag or not in
    // alphabetical order) throws a warning.
    std::pair<Status, Status> stats{Status::OK(), Status::OK()};
    auto fullyValidate = [&](BSONObj obj) {
        return std::pair{
            validateBSON(obj.objdata(), obj.objsize(), BSONValidateModeEnum::kExtended),
            validateBSON(obj.objdata(), obj.objsize(), BSONValidateModeEnum::kFull)};
    };
    BSONObj obj = BSON("a" << BSONRegEx("a*.conn", "ilmsux"));
    stats = fullyValidate(obj);
    ASSERT_OK(stats.first);
    ASSERT_OK(stats.second);

    obj = BSON("a" << BSONRegEx("a*.conn", "ilmxus"));
    stats = fullyValidate(obj);
    ASSERT_OK(stats.first);
    ASSERT_EQ(stats.second, ErrorCodes::NonConformantBSON);

    obj = BSON("a" << BSONRegEx("a*.conn", "ikl"));
    stats = fullyValidate(obj);
    ASSERT_OK(stats.first);
    ASSERT_EQ(stats.second, ErrorCodes::NonConformantBSON);

    obj = BSON("a" << BSONRegEx("a*.conn", "ilmz"));
    stats = fullyValidate(obj);
    ASSERT_OK(stats.first);
    ASSERT_EQ(stats.second, ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateExtended, UUIDLength) {
    // Checks that an invalid UUID length (!= 16 bytes) throws a warning.
    std::pair<Status, Status> stats{Status::OK(), Status::OK()};
    auto fullyValidate = [&](BSONObj obj) {
        return std::pair{validateBSON(obj, BSONValidateModeEnum::kExtended),
                         validateBSON(obj, BSONValidateModeEnum::kFull)};
    };
    BSONObj x = BSON("u" << BSONBinData("de", 2, BinDataType::newUUID));
    stats = fullyValidate(x);
    ASSERT_OK(stats.first);
    ASSERT_EQ(stats.second.code(), ErrorCodes::NonConformantBSON);

    x = BSON("u" << BSONBinData("aaaaaaaaaaaaaaaaaaaaaa", 22, BinDataType::newUUID));
    stats = fullyValidate(x);
    ASSERT_OK(stats.first);
    ASSERT_EQ(stats.second.code(), ErrorCodes::NonConformantBSON);

    // Checks that a valid UUID does not throw any warnings.
    x = BSON("u" << BSONBinData("abcdabcdabcdabcd", 16, BinDataType::newUUID));
    stats = fullyValidate(x);
    ASSERT_OK(stats.first);
    ASSERT_OK(stats.second);
}

TEST(BSONValidateExtended, DeprecatedTypes) {
    BSONObj obj = BSON("a" << BSONUndefined);
    Status status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);

    obj = BSON("b" << BSONDBRef("db", OID("dbdbdbdbdbdbdbdbdbdbdbdb")));
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);

    obj = BSON("c" << BSONSymbol("symbol"));
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);

    obj = BSON("d" << BSONCodeWScope("(function(){})();", BSON("a" << 1)));
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);

    obj = BSON("e" << BSONBinData("", 0, ByteArrayDeprecated));
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);

    obj = BSON("f" << BSONBinData("", 0, bdtUUID));
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateExtended, DuplicateFieldNames) {
    std::pair<Status, Status> stats{Status::OK(), Status::OK()};
    auto fullyValidate = [&](BSONObj obj) {
        return std::pair{
            validateBSON(obj.objdata(), obj.objsize(), BSONValidateModeEnum::kExtended),
            validateBSON(obj.objdata(), obj.objsize(), BSONValidateModeEnum::kFull)};
    };
    BSONObj x = BSON("a" << 1 << "b" << 2);
    stats = fullyValidate(x);
    ASSERT_OK(stats.first);
    ASSERT_OK(stats.second);

    x = BSON("a" << 1 << "b" << 1 << "a" << 3);
    stats = fullyValidate(x);
    ASSERT_OK(stats.first);
    ASSERT_EQ(stats.second, ErrorCodes::NonConformantBSON);

    x = BSON("a" << 1 << "b" << BSON("a" << 1 << "b" << BSON("a" << 1) << "a" << 3) << "c" << 3);
    stats = fullyValidate(x);
    ASSERT_OK(stats.first);
    ASSERT_EQ(stats.second, ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateExtended, BSONEncryptedValue) {
    BSONObj obj;
    Status status = Status::OK();
    FleBlobHeader blob;
    BSONBinData fle;

    {
        // Successful FLE2 Unindexed Encrypted Value
        memset(blob.keyUUID, 0, sizeof(blob.keyUUID));
        blob.originalBsonType = stdx::to_underlying(BSONType::string);
        blob.fleBlobSubtype =
            static_cast<int8_t>(EncryptedBinDataType::kFLE2UnindexedEncryptedValue);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, BSONValidateModeEnum::kExtended);
        ASSERT_OK(status);
    }

    {
        // Successful FLE2 Equality Indexed Value
        memset(blob.keyUUID, 0, sizeof(blob.keyUUID));
        blob.originalBsonType = stdx::to_underlying(BSONType::string);
        blob.fleBlobSubtype = static_cast<int8_t>(EncryptedBinDataType::kFLE2EqualityIndexedValue);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, BSONValidateModeEnum::kExtended);
        ASSERT_OK(status);
    }

    {
        // Successful FLE2 Range Indexed Value
        memset(blob.keyUUID, 0, sizeof(blob.keyUUID));
        blob.originalBsonType = stdx::to_underlying(BSONType::numberInt);
        blob.fleBlobSubtype = static_cast<int8_t>(EncryptedBinDataType::kFLE2RangeIndexedValue);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, BSONValidateModeEnum::kExtended);
        ASSERT_OK(status);
    }

    {
        // Successful FLE2 Equality Indexed Value V2
        memset(blob.keyUUID, 0, sizeof(blob.keyUUID));
        blob.originalBsonType = stdx::to_underlying(BSONType::string);
        blob.fleBlobSubtype =
            static_cast<int8_t>(EncryptedBinDataType::kFLE2EqualityIndexedValueV2);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, BSONValidateModeEnum::kExtended);
        ASSERT_OK(status);
    }

    {
        // Successful FLE2 Range Indexed Value V2
        memset(blob.keyUUID, 0, sizeof(blob.keyUUID));
        blob.originalBsonType = stdx::to_underlying(BSONType::numberInt);
        blob.fleBlobSubtype = static_cast<int8_t>(EncryptedBinDataType::kFLE2RangeIndexedValueV2);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, BSONValidateModeEnum::kExtended);
        ASSERT_OK(status);
    }

    {
        // Successful FLE2 Unindexed Encrypted Value V2
        memset(blob.keyUUID, 0, sizeof(blob.keyUUID));
        blob.originalBsonType = stdx::to_underlying(BSONType::string);
        blob.fleBlobSubtype =
            static_cast<int8_t>(EncryptedBinDataType::kFLE2UnindexedEncryptedValueV2);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, BSONValidateModeEnum::kExtended);
        ASSERT_OK(status);
    }

    {
        // Successful FLE2 Text Indexed Value
        memset(blob.keyUUID, 0, sizeof(blob.keyUUID));
        blob.originalBsonType = stdx::to_underlying(BSONType::string);
        blob.fleBlobSubtype = static_cast<int8_t>(EncryptedBinDataType::kFLE2TextIndexedValue);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, BSONValidateModeEnum::kExtended);
        ASSERT_OK(status);
    }

    {
        // Empty Encrypted BSON Value.
        auto emptyBinData = "";
        obj = BSON("a" << BSONBinData(emptyBinData, 0, Encrypt));
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kExtended);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kFull);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    }

    {
        // Encrypted BSON value subtype not supposed to persist.
        blob.originalBsonType = stdx::to_underlying(BSONType::string);
        blob.fleBlobSubtype = static_cast<int8_t>(EncryptedBinDataType::kFLE2Placeholder);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kExtended);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kFull);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    }

    {
        // Short Encrypted BSON Value.
        blob.originalBsonType = stdx::to_underlying(BSONType::string);
        blob.fleBlobSubtype =
            static_cast<int8_t>(EncryptedBinDataType::kFLE2UnindexedEncryptedValue);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader) - 1, BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kExtended);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kFull);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    }

    {
        // Unsupported original BSON subtype.
        blob.originalBsonType = stdx::to_underlying(BSONType::maxKey);
        blob.fleBlobSubtype =
            static_cast<int8_t>(EncryptedBinDataType::kFLE2UnindexedEncryptedValue);
        fle = BSONBinData(
            reinterpret_cast<const void*>(&blob), sizeof(FleBlobHeader), BinDataType::Encrypt);
        obj = BSON("a" << fle);
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kExtended);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
        status = validateBSON(obj, mongo::BSONValidateModeEnum::kFull);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    }
}

TEST(BSONValidateExtended, UnknownBinDataType) {
    BSONObj obj = BSON("unknownBinData" << BSONBinData("", 0, static_cast<BinDataType>(42)));

    ASSERT_OK(validateBSON(obj, BSONValidateModeEnum::kExtended));
    ASSERT_OK(validateBSON(obj, BSONValidateModeEnum::kFull));
}

TEST(BSONValidateColumn, BSONColumnInBSON) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    cb.append(BSON("a" << 1).getField("a"));
    cb.append(BSON("a" << 2).getField("a"));
    cb.append(BSON("a" << 1).getField("a"));
    BSONBinData columnData = cb.finalize();
    BSONObj obj = BSON("a" << columnData);
    Status status = validateBSON(obj, BSONValidateModeEnum::kDefault);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_OK(status);

    // Create a copy of the column buffer and change one important byte.
    std::vector<char> nonConformantBuf(columnData.length);
    memcpy(nonConformantBuf.data(), columnData.data, columnData.length);
    nonConformantBuf[0] = '0';
    columnData.data = nonConformantBuf.data();
    obj = BSON("a" << columnData);

    status = validateBSON(obj, BSONValidateModeEnum::kDefault);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnInBSONRespectsVersion) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    cb.append(BSON("a" << 1).getField("a"));
    cb.append(BSON("a" << 2).getField("a"));
    cb.append(BSON("a" << 1).getField("a"));
    BSONBinData columnData = cb.finalize();
    BSONObj obj = BSON("a" << columnData);

    // Create a copy of the column buffer and change one important byte.
    std::vector<char> nonConformantBuf(columnData.length);
    memcpy(nonConformantBuf.data(), columnData.data, columnData.length);
    nonConformantBuf[0] = '0';
    columnData.data = nonConformantBuf.data();
    obj = BSON("a" << columnData);

    // Default refuses bad column
    Status status = validateBSON(obj, BSONValidateModeEnum::kDefault);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    status = validateBSON(obj, BSONValidateModeEnum::kExtended);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    status = validateBSON(obj, BSONValidateModeEnum::kFull);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);

    // V2 refuses bad column
    status = validateBSON(obj, BSONValidateModeEnum::kDefault, mongo::V2_Column);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    status = validateBSON(obj, BSONValidateModeEnum::kExtended, mongo::V2_Column);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);
    status = validateBSON(obj, BSONValidateModeEnum::kFull, mongo::V2_Column);
    ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON);

    // V1 passes bad column on default/extended, refuses on full
    status = validateBSON(obj, BSONValidateModeEnum::kDefault, mongo::V1_Original);
    ASSERT_OK(status);
    status = validateBSON(obj, BSONValidateModeEnum::kExtended, mongo::V1_Original);
    ASSERT_EQ(status.code(), ErrorCodes::InvalidBSONColumn);
    status = validateBSON(obj, BSONValidateModeEnum::kFull, mongo::V1_Original);
    ASSERT_EQ(status.code(), ErrorCodes::InvalidBSONColumn);
}

TEST(BSONValidateColumn, BSONColumnDecompressionFailureReason) {
    // An int literal followed by a delta block control byte with an invalid scale index passes the
    // structural column check but fails decompression; the description must carry the
    // decompressor's reason.
    const char kBadColumn[] =
        "\x10\x00\x01\x00\x00\x00"
        "\x70\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00";
    BSONBinData badColumn{kBadColumn, sizeof(kBadColumn) - 1, BinDataType::Column};
    BSONObj obj = BSON("a" << badColumn);

    boost::optional<std::string> description;
    Status status =
        validateBSON(obj, BSONValidateModeEnum::kExtended, mongo::V2_Column, &description);
    EXPECT_EQ(status.code(), ErrorCodes::InvalidBSONColumn);
    ASSERT_TRUE(description);
    EXPECT_NE(description->find("BSONColumn decompression failed: "), std::string::npos)
        << *description;
}

TEST(BSONValidateColumn, BSONColumnMissingEOO) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));

    // Remove final EOO
    ASSERT_EQ(validateBSONColumn((char*)columnData.data, columnData.length - 1).code(),
              ErrorCodes::InvalidBSON);
    // Remove final EOO and 0 previous byte (check no overflow)
    ((char*)columnData.data)[columnData.length - 2] = 0;
    ASSERT_EQ(validateBSONColumn((char*)columnData.data, columnData.length - 1).code(),
              ErrorCodes::InvalidBSON);
}

TEST(BSONValidateColumn, BSONColumnFieldnameNotEmpty) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));

    char buf[1024];
    buf[0] = ((const char*)columnData.data)[0];
    buf[1] = 'f';
    buf[2] = 'o';
    buf[3] = 'o';
    memcpy(buf + 4, ((const char*)columnData.data) + 1, columnData.length - 1);

    ASSERT_EQ(validateBSONColumn(buf, columnData.length + 3).code(), ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnObjectLiteralMustEndWithEOO) {
    // An object or array literal whose declared length leaves a non-EOO byte at its end. The
    // column itself still ends with EOO, so this checks the literal's own terminator rather than
    // the column's. The literals hold field names on both sides of the 16-byte probe so the valid
    // case also scans them. Layout: literal (type byte, empty field name, embedded object), an
    // int32 literal (0x10, empty field name, value 1), then the column's EOO.
    const BSONObj objectLiteral =
        BSON("a" << 1 << "abcdefghijklm" << 2 << "abcdefghijklmnopqrstuvwxyz" << 3);
    const BSONObj arrayLiteral = BSON_ARRAY(1 << "x" << 3.5);
    for (auto [type, literal] :
         {std::pair{BSONType::object, objectLiteral}, std::pair{BSONType::array, arrayLiteral}}) {
        std::string bytes;
        bytes += static_cast<char>(type);
        bytes += '\0';
        bytes.append(literal.objdata(), literal.objsize());
        bytes.append("\x10\x00\x01\x00\x00\x00\x00", 7);
        const size_t literalEoo = 2 + literal.objsize() - 1;
        ASSERT_EQ(bytes[literalEoo], '\0');

        auto valid = exactCopy(bytes);
        for (auto mode : kAllValidateModes)
            ASSERT_OK(validateBSONColumn(valid.get(), static_cast<int>(bytes.size()), mode))
                << "type=" << typeName(type) << " mode=" << static_cast<int>(mode);
        ASSERT_OK(validateBSON(BSON("a" << BSONBinData(bytes.data(),
                                                       static_cast<int>(bytes.size()),
                                                       BinDataType::Column))));

        bytes[literalEoo] = '\x0a';  // The literal's EOO becomes a Null type byte.
        auto corrupt = exactCopy(bytes);
        const BSONObj invalidObj = BSON(
            "a" << BSONBinData(bytes.data(), static_cast<int>(bytes.size()), BinDataType::Column));
        for (auto mode : kAllValidateModes) {
            // The column validator reports the literal's own error code; once wrapped in a
            // document, column errors are reported as NonConformantBSON.
            ASSERT_EQ(
                validateBSONColumn(corrupt.get(), static_cast<int>(bytes.size()), mode).code(),
                ErrorCodes::InvalidBSON)
                << "type=" << typeName(type) << " mode=" << static_cast<int>(mode);
            boost::optional<std::string> description;
            Status status = validateBSON(invalidObj, mode, mongo::V2_Column, &description);
            ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON)
                << "type=" << typeName(type) << " mode=" << static_cast<int>(mode);
            ASSERT_TRUE(description);
            EXPECT_EQ(*description, "BSON literal content not terminated with EOO");
        }
    }
}

TEST(BSONValidateColumn, BSONColumnNoOverflowMissingAllEOOInColumn) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONBinData columnData = cb.finalize();
    for (int i = 0; i < columnData.length; ++i)
        if (((char*)columnData.data)[i] == 0)
            ((char*)columnData.data)[i] = 1;
    BSONObj obj = BSON("a" << columnData);
    ASSERT_EQ(validateBSON(obj, BSONValidateModeEnum::kDefault).code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnTrailingGarbage) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
    char badData[4096];
    memcpy(badData, columnData.data, columnData.length);
    badData[columnData.length] = 1;

    ASSERT_EQ(validateBSONColumn(badData, columnData.length + 1).code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnNoOverflowBadContent) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));

    // Remove all string null terminators, expect failure but not overflow
    for (int i = 0; i < columnData.length; ++i)
        if (((char*)columnData.data)[i] == 0)
            ((char*)columnData.data)[i] = 1;
    ASSERT_EQ(validateBSONColumn((char*)columnData.data, columnData.length).code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnNoOverflowMissingFieldname) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));

    ASSERT_EQ(validateBSONColumn((char*)columnData.data, 6 /* start of "a" */).code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnNoOverflowBadFieldname) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));

    for (int i = 6 /* start of "a" string */; i < columnData.length; ++i)
        if (((char*)columnData.data)[i] == 0)
            ((char*)columnData.data)[i] = 1;
    ASSERT_EQ(validateBSONColumn((char*)columnData.data, columnData.length).code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnNoOverflowBadLiteral) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));

    // Remove all string null terminators after string start, expect failure but not overflow
    for (int i = 6 /* start of "deadbeef" string */; i < columnData.length; ++i)
        if (((char*)columnData.data)[i] == 0)
            ((char*)columnData.data)[i] = 1;
    ASSERT_EQ(validateBSONColumn((char*)columnData.data, columnData.length).code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnInterleavedObjectPasses) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONObj subObj1 = BSON("b" << "inside");
    cb.append(subObj1);
    BSONObj subObj2 = BSON("b" << "outside");
    cb.append(subObj2);
    BSONObj subObj3 = BSON("b" << "gone");
    cb.append(subObj3);
    cb.append(BSON("c" << "foobar").getField("c"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
}

TEST(BSONValidateColumn, BSONColumnInterleavedArrayPasses) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));

    BSONArrayBuilder array;
    for (int i = 0; i < 10; i++) {
        array.append(i);
    }
    array.done();
    cb.append(array.arr());
    cb.append(BSON("c" << "foobar").getField("c"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
}

TEST(BSONValidateColumn, BSONColumnInterleavedNestedObjectPasses) {
    BSONColumnBuilder cb;
    cb.append(BSON("a" << "deadbeef").getField("a"));
    BSONObj subObj1 = BSON("d" << "inside");
    BSONObj subObj2 = BSON("c" << subObj1);
    BSONObj subObj3 = BSON("b" << subObj2);
    cb.append(subObj3);
    cb.append(BSON("c" << "foobar").getField("c"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
}

TEST(BSONValidateColumn, BSONColumnInterleavedEmptyObjectPasses) {
    BSONColumnBuilder cb;
    BSONObj subObj1;
    cb.append(subObj1);
    cb.append(BSON("c" << "foobar").getField("c"));
    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
}

TEST(BSONValidateColumn, BSONColumnInterleavedNestedInterleaved) {
    BufBuilder buffer;
    BSONObj ref = BSON("c" << 1);

    buffer.appendChar(bsoncolumn::kInterleavedStartControlByteLegacy);
    buffer.appendBuf(ref.objdata(), ref.objsize());
    buffer.appendChar(bsoncolumn::kInterleavedStartControlByteLegacy);
    buffer.appendBuf(ref.objdata(), ref.objsize());
    buffer.appendChar(0);
    buffer.appendChar(0);

    ASSERT_EQ(validateBSONColumn(buffer.buf(), buffer.len()), ErrorCodes::InvalidBSONColumn);
}

// Returns the raw bytes of a BSONColumn binary whose sole element is a nested binData/Column
// literal. Both nested-column tests use this payload; one validates it directly, the other
// wraps it inside a BSON document.
std::vector<char> makeNestedColumnBinary() {
    const char innerColumn[] = {'\0'};
    BufBuilder buf;
    buf.appendChar(stdx::to_underlying(BSONType::binData));
    buf.appendChar('\0');
    buf.appendNum(static_cast<int32_t>(sizeof(innerColumn)));
    buf.appendChar(static_cast<char>(BinDataType::Column));
    buf.appendBuf(innerColumn, sizeof(innerColumn));
    buf.appendChar('\0');
    return {buf.buf(), buf.buf() + buf.len()};
}

TEST(BSONValidateColumn, BSONColumnNestedColumnLiteralRejected) {
    // Manually construct a BSONColumn binary containing a binData/Column literal.
    // The builder already rejects this; here we test that the validator also catches it in
    // all validation modes when the binary is crafted directly.
    auto binary = makeNestedColumnBinary();
    ASSERT_EQ(validateBSONColumn(binary.data(), binary.size()).code(),
              ErrorCodes::InvalidBSONColumn);
}

TEST(BSONValidateColumn, BSONColumnNestedInBSONDocRejectedAllModes) {
    // Wrap a BSONColumn binary (that itself contains a nested Column literal) inside a regular
    // BSON document. All validation modes should reject it via _validateSpecial, which wraps the
    // inner InvalidBSONColumn as NonConformantBSON in the outer BSON document context.
    auto innerBuf = makeNestedColumnBinary();

    BSONObjBuilder outerBuilder;
    outerBuilder.appendBinData("col"sv, innerBuf.size(), BinDataType::Column, innerBuf.data());
    BSONObj outerObj = outerBuilder.obj();

    for (auto mode : {BSONValidateModeEnum::kDefault,
                      BSONValidateModeEnum::kExtended,
                      BSONValidateModeEnum::kFull}) {
        auto status = validateBSON(outerObj, mode, mongo::V2_Column);
        ASSERT_EQ(status.code(), ErrorCodes::NonConformantBSON)
            << "Expected rejection in mode " << static_cast<int>(mode);
    }
}

// Returns raw BSONColumn bytes: an interleaved start with the given reference object, then EOO.
std::vector<char> makeInterleavedColumnWithRef(BSONObj ref) {
    BufBuilder buf;
    buf.appendChar(bsoncolumn::kInterleavedStartControlByteLegacy);
    buf.appendBuf(ref.objdata(), ref.objsize());
    buf.appendChar('\0');
    return {buf.buf(), buf.buf() + buf.len()};
}

TEST(BSONValidateColumn, BSONColumnNestedColumnInInterleavedRefRejected) {
    // An interleaved reference object with a top-level binData/Column field must be rejected.
    const char innerCol[] = {'\0'};
    BSONObjBuilder refBuilder;
    refBuilder.appendBinData("a", sizeof(innerCol), BinDataType::Column, innerCol);
    auto binary = makeInterleavedColumnWithRef(refBuilder.obj());
    ASSERT_EQ(validateBSONColumn(binary.data(), binary.size()).code(),
              ErrorCodes::InvalidBSONColumn);
}

TEST(BSONValidateColumn, BSONColumnNestedColumnInInterleavedRefNestedRejected) {
    // A binData/Column field buried inside a sub-object of the reference must also be rejected.
    const char innerCol[] = {'\0'};
    BSONObjBuilder innerBuilder;
    innerBuilder.appendBinData("a", sizeof(innerCol), BinDataType::Column, innerCol);
    BSONObj ref = BSON("x" << innerBuilder.obj());
    auto binary = makeInterleavedColumnWithRef(ref);
    ASSERT_EQ(validateBSONColumn(binary.data(), binary.size()).code(),
              ErrorCodes::InvalidBSONColumn);
}

TEST(BSONValidateColumn, BSONColumnNoOverflowBlocksShort) {
    BSONColumnBuilder cb;
    for (int i = 0; i < 100; ++i)
        cb.append(BSON("a" << i).getField("a"));

    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
    /* Remove EOO and one block */
    ASSERT_EQ(validateBSONColumn((char*)columnData.data, columnData.length - 1 - 8).code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnBadExtendedSelector) {
    BSONColumnBuilder cb;
    for (int i = 0; i < 100; ++i)
        cb.append(BSON("a" << i).getField("a"));

    BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
    /* Change extended selector on a 7 selector to 14 */
    uint64_t block = ConstDataView((char*)columnData.data + 31) /* first 7 selector */
                         .read<LittleEndian<uint64_t>>();
    ASSERT_EQ(7, block & 15);  // Check that we found a 7 selector
    block = (14 << 4)          /* 14 extended selector */
        + 7                    /* original selector */
        + ((block >> 8) << 8); /* original blocks */
    DataView((char*)columnData.data + 31).write<LittleEndian<uint64_t>>(block);
    ASSERT_OK(validateBSONColumn((char*)columnData.data, columnData.length));
}

TEST(BSONValidateColumn, BSONColumnInterestingFuzzerInputs) {
    std::vector<std::string> base64s = {
        "EI8AAAAADAA=",                  // fieldname not empty
        "CgCwCrCwsLCwsLCwsAEAAAAAAAAA",  // non-zero delta off a jstNULL

        // non-zero delta off of strlength > 16
        "BQAjAAAAIwAAAAAAAABASHM/oaGhoaGhAAH1Tq9n//8AAAAAAABASHM/oaGhoaGhAAH1Tq9n//8AAAEA"};

    for (auto& base64 : base64s) {
        std::string data = base64::decode(base64.c_str());

        // Fuzzer checks that validateBSONColumn keeps us from
        // decoding strings with structural problems (incorrect strings
        // that handle gracefully are not currently guaranteed
        // to fail validation)
        try {
            if (validateBSONColumn(data.data(), data.size()).isOK())
                BSONColumn(data.data(), data.size()).size();
        } catch (...) {
        }
    }
}

TEST(BSONValidateColumn, BSONColumnWithCodeWScope) {
    BSONObj obj = BSON("a" << BSONCodeWScope("code", BSON("c" << 1)));
    BSONColumnBuilder cb;
    cb.append(obj.getField("a"));
    const BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn(static_cast<const char*>(columnData.data), columnData.length));
    ASSERT_OK(validateBSONColumn(static_cast<const char*>(columnData.data),
                                 columnData.length,
                                 BSONValidateModeEnum::kExtended));
    ASSERT_EQ(validateBSONColumn(static_cast<const char*>(columnData.data),
                                 columnData.length,
                                 BSONValidateModeEnum::kFull)
                  .code(),
              ErrorCodes::NonConformantBSON);
}

TEST(BSONValidateColumn, BSONColumnWithArrayNestedCodeWScope) {
    BSONObj obj = BSON("a" << BSONCodeWScope("code", BSON("c" << 1)));
    BSONArrayBuilder array;
    array.append(obj);
    array.done();
    BSONColumnBuilder cb;
    cb.append(array.arr());
    const BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn(static_cast<const char*>(columnData.data), columnData.length));
    ASSERT_OK(validateBSONColumn(static_cast<const char*>(columnData.data),
                                 columnData.length,
                                 BSONValidateModeEnum::kExtended));
    ASSERT_EQ(validateBSONColumn(static_cast<const char*>(columnData.data),
                                 columnData.length,
                                 BSONValidateModeEnum::kFull)
                  .code(),
              ErrorCodes::InvalidBSONColumn);
}

TEST(BSONValidateColumn, BSONColumnWithObjectNestedCodeWScope) {
    BSONObj obj = BSON("a" << BSONCodeWScope("code", BSON("c" << 1)));
    BSONColumnBuilder cb;
    cb.append(BSON("a" << obj));
    const BSONBinData columnData = cb.finalize();
    ASSERT_OK(validateBSONColumn(static_cast<const char*>(columnData.data), columnData.length));
    ASSERT_OK(validateBSONColumn(static_cast<const char*>(columnData.data),
                                 columnData.length,
                                 BSONValidateModeEnum::kExtended));
    ASSERT_EQ(validateBSONColumn(static_cast<const char*>(columnData.data),
                                 columnData.length,
                                 BSONValidateModeEnum::kFull)
                  .code(),
              ErrorCodes::InvalidBSONColumn);
}

/**
 * Returns an object nested 'depth' levels deep, where a flat object is depth 1.
 */
BSONObj makeNestedObject(int depth) {
    // Empty subdocuments don't count towards the depth level count so the innermost value is "1".
    BSONObj obj = BSON("a" << 1);
    for (int i = 1; i < depth; ++i) {
        obj = BSON("a" << obj);
    }
    return obj;
}

TEST(BSONValidateDepthForUserStorage, AcceptsShallowObject) {
    ASSERT_OK(validateBSONDepthForUserStorage(BSON("a" << BSON("b" << 1))));
}

TEST(BSONValidateDepthForUserStorage, AcceptsObjectAtTheLimit) {
    ASSERT_OK(
        validateBSONDepthForUserStorage(makeNestedObject(BSONDepth::getMaxDepthForUserStorage())));
}

TEST(BSONValidateDepthForUserStorage, RejectsObjectOneLevelPastTheLimit) {
    const auto tooDeep = makeNestedObject(BSONDepth::getMaxDepthForUserStorage() + 1);

    // This validation function only checks against the getMaxAllowableDepth() limit (ex: 200) which
    // is greater than the getMaxDepthForUserStorage() (ex: 180) limit.
    ASSERT_OK(validateBSON(tooDeep));
    // This validation function checks against the getMaxDepthForUserStorage() limit (1 depth level
    // less than what nested object created in this test is).
    ASSERT_EQ(validateBSONDepthForUserStorage(tooDeep).code(), ErrorCodes::Overflow);
}

TEST(BSONValidateDepthForUserStorage, EmptySubobjectDoesNotCountTowardDepth) {
    BSONObj obj = BSON("a" << BSONObj());
    for (std::uint32_t i = 1; i < BSONDepth::getMaxDepthForUserStorage(); ++i) {
        obj = BSON("a" << obj);
    }
    ASSERT_OK(validateBSONDepthForUserStorage(obj));
}

TEST(BSONValidateDepthForUserStorage, VisitorInvokedForTopLevelElements) {
    auto obj = BSON("a" << 1 << "b" << BSON("c" << 2) << "d" << BSON_ARRAY(3 << 4));
    std::vector<std::string> visited;
    auto status = validateBSONDepthForUserStorage(
        obj, [&](const BSONElement& e) { visited.emplace_back(e.fieldNameStringData()); });
    ASSERT_OK(status);
    ASSERT_THAT(visited, testing::ElementsAre("a", "b", "d"));
}

TEST(BSONValidateDepthForUserStorage, VisitorNotInvokedForNestedElements) {
    auto obj = BSON("a" << BSON("b" << BSON("c" << 1)));
    size_t count = 0;
    auto status = validateBSONDepthForUserStorage(obj, [&](const BSONElement& e) {
        ++count;
        ASSERT_EQ(e.fieldNameStringData(), "a");
    });
    ASSERT_OK(status);
    ASSERT_EQ(count, 1U);
}

TEST(BSONValidateDepthForUserStorage, VisitorNotInvokedForEmptyNestedObject) {
    auto obj = BSON("a" << BSONObj());
    size_t count = 0;
    auto status = validateBSONDepthForUserStorage(obj, [&](const BSONElement& e) {
        ++count;
        ASSERT_EQ(e.fieldNameStringData(), "a");
    });
    ASSERT_OK(status);
    ASSERT_EQ(count, 1U);
}

TEST(BSONValidateDepthForUserStorage, VisitorErrorIsReturned) {
    auto obj = BSON("a" << 1 << "b" << 2);
    auto status = validateBSONDepthForUserStorage(obj, [&](const BSONElement& e) {
        if (e.fieldNameStringData() == "b") {
            uasserted(ErrorCodes::BadValue, "bad b");
        }
    });
    namespace m = unittest::match;
    ASSERT_THAT(status, m::StatusIs(ErrorCodes::BadValue, "bad b"));
}

TEST(BSONValidateDepthForUserStorage, DepthValidationStillEnforcedWithVisitor) {
    const auto tooDeep = makeNestedObject(BSONDepth::getMaxDepthForUserStorage() + 1);
    bool visited = false;
    auto status = validateBSONDepthForUserStorage(tooDeep, [&](const BSONElement& e) {
        visited = true;
        ASSERT_EQ(e.fieldNameStringData(), "a");
    });
    namespace m = unittest::match;
    ASSERT_THAT(status, m::StatusIs(ErrorCodes::Overflow, testing::_));
    ASSERT(visited);
}

}  // namespace
}  // namespace mongo
