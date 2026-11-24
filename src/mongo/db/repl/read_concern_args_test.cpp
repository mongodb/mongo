// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/read_concern_args.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/unittest/unittest.h"

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace repl {
namespace {

TEST(ReadAfterParse, AfterClusterTimeOnly) {
    ReadConcernArgs readConcern;
    auto afterClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_OK(readConcern.initialize(BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                                                 << BSON(ReadConcernArgs::kAfterClusterTimeFieldName
                                                         << afterClusterTime.asTimestamp()))));
    auto argsAfterClusterTime = readConcern.getArgsAfterClusterTime();
    ASSERT_TRUE(argsAfterClusterTime);
    ASSERT_TRUE(!readConcern.getArgsOpTime());
    ASSERT_TRUE(afterClusterTime == *argsAfterClusterTime);
}

TEST(ReadAfterParse, AfterClusterTimeAndLevelLocal) {
    ReadConcernArgs readConcern;
    // Must have level=majority
    auto afterClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kAfterClusterTimeFieldName
                            << afterClusterTime.asTimestamp() << ReadConcernArgs::kLevelFieldName
                            << "local"))));
    auto argsAfterClusterTime = readConcern.getArgsAfterClusterTime();
    ASSERT_TRUE(argsAfterClusterTime);
    ASSERT_TRUE(!readConcern.getArgsOpTime());
    ASSERT_TRUE(afterClusterTime == *argsAfterClusterTime);
    ASSERT(ReadConcernLevel::kLocalReadConcern == readConcern.getLevel());
}

TEST(ReadAfterParse, AfterClusterTimeAndLevelMajority) {
    ReadConcernArgs readConcern;
    // Must have level=majority
    auto afterClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kAfterClusterTimeFieldName
                            << afterClusterTime.asTimestamp() << ReadConcernArgs::kLevelFieldName
                            << "majority"))));
    auto argsAfterClusterTime = readConcern.getArgsAfterClusterTime();
    ASSERT_TRUE(argsAfterClusterTime);
    ASSERT_TRUE(!readConcern.getArgsOpTime());
    ASSERT_TRUE(afterClusterTime == *argsAfterClusterTime);
    ASSERT(ReadConcernLevel::kMajorityReadConcern == readConcern.getLevel());
}

TEST(ReadAfterParse, AfterClusterTimeAndLevelSnapshot) {
    ReadConcernArgs readConcern;
    auto afterClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kAfterClusterTimeFieldName
                            << afterClusterTime.asTimestamp() << ReadConcernArgs::kLevelFieldName
                            << "snapshot"))));
    auto argsAfterClusterTime = readConcern.getArgsAfterClusterTime();
    ASSERT_TRUE(argsAfterClusterTime);
    ASSERT_TRUE(!readConcern.getArgsOpTime());
    ASSERT_TRUE(afterClusterTime == *argsAfterClusterTime);
    ASSERT(ReadConcernLevel::kSnapshotReadConcern == readConcern.getLevel());
}

TEST(ReadAfterParse, AtClusterTimeOnly) {
    ReadConcernArgs readConcern;
    auto atClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_EQ(ErrorCodes::InvalidOptions,
              readConcern.initialize(BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                                                 << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                                         << atClusterTime.asTimestamp()))));
}

TEST(ReadAfterParse, AtClusterTimeAndLevelSnapshot) {
    ReadConcernArgs readConcern;
    auto atClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                            << atClusterTime.asTimestamp() << ReadConcernArgs::kLevelFieldName
                            << "snapshot"))));
    auto argsAtClusterTime = readConcern.getArgsAtClusterTime();
    ASSERT_TRUE(argsAtClusterTime);
    ASSERT_FALSE(readConcern.getArgsOpTime());
    ASSERT_FALSE(readConcern.getArgsAfterClusterTime());
    ASSERT(ReadConcernLevel::kSnapshotReadConcern == readConcern.getLevel());
}

TEST(ReadAfterParse, AtClusterTimeAndLevelMajority) {
    ReadConcernArgs readConcern;
    auto atClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_EQ(ErrorCodes::InvalidOptions,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                      << atClusterTime.asTimestamp()
                                      << ReadConcernArgs::kLevelFieldName << "majority"))));
}

TEST(ReadAfterParse, AtClusterTimeAndLevelLocal) {
    ReadConcernArgs readConcern;
    auto atClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_EQ(ErrorCodes::InvalidOptions,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                      << atClusterTime.asTimestamp()
                                      << ReadConcernArgs::kLevelFieldName << "local"))));
}

