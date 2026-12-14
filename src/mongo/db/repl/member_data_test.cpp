// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/member_data.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/repl/member_id.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/repl_set_config.h"
#include "mongo/db/repl/repl_set_heartbeat_response.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/time_support.h"

#include <cstdint>
#include <string>

namespace mongo {
namespace repl {
namespace {

using otel::metrics::MetricName;
using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

// The log emitted whenever a member reports a lastWritten OpTime lower than the one it reported in
// its previous heartbeat response.
constexpr int32_t kOpTimeWentBackInTimeLogId = 13529500;
constexpr int32_t kOpTimeCaughtUpToMaxLogId = 13529501;

const HostAndPort kMemberHostAndPort("node1", 12345);
const MemberId kMemberId(1);
const MemberId kOtherMemberId(2);
const auto kMemberIdAttr = std::make_tuple(kMemberId.getData());
const auto kOtherMemberIdAttr = std::make_tuple(kOtherMemberId.getData());
const Date_t kHeartbeatTime = Date_t::fromMillisSinceEpoch(1000);
const Date_t kWallTime = Date_t::fromMillisSinceEpoch(2000);

const OpTime kOpTime1(Timestamp(1, 1), 1);
const OpTime kOpTime2(Timestamp(2, 1), 1);
const OpTime kOpTime3(Timestamp(3, 1), 1);
const OpTime kOpTime4(Timestamp(4, 1), 1);

/**
 * Fixture for the tests of the reported-lastWritten-going-back-in-time reporting. Builds heartbeat
 * responses stamped with increasing response dates, as a node that reports when it generated its
 * responses would; responses that do not are not reported on once a baseline exists.
 */
class MemberDataOpTimeWentBackInTimeTest : public unittest::Test {
public:
    /**
     * Returns a heartbeat response in which the member reports 'written', 'applied' and 'durable'.
     * Stamps the response with the next response date.
     */
    ReplSetHeartbeatResponse heartbeatResponse(OpTime written, OpTime applied, OpTime durable) {
        ReplSetHeartbeatResponse response;
        response.setState(MemberState::RS_SECONDARY);
        response.setWrittenOpTimeAndWallTime({written, kWallTime});
        response.setAppliedOpTimeAndWallTime({applied, kWallTime});
        response.setDurableOpTimeAndWallTime({durable, kWallTime});
        response.setResponseDate(kWallTime + Milliseconds(++_nextResponseDateOffset));
        return response;
    }

    /**
     * Returns a heartbeat response in which the member reports 'opTime' as its lastWritten,
     * lastApplied and lastDurable OpTime, stamped with the next response date.
     */
    ReplSetHeartbeatResponse heartbeatResponse(OpTime opTime) {
        return heartbeatResponse(opTime, opTime, opTime);
    }

    /**
     * Like the overload above, but the member reports having generated the response at
     * 'responseDate'. Pass Date_t() to simulate a node that does not report when it generates its
     * responses.
     */
    ReplSetHeartbeatResponse heartbeatResponse(OpTime opTime, Date_t responseDate) {
        auto response = heartbeatResponse(opTime);
        response.setResponseDate(responseDate);
        return response;
    }

