// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/client/sdam/sdam_datatypes.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/unittest/unittest.h"

#include <string>
#include <vector>

namespace mongo::sdam {
namespace {

BSONObjBuilder okBuilder() {
    BSONObjBuilder builder;
    builder.append("ok", 1);
    return builder;
}

BSONObj validTopologyVersionBSON() {
    return TopologyVersion(OID::max(), 0).toBSON();
}

struct MalformedReplyCase {
    std::string name;
    BSONObj reply;
};

class MalformedHelloReplyTest : public testing::TestWithParam<MalformedReplyCase> {};

TEST_P(MalformedHelloReplyTest, ParseFails) {
    EXPECT_NOT_OK(parseSdamHelloReply(GetParam().reply).getStatus());
}

TEST_P(MalformedHelloReplyTest, HelloOutcomeIsFailure) {
    const auto outcome = HelloOutcome(HostAndPort("foo:1234"), GetParam().reply, HelloRTT::min());
    EXPECT_FALSE(outcome.isSuccess());
    EXPECT_FALSE(outcome.getErrorMsg().empty());
    EXPECT_FALSE(outcome.getResponse());
    EXPECT_FALSE(outcome.getRtt());
}

INSTANTIATE_TEST_SUITE_P(
    SdamDatatypes,
    MalformedHelloReplyTest,
    testing::Values(
        MalformedReplyCase{"HostsNotAnArray", okBuilder().append("hosts", "foo:1234").obj()},
        MalformedReplyCase{"PassivesNotAnArray", okBuilder().append("passives", "foo:1234").obj()},
        MalformedReplyCase{"ArbitersNotAnArray", okBuilder().append("arbiters", "foo:1234").obj()},
        MalformedReplyCase{"HostsWithNonStringEntry",
                           okBuilder().appendArray("hosts", BSON_ARRAY("foo:1234" << 5)).obj()},
        MalformedReplyCase{"SetNameNotAString", okBuilder().append("setName", 1).obj()},
        MalformedReplyCase{"TopologyVersionNotAnObject",
                           okBuilder().append("topologyVersion", "bad").obj()},
        MalformedReplyCase{"MalformedReplyWithValidTopologyVersion",
                           okBuilder()
                               .append("topologyVersion", validTopologyVersionBSON())
                               .append("setName", 1)
                               .obj()},
        MalformedReplyCase{"HostsWithInvalidAddress",
                           okBuilder().appendArray("hosts", BSON_ARRAY("foo:notaport")).obj()},
        MalformedReplyCase{"PrimaryWithInvalidAddress",
                           okBuilder().append("primary", "foo:notaport").obj()},
        MalformedReplyCase{"MeWithInvalidAddress", okBuilder().append("me", "foo:notaport").obj()}),
    [](const testing::TestParamInfo<MalformedReplyCase>& info) { return info.param.name; });

TEST(SdamDatatypesTest, MalformedReplyOutcomeKeepsWellFormedTopologyVersion) {
    const auto reply = okBuilder()
                           .append("topologyVersion", validTopologyVersionBSON())
                           .append("setName", 1)
                           .obj();
    const auto outcome = HelloOutcome(HostAndPort("foo:1234"), reply, HelloRTT::min());
    EXPECT_FALSE(outcome.isSuccess());
    EXPECT_TRUE(outcome.getTopologyVersion());
}

TEST(SdamDatatypesTest, MalformedReplyOutcomeIgnoresMalformedTopologyVersion) {
    const auto reply = okBuilder().append("topologyVersion", "bad").obj();
    const auto outcome = HelloOutcome(HostAndPort("foo:1234"), reply, HelloRTT::min());
    EXPECT_FALSE(outcome.isSuccess());
    EXPECT_FALSE(outcome.getTopologyVersion());
}

TEST(SdamDatatypesTest, ParseSdamHelloReplyIgnoresUnknownFields) {
    auto reply = okBuilder().append("someFutureField", 1).obj();
    ASSERT_OK(parseSdamHelloReply(reply).getStatus());
}

TEST(SdamDatatypesTest, ParseSdamHelloReplyDefaultsWireVersionsToZero) {
    auto swReply = parseSdamHelloReply(okBuilder().obj());
    ASSERT_OK(swReply.getStatus());
    EXPECT_EQ(swReply.getValue().getMinWireVersion(), 0);
    EXPECT_EQ(swReply.getValue().getMaxWireVersion(), 0);
}

TEST(SdamDatatypesTest, SuccessfulOutcomeWithoutTopologyVersion) {
    const auto outcome = HelloOutcome(HostAndPort("foo:1234"), okBuilder().obj(), HelloRTT::min());
    EXPECT_TRUE(outcome.isSuccess());
    EXPECT_TRUE(outcome.getReply());
    EXPECT_FALSE(outcome.getTopologyVersion());
}

TEST(SdamDatatypesTest, SuccessfulOutcomeKeepsTopologyVersion) {
    const auto reply = okBuilder().append("topologyVersion", validTopologyVersionBSON()).obj();
    const auto outcome = HelloOutcome(HostAndPort("foo:1234"), reply, HelloRTT::min());
    EXPECT_TRUE(outcome.isSuccess());
    EXPECT_TRUE(outcome.getTopologyVersion());
}

TEST(SdamDatatypesTest, ExtractTopologyVersion) {
    EXPECT_FALSE(extractTopologyVersion(BSONObj()));
    EXPECT_FALSE(extractTopologyVersion(BSON("topologyVersion" << 5)));
    EXPECT_FALSE(extractTopologyVersion(BSON("topologyVersion" << BSON("processId" << 1))));
    EXPECT_TRUE(extractTopologyVersion(BSON("topologyVersion" << validTopologyVersionBSON())));
}

TEST(SdamDatatypesTest, FailedOutcomeKeepsWellFormedTopologyVersion) {
    const auto outcome =
        HelloOutcome(HostAndPort("foo:1234"),
                     BSON("ok" << 0 << "topologyVersion" << validTopologyVersionBSON()),
                     "an error occurred");
    EXPECT_FALSE(outcome.isSuccess());
    EXPECT_TRUE(outcome.getTopologyVersion());
}

TEST(SdamDatatypesTest, FailedOutcomeIgnoresMalformedTopologyVersion) {
    const auto outcome = HelloOutcome(
        HostAndPort("foo:1234"), BSON("ok" << 0 << "topologyVersion" << 5), "an error occurred");
    EXPECT_FALSE(outcome.isSuccess());
    EXPECT_FALSE(outcome.getTopologyVersion());
}

}  // namespace
}  // namespace mongo::sdam