TEST(ReadAfterParse, AtClusterTimeAndLevelAvailable) {
    ReadConcernArgs readConcern;
    auto atClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_EQ(ErrorCodes::InvalidOptions,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                      << atClusterTime.asTimestamp()
                                      << ReadConcernArgs::kLevelFieldName << "available"))));
}

TEST(ReadAfterParse, AtClusterTimeAndLevelLinearizable) {
    ReadConcernArgs readConcern;
    auto atClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_EQ(ErrorCodes::InvalidOptions,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                      << atClusterTime.asTimestamp()
                                      << ReadConcernArgs::kLevelFieldName << "linearizable"))));
}

TEST(ReadAfterParse, LevelMajorityOnly) {
    ReadConcernArgs readConcern;
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kLevelFieldName << "majority"))));

    ASSERT_TRUE(!readConcern.getArgsOpTime());
    ASSERT_TRUE(!readConcern.getArgsAfterClusterTime());
    ASSERT_TRUE(ReadConcernLevel::kMajorityReadConcern == readConcern.getLevel());
}

TEST(ReadAfterParse, LevelSnapshotOnly) {
    ReadConcernArgs readConcern;
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kLevelFieldName << "snapshot"))));

    ASSERT_TRUE(!readConcern.getArgsAfterClusterTime());
    ASSERT_TRUE(!readConcern.getArgsAtClusterTime());
    ASSERT_TRUE(ReadConcernLevel::kSnapshotReadConcern == readConcern.getLevel());
}

TEST(ReadAfterParse, Empty) {
    ReadConcernArgs readConcern;
    ASSERT_OK(readConcern.initialize(BSON("find" << "test")));

    ASSERT_TRUE(!readConcern.getArgsAfterClusterTime());
    ASSERT(ReadConcernLevel::kLocalReadConcern == readConcern.getLevel());
}

TEST(ReadAfterParse, BadRootType) {
    ReadConcernArgs readConcern;
    ASSERT_NOT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName << "x")));
}

TEST(ReadAfterParse, BadAtClusterTimeType) {
    ReadConcernArgs readConcern;
    ASSERT_EQ(ErrorCodes::TypeMismatch,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                      << 2 << ReadConcernArgs::kLevelFieldName << "snapshot"))));
}

TEST(ReadAfterParse, BadAtClusterTimeValue) {
    ReadConcernArgs readConcern;
    ASSERT_EQ(ErrorCodes::InvalidOptions,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                      << LogicalTime::kUninitialized.asTimestamp()
                                      << ReadConcernArgs::kLevelFieldName << "snapshot"))));
}

TEST(ReadAfterParse, OpTimeNotNeededForValidReadConcern) {
    ReadConcernArgs readConcern;
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName << BSONObj())));
}

TEST(ReadAfterParse, BadLevelType) {
    ReadConcernArgs readConcern;
    ASSERT_EQ(ErrorCodes::TypeMismatch,
              readConcern.initialize(BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                                                 << BSON(ReadConcernArgs::kLevelFieldName << 7))));
}

TEST(ReadAfterParse, BadLevelValue) {
    ReadConcernArgs readConcern;
    ASSERT_NOT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kLevelFieldName << "seven is not a real level"))));
}

TEST(ReadAfterParse, BadOption) {
    ReadConcernArgs readConcern;
    ASSERT_NOT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName << BSON("asdf" << 1))));
}

TEST(ReadAfterParse, AfterOpTimeRejected) {
    // 'afterOpTime' was removed from the IDL (SERVER-29729). It must be rejected as an unknown
    // field at parse time, regardless of what other valid fields are present.
    ReadConcernArgs readConcern;
    ASSERT_EQ(ErrorCodes::IDLUnknownField,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON("afterOpTime"
                                      << BSON(OpTime::kTimestampFieldName
                                              << Timestamp(20, 30) << OpTime::kTermFieldName << 2)
                                      << ReadConcernArgs::kLevelFieldName << "majority"))));
}