    /**
     * Returns the MemberData of another member of the replica set.
     */
    MemberData makeMemberData() {
        MemberData memberData;
        memberData.setHostAndPort(kMemberHostAndPort);
        memberData.setMemberId(kMemberId);
        return memberData;
    }

private:
    int64_t _nextResponseDateOffset = 0;
};

/**
 * Reads a counter for 'attr', treating a missing data point as 0. With labeled metrics, attribute
 * combinations that never recorded anything do not appear in the exporter's data at all.
 */
int64_t readCounterOrZero(OtelMetricsCapturer& capturer,
                          MetricName name,
                          const std::tuple<int32_t>& attr) {
    try {
        return capturer.readInt64Counter(name, attr);
    } catch (const DBException& e) {
        if (e.code() != ErrorCodes::KeyNotFound) {
            throw;
        }
        return 0;
    }
}

/**
 * Reads the seconds-behind-max gauge for 'attr', treating a missing data point as 0. With labeled
 * metrics, attribute combinations that never recorded anything do not appear in the exporter's
 * data at all, and a gauge that only ever held zero may not either.
 */
int64_t readSecsBehindMaxGaugeOrZero(OtelMetricsCapturer& capturer,
                                     const std::tuple<int32_t>& attr) {
    try {
        return capturer.readInt64Gauge(MetricNames::kReplApproxSecondsMemberOpTimeBehindMax, attr);
    } catch (const DBException& e) {
        if (e.code() != ErrorCodes::KeyNotFound) {
            throw;
        }
        return 0;
    }
}

/**
 * Asserts that the went back in time counter for 'attr' has been incremented 'expected' times
 * since 'capturer' was created.
 */
void expectBackInTimeCountForAttr(OtelMetricsCapturer& capturer,
                                  const std::tuple<int32_t>& attr,
                                  int64_t expected) {
    EXPECT_EQ(readCounterOrZero(capturer, MetricNames::kReplMemberOpTimeWentBackInTime, attr),
              expected);
}

/**
 * Asserts that the went back in time counter has been incremented 'expected' times since 'capturer'
 * was created.
 */
void expectBackInTimeCount(OtelMetricsCapturer& capturer, int64_t expected) {
    expectBackInTimeCountForAttr(capturer, kMemberIdAttr, expected);
}

/**
 * Returns the caught-up-to-max counter value for 'attr'.
 */
int64_t readCaughtUpCount(OtelMetricsCapturer& capturer, const std::tuple<int32_t>& attr) {
    return readCounterOrZero(capturer, MetricNames::kReplMemberOpTimeCaughtUpToMax, attr);
}

void expectDidNotGoBackInTime(unittest::LogCaptureGuard& logs, OtelMetricsCapturer& capturer) {
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeWentBackInTimeLogId)), 0);
    expectBackInTimeCount(capturer, 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

TEST_F(MemberDataOpTimeWentBackInTimeTest, FirstReportedOpTimeIsNotReported) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));

    logs.stop();
    expectDidNotGoBackInTime(logs, capturer);
}

TEST_F(MemberDataOpTimeWentBackInTimeTest, AdvancedOpTimeIsNotReported) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));

    logs.stop();
    expectDidNotGoBackInTime(logs, capturer);
}

// A member that is neither advancing nor going back in time reports the same OpTime in every
// heartbeat response, which must not be reported.
TEST_F(MemberDataOpTimeWentBackInTimeTest, UnchangedOpTimeIsNotReported) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));

    logs.stop();
    expectDidNotGoBackInTime(logs, capturer);
}

