// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * IDL-parse-time validation tests for the analyze command. These exercise only the IDL parser
 * generated from src/mongo/db/query/analyze_command.idl — no opCtx, no catalog, no fixture.
 * Runtime checks that require a real collection acquisition live in
 * jstests/noPassthrough/query/query-optimization/analyze_sample_persist.js and
 * analyze_field_stats_persist.js instead.
 */

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/query/analyze_command_gen.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <string>
#include <variant>
#include <vector>

namespace mongo {
namespace {

TEST(AnalyzeCommandParseTest, SampleSizeRejectsZero) {
    auto cmd = BSON("analyze" << "myColl"
                              << "$db" << "test"
                              << "statType" << "histograms"
                              << "key" << "a"
                              << "sampleSize" << 0);
    ASSERT_THROWS_CODE(AnalyzeCommandRequest::parse(cmd, IDLParserContext("analyze")),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST(AnalyzeCommandParseTest, SampleSizeRejectsNegative) {
    auto cmd = BSON("analyze" << "myColl"
                              << "$db" << "test"
                              << "statType" << "histograms"
                              << "key" << "a"
                              << "sampleSize" << -1);
    ASSERT_THROWS_CODE(AnalyzeCommandRequest::parse(cmd, IDLParserContext("analyze")),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST(AnalyzeCommandParseTest, StatTypeRejectsUnknownValue) {
    auto cmd = BSON("analyze" << "myColl"
                              << "$db" << "test"
                              << "statType" << "invalid_statType");
    ASSERT_THROWS_CODE(AnalyzeCommandRequest::parse(cmd, IDLParserContext("analyze")),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST(AnalyzeCommandParseTest, StatTypeIsRequired) {
    auto cmd = BSON("analyze" << "myColl"
                              << "$db" << "test"
                              << "key" << "a.b");
    ASSERT_THROWS_CODE(AnalyzeCommandRequest::parse(cmd, IDLParserContext("analyze")),
                       DBException,
                       ErrorCodes::IDLFailedToParse);
}

TEST(AnalyzeCommandParseTest, FieldStatsStatTypeParses) {
    auto cmd = BSON("analyze" << "myColl"
                              << "$db" << "test"
                              << "statType" << "fieldStats"
                              << "key" << "a.b");
    auto request = AnalyzeCommandRequest::parse(cmd, IDLParserContext("analyze"));
    ASSERT(request.getStatType() == AnalyzeStatTypeEnum::kFieldStats);
    ASSERT_EQ(std::get<std::string>(*request.getKey()), "a.b");
}

TEST(AnalyzeCommandParseTest, FieldStatsStatTypeParsesTupleKey) {
    auto cmd = BSON("analyze" << "myColl"
                              << "$db" << "test"
                              << "statType" << "fieldStats"
                              << "key" << BSON_ARRAY("a.b" << "c"));
    auto request = AnalyzeCommandRequest::parse(cmd, IDLParserContext("analyze"));
    ASSERT(request.getStatType() == AnalyzeStatTypeEnum::kFieldStats);
    const auto& paths = std::get<std::vector<std::string>>(*request.getKey());
    ASSERT_EQ(paths, (std::vector<std::string>{"a.b", "c"}));
}

}  // namespace
}  // namespace mongo