TEST(ReadAfterParse, InternalOpTimeConstructorRoundTrip) {
    // afterOpTime is no longer on the wire protocol, but ReadConcernArgs still supports it
    // internally for callers that need a real term. Verify the constructor and getTargetOpTime()
    // preserve the term.
    ReadConcernArgs readConcern(OpTime(Timestamp(20, 30), 2),
                                ReadConcernLevel::kMajorityReadConcern);
    ASSERT_TRUE(readConcern.getArgsOpTime());
    ASSERT_TRUE(!readConcern.getArgsAfterClusterTime());
    auto argsOpTime = readConcern.getArgsOpTime();
    ASSERT_EQ(Timestamp(20, 30), argsOpTime->getTimestamp());
    ASSERT_EQ(2, argsOpTime->getTerm());
    ASSERT(ReadConcernLevel::kMajorityReadConcern == readConcern.getLevel());

    auto targetOpTime = readConcern.getTargetOpTime();
    ASSERT_EQ(Timestamp(20, 30), targetOpTime.getTimestamp());
    ASSERT_EQ(2, targetOpTime.getTerm());
}

TEST(ReadAfterParse, AtClusterTimeAndAfterClusterTime) {
    ReadConcernArgs readConcern;
    auto clusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_EQ(ErrorCodes::InvalidOptions,
              readConcern.initialize(
                  BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                              << BSON(ReadConcernArgs::kAtClusterTimeFieldName
                                      << clusterTime.asTimestamp()
                                      << ReadConcernArgs::kAfterClusterTimeFieldName
                                      << clusterTime.asTimestamp()
                                      << ReadConcernArgs::kLevelFieldName << "snapshot"))));
}

TEST(ReadAfterSerialize, Empty) {
    BSONObjBuilder builder;
    ReadConcernArgs readConcern;
    readConcern.appendInfo(&builder);

    BSONObj obj(builder.done());

    ASSERT_BSONOBJ_EQ(BSON(ReadConcernArgs::kReadConcernFieldName << BSONObj()), obj);
}

TEST(ReadAfterSerialize, AfterClusterTimeOnly) {
    BSONObjBuilder builder;
    auto afterClusterTime = LogicalTime(Timestamp(20, 30));
    ReadConcernArgs readConcern(afterClusterTime, boost::none);
    readConcern.appendInfo(&builder);

    BSONObj expectedObj(BSON(
        ReadConcernArgs::kReadConcernFieldName
        << BSON(ReadConcernArgs::kAfterClusterTimeFieldName << afterClusterTime.asTimestamp())));

    ASSERT_BSONOBJ_EQ(expectedObj, builder.done());
}

TEST(ReadAfterSerialize, CommitLevelOnly) {
    BSONObjBuilder builder;
    ReadConcernArgs readConcern(ReadConcernLevel::kLocalReadConcern);
    readConcern.appendInfo(&builder);

    BSONObj expectedObj(BSON(ReadConcernArgs::kReadConcernFieldName
                             << BSON(ReadConcernArgs::kLevelFieldName << "local")));

    ASSERT_BSONOBJ_EQ(expectedObj, builder.done());
}

TEST(ReadAfterSerialize, iAfterCLusterTimeAndLevel) {
    BSONObjBuilder builder;
    auto afterClusterTime = LogicalTime(Timestamp(20, 30));
    ReadConcernArgs readConcern(afterClusterTime, ReadConcernLevel::kMajorityReadConcern);
    readConcern.appendInfo(&builder);

    BSONObj expectedObj(BSON(ReadConcernArgs::kReadConcernFieldName
                             << BSON(ReadConcernArgs::kLevelFieldName
                                     << "majority" << ReadConcernArgs::kAfterClusterTimeFieldName
                                     << afterClusterTime.asTimestamp())));

    ASSERT_BSONOBJ_EQ(expectedObj, builder.done());
}

TEST(ReadAfterSerialize, AtClusterTimeAndLevelSnapshot) {
    BSONObjBuilder builder;
    ReadConcernArgs readConcern;
    auto atClusterTime = LogicalTime(Timestamp(20, 30));
    ASSERT_OK(readConcern.initialize(
        BSON("find" << "test" << ReadConcernArgs::kReadConcernFieldName
                    << BSON(ReadConcernArgs::kLevelFieldName
                            << "snapshot" << ReadConcernArgs::kAtClusterTimeFieldName
                            << atClusterTime.asTimestamp()))));

    readConcern.appendInfo(&builder);

    BSONObj expectedObj(BSON(ReadConcernArgs::kReadConcernFieldName
                             << BSON(ReadConcernArgs::kLevelFieldName
                                     << "snapshot" << ReadConcernArgs::kAtClusterTimeFieldName
                                     << atClusterTime.asTimestamp())));

    ASSERT_BSONOBJ_EQ(expectedObj, builder.done());
}

}  // unnamed namespace
}  // namespace repl
}  // namespace mongo