TEST_F(MemberDataOpTimeWentBackInTimeTest, ReportsOpTimeThatWentBackInTime) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));

    logs.stop();
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeWentBackInTimeLogId)), 1);
    EXPECT_EQ(
        logs.countBSONContainingSubset(BSON(
            "id" << kOpTimeWentBackInTimeLogId << "attr"
                 << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                  << kMemberId.toString() << "previousOpTime" << kOpTime2.toBSON()
                                  << "newOpTime" << kOpTime1.toBSON() << "approxLagSeconds"
                                  << (kOpTime2.getSecs() - kOpTime1.getSecs())))),
        1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime2.getSecs() - kOpTime1.getSecs()));
    // It never caught up during the course of this test.
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// Once a member has gone back in time it keeps reporting the lower OpTime until it catches up,
// which is only reported once. Only a further step backwards is a new event.
TEST_F(MemberDataOpTimeWentBackInTimeTest, OnlyReportsOpTimeThatWentFurtherBackInTime) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    unittest::LogCaptureGuard logs;
    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));

    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime2.toBSON()))),
              1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime2.getSecs()));

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));

    expectBackInTimeCount(capturer, 2);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime2.toBSON() << "newOpTime" << kOpTime1.toBSON()))),
              1);
    const auto lag2 = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag2, (kOpTime3.getSecs() - kOpTime1.getSecs()));
    // It never caught up during the course of this test.
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// A member that misses heartbeats, for example because it restarted or was re-synced, is marked
// down and reports a lower OpTime when it comes back. The OpTime it reported before it went down
// must still be used as the baseline, so that the data loss scenarios this metric exists for are
// caught.
TEST_F(MemberDataOpTimeWentBackInTimeTest, ReportsOpTimeWentBackInTimeAfterMemberWentDown) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    unittest::LogCaptureGuard logs;
    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setDownValues(kHeartbeatTime, "connection refused");
    // Should not have been recorded as gone back in time until we see a real opTime. Going down
    // also clears the seconds-behind-max gauge: the member is not reporting being behind.
    expectDidNotGoBackInTime(logs, capturer);
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));

    expectBackInTimeCount(capturer, 1);
    // Log shows that the time went back in time from opTime3 -> opTime2 even though it went down in
    // between.
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime2.toBSON()))),
              1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime2.getSecs()));
    // It never caught up during the course of this test.
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// A member initial syncing reports a null OpTime, which says nothing about its progress and so must
// neither be reported itself nor replace the OpTime it reported before.
TEST_F(MemberDataOpTimeWentBackInTimeTest, UnreportedOpTimeIsNotReportedAndKeepsTheBaseline) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(OpTime(), OpTime(), OpTime()));

    // Should not have been recorded as gone back in time until we see a real opTime. A null
    // OpTime also counts as not being behind anything.
    expectDidNotGoBackInTime(logs, capturer);

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));

    logs.stop();
    // Log shows that the time went back in time from opTime3 -> opTime2 even though it reported
    // null opTimes in between between.
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime2.toBSON()))),
              1);

    expectBackInTimeCount(capturer, 1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime2.getSecs()));
    // It never caught up during the course of this test.
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// Combination of above two tests (simulate node going down and then initial syncing).
TEST_F(MemberDataOpTimeWentBackInTimeTest,
       DownThenUnreportedOpTimeIsNotReportedAndKeepsTheBaseline) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setDownValues(kHeartbeatTime, "connection refused");
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(OpTime(), OpTime(), OpTime()));
    // Should not have been recorded as gone back in time until we see a real opTime.
    expectDidNotGoBackInTime(logs, capturer);

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    logs.stop();
    // Log shows that the time went back in time from opTime3 -> opTime2 even though it reported
    // null opTimes in between between.
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime2.toBSON()))),
              1);

    expectBackInTimeCount(capturer, 1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime2.getSecs()));
    // It never caught up during the course of this test.
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

TEST_F(MemberDataOpTimeWentBackInTimeTest, InterleavingOfMultipleDownAndNullOptimes) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setDownValues(kHeartbeatTime, "connection refused");
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(OpTime(), OpTime(), OpTime()));
    // Should not have been recorded as gone back in time until we see a real opTime.
    expectDidNotGoBackInTime(logs, capturer);
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));

    // Log shows that the time went back in time from opTime3 -> opTime1 even though it reported
    // null opTimes in between between.
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime1.toBSON()))),
              1);

    expectBackInTimeCount(capturer, 1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    memberData.setDownValues(kHeartbeatTime, "connection refused");
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(OpTime(), OpTime(), OpTime()));
    memberData.setDownValues(kHeartbeatTime, "connection refused");
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    expectBackInTimeCount(capturer, 1);
    const auto lag2 = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag2, (kOpTime3.getSecs() - kOpTime2.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    memberData.setDownValues(kHeartbeatTime, "connection refused");
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(OpTime(), OpTime(), OpTime()));
    memberData.setDownValues(kHeartbeatTime, "connection refused");
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    logs.stop();
    expectBackInTimeCount(capturer, 1);
    const auto lag3 = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag3, 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
}

// A secondhand view of the member's opTime, like the one replSetUpdatePosition delivers from
// another node's (possibly stale) view of it, updates _lastWrittenOpTime but must neither fire the
// regression detection nor disturb the baselines, which only track what the member reported about
// itself in heartbeat responses.
TEST_F(MemberDataOpTimeWentBackInTimeTest, SecondhandOpTimeIsNotReportedAndKeepsTheBaseline) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));

    // A stale secondhand view of this member's lastWritten opTime arrives via
    // replSetUpdatePosition.
    memberData.setLastWrittenOpTimeAndWallTime({kOpTime1, kWallTime}, kHeartbeatTime);

    expectDidNotGoBackInTime(logs, capturer);

    // The next heartbeat from the member itself is still evaluated against what it last
    // reported about itself: reporting kOpTime2 is a regression against its baseline kOpTime3,
    // even though it is higher than the secondhand kOpTime1 the baseline would have been
    // polluted with.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));

    logs.stop();
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime2.toBSON()))),
              1);
    expectBackInTimeCount(capturer, 1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime2.getSecs()));
    // It never caught up during the course of this test.
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// A member that went back in time and then reports a null OpTime, for example while it initial
// syncs, counts as not being behind: the gauge zeroes, but the baselines stay, so the next real
// report is still evaluated against the member's own reported history.
TEST_F(MemberDataOpTimeWentBackInTimeTest, UnreportedOpTimeAfterGoingBackInTimeResetsTheGauge) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    EXPECT_GT(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(OpTime(), OpTime(), OpTime()));
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    // The null report is not an event of its own: the regression was already counted, and the
    // member has not caught up.
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // The member has now regressed twice in this test (3->2 and 2->1), and is behind its highest
    // reported OpTime again.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));
    expectBackInTimeCount(capturer, 2);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// A null-OpTime response generated before the most recently processed one is delivered out of
// order and must not clear the seconds-behind-max gauge the newer report just set. This mirrors a
// restarting node: it sends null-OpTime responses from before it has loaded its oplog alongside
// responses reporting the stale tip, and slow delivery can interleave them.
TEST_F(MemberDataOpTimeWentBackInTimeTest, OutOfOrderNullOpTimeResponseDoesNotResetTheGauge) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3, kWallTime));
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime1, kWallTime + Milliseconds(2)));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime1.getSecs()));

    // The stale null-OpTime response (generated between the two above) is discarded.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(OpTime(), kWallTime + Milliseconds(1)));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime1.getSecs()));

    // A fresh null-OpTime response is kept: it zeroes the gauge and counts for the out-of-order
    // check, so the older report below is discarded without counting as another regression.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(OpTime(), kWallTime + Milliseconds(3)));
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime2, kWallTime + Milliseconds(2)));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// A member that has only ever reported a null OpTime has no baseline, so its first non-null
// report arriving out of order should set the max baseline and the last one.
TEST_F(MemberDataOpTimeWentBackInTimeTest, OutOfOrderFirstNonNullOpTimeDoesNotDesyncTheBaselines) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    // An initial-syncing member reports a null OpTime in its newest response.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(OpTime(), kWallTime + Milliseconds(3)));

    // Its first non-null report was generated before that and is delivered out of order.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime2, kWallTime + Milliseconds(1)));

    // The next in-order response must not trip the max/last baseline invariant.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime1, kWallTime + Milliseconds(4)));

    logs.stop();
    // The out-of-order kOpTime2 report becomes the baseline, so the in-order kOpTime1 report is
    // the regression it is in the member's own generation order (kOpTime2 -> null -> kOpTime1).
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime2.toBSON() << "newOpTime" << kOpTime1.toBSON()))),
              1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime2.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// Going down zeroes the gauge but not the baselines: a member that went down and comes back
// reporting lower OpTimes is still detected as having gone back in time, and is still measured
// against the highest OpTime it reported before going down.
TEST_F(MemberDataOpTimeWentBackInTimeTest, GoingDownKeepsTheBaselines) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    memberData.setDownValues(kHeartbeatTime, "connection refused");
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);

    // The member has now regressed twice in this test (3->2 and 2->1).
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));
    expectBackInTimeCount(capturer, 2);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// Test that out of order heartbeats are not counted as going back.
TEST_F(MemberDataOpTimeWentBackInTimeTest, OutOfOrderResponseIsIgnored) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1, kWallTime));
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime2, kWallTime + Milliseconds(1)));

    // A response generated before the kOpTime2 report arrives late.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1, kWallTime));

    expectBackInTimeCount(capturer, 0);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeWentBackInTimeLogId)), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // The late response did not become the baseline: the member is still evaluated against the
    // kOpTime2 report, so this is a further regression against its own reported history.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime1, kWallTime + Milliseconds(2)));

    logs.stop();
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(
        logs.countBSONContainingSubset(BSON(
            "id" << kOpTimeWentBackInTimeLogId << "attr"
                 << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                  << kMemberId.toString() << "previousOpTime" << kOpTime2.toBSON()
                                  << "newOpTime" << kOpTime1.toBSON() << "approxLagSeconds"
                                  << (kOpTime2.getSecs() - kOpTime1.getSecs())))),
        1);
}

// Two responses can be generated within the same millisecond, so test that a same-dated response
// reporting an OpTime that went back in time is discarded, since it is ambiguous whether it was
// read before or after the already seen.
TEST_F(MemberDataOpTimeWentBackInTimeTest, EqualResponseDateIsIgnored) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2, kWallTime));

    // Generated (by the responder's clock) in the same millisecond as the processed kOpTime2
    // response, but reporting the lower OpTime: unordered, so discarded.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1, kWallTime));

    expectBackInTimeCount(capturer, 0);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeWentBackInTimeLogId)), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // The member re-reports the same OpTime on the next round: now it is newer than the last
    // processed response and counts as the regression it is.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime1, kWallTime + Milliseconds(1)));

    logs.stop();
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime2.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// After a member goes back in time, an out-of-order response reporting an OpTime at least as high
// as the highest seen (generated before the regression, delivered after it) must not count as
// catching up. Only a response generated after the regression can.
TEST_F(MemberDataOpTimeWentBackInTimeTest, OutOfOrderResponseDoesNotCountAsCatchingUp) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3, kWallTime));
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime2, kWallTime + Milliseconds(1)));
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime2.getSecs()));

    // An out-of-order response generated before the regression, reporting the highest OpTime ever
    // seen from the member.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3, kWallTime));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime2.getSecs()));

    // A response generated after the regression reporting an OpTime at least as high as the max
    // counts the catch-up once.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime3, kWallTime + Milliseconds(2)));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
}

// An out-of-order response reporting an OpTime higher than the highest ever reported can only
// exist if the member went back in time and the response reporting the recovery outraced the
// responses reporting the regressed state. It is still discarded as out of order (it says nothing
// about the member's current state), but it raises the highest reported OpTime, so the gauge goes
// on reporting how far behind that member is.
TEST_F(MemberDataOpTimeWentBackInTimeTest, OutOfOrderResponseStillRaisesTheMax) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3, kWallTime));
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime2, kWallTime + Milliseconds(1)));
    expectBackInTimeCount(capturer, 1);

    // An out-of-order response generated before the regression, reporting a higher OpTime than
    // any response processed so far.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime4, kWallTime));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // The member is now measured against the kOpTime4 report, even though it was never processed
    // in order.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime2, kWallTime + Milliseconds(2)));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime4.getSecs() - kOpTime2.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // Catching back up to the raised max counts, without a matching went-back-in-time event: the
    // regression itself was masked by the reordering and was never observed in order.
    memberData.setUpValues(kHeartbeatTime,
                           heartbeatResponse(kOpTime4, kWallTime + Milliseconds(3)));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
}

// A member restored from a backup, or restarted with older data, reports the oplog entry at its
// tip, which was written long ago by the node that originally wrote it and so carries an old entry
// wall time. It is detected anyway: the member generated the response itself just now, so the
// response date is fresh and the out-of-order discard does not apply.
TEST_F(MemberDataOpTimeWentBackInTimeTest, RestoredMemberReportingOldEntryWallTimeIsDetected) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3, kWallTime));

    // The member comes back from a stale copy of its data: the reported oplog entry was written,
    // by the node that originally wrote it, one second before the entries of the kOpTime3 report,
    // but the member generated the response itself just now.
    auto restoredResponse = heartbeatResponse(kOpTime1);
    restoredResponse.setWrittenOpTimeAndWallTime({kOpTime1, kWallTime - Seconds(1)});
    restoredResponse.setResponseDate(kWallTime + Seconds(100));
    memberData.setUpValues(kHeartbeatTime, std::move(restoredResponse));

    logs.stop();
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime1.toBSON()))),
              1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

// Members that do not report when they generated the response (nodes from before the responseDate
// field was added) cannot be checked for out-of-order delivery, so once a member has reported
// before, its undated responses are discarded: no regression is reported on them, no metric is
// emitted, and the baselines are left alone. The first response of a member is the exception: with
// no baseline to compare against there is nothing to report anyway, but it must still establish
// the baselines.
TEST_F(MemberDataOpTimeWentBackInTimeTest, ResponseWithoutResponseDateIsDiscarded) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    // An undated first response is processed (silently) and sets the baselines.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3, Date_t()));
    expectBackInTimeCount(capturer, 0);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeWentBackInTimeLogId)), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // An undated regression is not reported: it could be an out-of-order delivery, and there is no
    // way to tell.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1, Date_t()));
    expectBackInTimeCount(capturer, 0);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeWentBackInTimeLogId)), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // An undated report at least as high as the baseline is not counted as catching up either: no
    // event can be attributed to a response that cannot be ordered.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3, Date_t()));
    expectBackInTimeCount(capturer, 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);

    // The baselines were left alone: the first dated report is still evaluated against the
    // undated baseline, so it is the regression it is in the member's own reported history.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2, kWallTime));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime2.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
}

TEST_F(MemberDataOpTimeWentBackInTimeTest, GoingFartherBackReportsCatchingUpToMax) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    // Advancing normally is not catching up.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime2.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime2.toBSON()))),
              1);

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));
    expectBackInTimeCount(capturer, 2);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeWentBackInTimeLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "previousOpTime"
                                        << kOpTime3.toBSON() << "newOpTime" << kOpTime1.toBSON()))),
              1);

    // Advancing part of the way back is not a catch-up: the member is still behind the max.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    expectBackInTimeCount(capturer, 2);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime2.getSecs()));

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeCaughtUpToMaxLogId)), 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeCaughtUpToMaxLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "newOpTime" << kOpTime3.toBSON()
                                        << "maxEverSeenOpTime" << kOpTime3.toBSON()))),
              1);
}

// A member that reports an OpTime at least as high as the highest one it has ever reported, after
// reporting lower ones, has caught up, which is counted once per catch-up. Advancing without ever
// having been behind, advancing while still behind the max, and reporting the OpTime it already
// caught up to again, are not catch-ups.
TEST_F(MemberDataOpTimeWentBackInTimeTest, ReportsCatchingUpToMax) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    // Advancing normally is not catching up.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime1.getSecs()));
    // Advancing part of the way back is not a catch-up: the member is still behind the max.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr),
              (kOpTime3.getSecs() - kOpTime2.getSecs()));

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeCaughtUpToMaxLogId)), 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                  "id" << kOpTimeCaughtUpToMaxLogId << "attr"
                       << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                        << kMemberId.toString() << "newOpTime" << kOpTime3.toBSON()
                                        << "maxEverSeenOpTime" << kOpTime3.toBSON()))),
              1);

    // Reporting the OpTime it already caught up to again is not another catch-up.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    logs.stop();
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeCaughtUpToMaxLogId)), 1);
}

// The OpTimes are compared in full, including the term, so a report from a lower term counts as
// going back in time even when it carries a higher Timestamp (which the term-tracking invariants
// are supposed to prevent but this check must not depend on). The seconds-behind-max gauge is
// clamped at zero for such a report.
TEST_F(MemberDataOpTimeWentBackInTimeTest, LowerTermHigherTimestampIsReportedWithZeroLag) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    const OpTime higherTermLowerTs(Timestamp(5, 1), 2);
    const OpTime lowerTermHigherTs(Timestamp(10, 1), 1);

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(higherTermLowerTs));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(lowerTermHigherTs));

    expectBackInTimeCount(capturer, 1);
    EXPECT_EQ(
        logs.countBSONContainingSubset(
            BSON("id" << kOpTimeWentBackInTimeLogId << "attr"
                      << BSON("member" << kMemberHostAndPort.toString() << "memberId"
                                       << kMemberId.toString() << "previousOpTime"
                                       << higherTermLowerTs.toBSON() << "newOpTime"
                                       << lowerTermHigherTs.toBSON() << "approxLagSeconds" << -5))),
        1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);

    // opTime with higher term than the originally seen one should count as catching up.
    const OpTime higherTermOpTime(Timestamp(7, 1), 3);
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(higherTermOpTime));
    logs.stop();
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kOpTimeCaughtUpToMaxLogId)), 1);
}

// The OpTimes are compared in full, including the term, so a report from a higher term does not
// count as going back in time even if it carries a lower Timestamp (which the term-tracking
// invariants are supposed to prevent but this check does not depend on).
TEST_F(MemberDataOpTimeWentBackInTimeTest, HigherTermLowerTimestampIsNotGoingBackInTime) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    const OpTime higherTermLowerTs(Timestamp(5, 1), 2);
    const OpTime lowerTermHigherTs(Timestamp(10, 1), 1);

    auto memberData = makeMemberData();
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(lowerTermHigherTs));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(higherTermLowerTs));

    logs.stop();
    expectDidNotGoBackInTime(logs, capturer);
}

// The metrics are labeled by memberId, so simultaneous incidents on several members are counted
// separately for each of them, including their lags and catch-ups.
TEST_F(MemberDataOpTimeWentBackInTimeTest, TracksMembersIndependently) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    auto memberData = makeMemberData();
    MemberData otherMemberData;
    otherMemberData.setHostAndPort(HostAndPort("node2", 12346));
    otherMemberData.setMemberId(kOtherMemberId);

    // Both members go back in time in the same round of heartbeats, by different amounts.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    otherMemberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    otherMemberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));

    expectBackInTimeCountForAttr(capturer, kMemberIdAttr, 1);
    expectBackInTimeCountForAttr(capturer, kOtherMemberIdAttr, 1);
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime2.getSecs()));
    const auto otherLag = readSecsBehindMaxGaugeOrZero(capturer, kOtherMemberIdAttr);
    EXPECT_EQ(otherLag, (kOpTime3.getSecs() - kOpTime1.getSecs()));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kOtherMemberIdAttr), 0);

    // They catch up independently.
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kMemberIdAttr), 0);
    EXPECT_EQ(readCaughtUpCount(capturer, kOtherMemberIdAttr), 0);
    otherMemberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    EXPECT_EQ(readCaughtUpCount(capturer, kMemberIdAttr), 1);
    EXPECT_EQ(readCaughtUpCount(capturer, kOtherMemberIdAttr), 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, kOtherMemberIdAttr), 0);
}

// Member ids only have to be non-negative, so a config can legally use ids at or above
// kMaxMembers. Such a member going back in time must neither crash heartbeat processing (the
// metrics massert on undeclared attribute values) nor lose the event: its metrics are aggregated
// into a single extra declared attribute value, shared by all out-of-range ids (the gauge shows
// the value of whichever such member reported most recently).
TEST_F(MemberDataOpTimeWentBackInTimeTest, OutOfRangeMemberIdsAreAggregatedIntoOneBucket) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    unittest::LogCaptureGuard logs;

    const MemberId bigId(60);
    const MemberId otherBigId(50);
    const auto outOfRangeAttr = std::make_tuple(ReplSetConfig::kMaxMembers);

    MemberData memberData;
    memberData.setHostAndPort(HostAndPort("node3", 12347));
    memberData.setMemberId(bigId);
    MemberData otherMemberData;
    otherMemberData.setHostAndPort(HostAndPort("node4", 12348));
    otherMemberData.setMemberId(otherBigId);

    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    memberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime2));
    expectBackInTimeCountForAttr(capturer, outOfRangeAttr, 1);
    EXPECT_EQ(readSecsBehindMaxGaugeOrZero(capturer, outOfRangeAttr),
              (kOpTime3.getSecs() - kOpTime2.getSecs()));
    otherMemberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime3));
    otherMemberData.setUpValues(kHeartbeatTime, heartbeatResponse(kOpTime1));

    expectBackInTimeCountForAttr(capturer, outOfRangeAttr, 2);
    // The gauge is a per-member value, so two out-of-range members sharing the sentinel bucket
    // overwrite each other; the last one to report wins.
    const auto lag = readSecsBehindMaxGaugeOrZero(capturer, outOfRangeAttr);
    EXPECT_EQ(lag, (kOpTime3.getSecs() - kOpTime1.getSecs()));

    // The logs still report the member's real id.
    EXPECT_GT(logs.countBSONContainingSubset(BSON("id" << kOpTimeWentBackInTimeLogId << "attr"
                                                       << BSON("memberId" << bigId.toString()))),
              0);
}

}  // namespace
}  // namespace repl
}  // namespace mongo
