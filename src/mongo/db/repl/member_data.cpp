// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/repl/member_data.h"

#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"
#include "mongo/util/assert_util.h"

#include <algorithm>
#include <numeric>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication


namespace mongo {
namespace repl {

namespace {

using otel::metrics::AttributeDefinition;
using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;
using otel::metrics::ReportingPolicy;
using otel::metrics::ServerStatusOptions;

// Member ids are only required to be non-negative, so a config can legally give members ids at or
// above ReplSetConfig::kMaxMembers. The metrics require every possible attribute value to be
// declared up front (they reject undeclared values with an assertion), so ids 0 to kMaxMembers-1
// each get their own declared attribute value, and all larger ids share one extra value: metrics
// recorded by such members are attributed to the shared bucket rather than to a specific member,
// but an undeclared value can never reach them. A config can have at most kMaxMembers members, so
// the shared bucket only matters if more than one of its members were given such unusual ids.
const std::vector<int32_t>& memberIdAttributeValues() {
    static const std::vector<int32_t> values = [] {
        std::vector<int32_t> ids(ReplSetConfig::kMaxMembers + 1);
        std::iota(ids.begin(), ids.end(), 0);
        return ids;
    }();
    return values;
}

int32_t memberIdAttributeValue(MemberId memberId) {
    return std::min(memberId.getData(), static_cast<int>(ReplSetConfig::kMaxMembers));
}

auto& opTimeWentBackInTimeCounter = MetricsService::instance().createInt64Counter<int32_t>(
    MetricNames::kReplMemberOpTimeWentBackInTime,
    "Number of times a member reported a lastWritten OpTime lower than the one it reported in its "
    "previous heartbeat response.",
    MetricUnit::kEvents,
    AttributeDefinition<int32_t>{.name = "memberId", .values = memberIdAttributeValues()},
    {.serverStatusOptions = ServerStatusOptions{.dottedPath = "repl.memberOpTimeWentBackInTime"}});

auto& approxSecondsMemberOpTimeBehindMaxGauge =
    MetricsService::instance().createInt64Gauge<int32_t>(
        MetricNames::kReplApproxSecondsMemberOpTimeBehindMax,
        "Oplog seconds by which a member's heartbeat-reported lastWritten OpTime is behind the "
        "highest one it has ever reported. Set in every heartbeat response: zero when the member "
        "is not behind, including when it is not reporting replication progress or is down",
        MetricUnit::kSeconds,
        AttributeDefinition<int32_t>{.name = "memberId", .values = memberIdAttributeValues()},
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.approxSecondsMemberOpTimeBehindMax"},
         // A labeled metric's zero values are not reported by default, but this gauge dropping
         // back to zero is the member catching up, so it must be reported once it has ever been
         // non-zero.
         .reportingPolicy = ReportingPolicy::kIfEverNonZero});

auto& opTimeCaughtUpToMaxCounter = MetricsService::instance().createInt64Counter<int32_t>(
    MetricNames::kReplMemberOpTimeCaughtUpToMax,
    "Number of times a member that reported a lastWritten OpTime behind the highest one it has "
    "ever reported reported one at least as high again.",
    MetricUnit::kEvents,
    AttributeDefinition<int32_t>{.name = "memberId", .values = memberIdAttributeValues()},
    {.serverStatusOptions = ServerStatusOptions{.dottedPath = "repl.memberOpTimeCaughtUpToMax"}});

/**
 * Returns the number of seconds by which 'opTime' is behind 'maxOpTime' in timestamp terms,
 * clamped at zero: the comparison is over full OpTimes, so an OpTime from an older term can carry
 * a newer timestamp, which is not a meaningful amount of "behind".
 */
long long approxSecondsBehind(OpTime opTime, OpTime maxOpTime) {
    return std::max<long long>(0,
                               static_cast<long long>(maxOpTime.getTimestamp().getSecs()) -
                                   static_cast<long long>(opTime.getTimestamp().getSecs()));
}

}  // namespace

void MemberData::clearTransientMetrics() {
    approxSecondsMemberOpTimeBehindMaxGauge.set(0,
                                                std::make_tuple(memberIdAttributeValue(_memberId)));
}

void MemberData::checkOpTimeWentBackInTime(OpTime newOpTime, Date_t responseDate) {
    // Discard a response that is not newer than the most recent one we have seen, unless we have
    // no baseline yet: there is nothing an out-of-order report could be a duplicate of, and
    // skipping it would raise the max baseline without setting the last one, breaking the
    // invariant below.
    if (!_lastHeartbeatReportedWrittenOpTime.isNull() &&
        (responseDate == Date_t() || responseDate <= _maxHeartbeatResponseDate)) {
        // Still update the max opTime we have seen from this node, even if it is old, so we know
        // when it catches up.
        _maxHeartbeatReportedWrittenOpTime =
            std::max(_maxHeartbeatReportedWrittenOpTime, newOpTime);
        return;
    }
    // If we got here, this is the newest response, or this is the first report.
    _maxHeartbeatResponseDate = std::max(_maxHeartbeatResponseDate, responseDate);
    if (newOpTime.isNull()) {
        // The member is not reporting replication progress, so it is not behind anything we have
        // seen from it.
        clearTransientMetrics();
        return;
    }
    if (!_lastHeartbeatReportedWrittenOpTime.isNull() &&
        newOpTime < _lastHeartbeatReportedWrittenOpTime) {
        LOGV2_WARNING(13529500,
                      "Member's reported lastWritten opTime went back in time",
                      "member"_attr = _hostAndPort.toString(),
                      "memberId"_attr = _memberId,
                      "previousOpTime"_attr = _lastHeartbeatReportedWrittenOpTime,
                      "newOpTime"_attr = newOpTime,
                      "maxEverSeenOpTime"_attr = _maxHeartbeatReportedWrittenOpTime,
                      "approxLagSeconds"_attr =
                          static_cast<long long>(
                              _maxHeartbeatReportedWrittenOpTime.getTimestamp().getSecs()) -
                          static_cast<long long>(newOpTime.getTimestamp().getSecs()));
        opTimeWentBackInTimeCounter.add(1, std::make_tuple(memberIdAttributeValue(_memberId)));
    }
    // _maxHeartbeatReportedWrittenOpTime is only ever set from null together with
    // _lastHeartbeatReportedWrittenOpTime (and neither is cleared when the member goes down or
    // stops reporting an OpTime), so one being set means the other is.
    invariant(_maxHeartbeatReportedWrittenOpTime.isNull() ||
              !_lastHeartbeatReportedWrittenOpTime.isNull());
    if (!_maxHeartbeatReportedWrittenOpTime.isNull()) {
        // A member that went back in time stays behind its highest reported OpTime until it
        // reports one at least as high again.
        if (newOpTime < _maxHeartbeatReportedWrittenOpTime) {
            approxSecondsMemberOpTimeBehindMaxGauge.set(
                approxSecondsBehind(newOpTime, _maxHeartbeatReportedWrittenOpTime),
                std::make_tuple(memberIdAttributeValue(_memberId)));
        } else {
            approxSecondsMemberOpTimeBehindMaxGauge.set(
                0, std::make_tuple(memberIdAttributeValue(_memberId)));
            if (_lastHeartbeatReportedWrittenOpTime < _maxHeartbeatReportedWrittenOpTime) {
                LOGV2_WARNING(13529501,
                              "Member's reported lastWritten opTime caught up to the max we have "
                              "seen from that member",
                              "member"_attr = _hostAndPort.toString(),
                              "memberId"_attr = _memberId,
                              "newOpTime"_attr = newOpTime,
                              "maxEverSeenOpTime"_attr = _maxHeartbeatReportedWrittenOpTime);
                opTimeCaughtUpToMaxCounter.add(1,
                                               std::make_tuple(memberIdAttributeValue(_memberId)));
            }
        }
    }
    _maxHeartbeatReportedWrittenOpTime = std::max(_maxHeartbeatReportedWrittenOpTime, newOpTime);
    _lastHeartbeatReportedWrittenOpTime = newOpTime;
}

MemberData::MemberData() : _health(-1), _authIssue(false), _configIndex(-1), _isSelf(false) {
    _lastResponse.setState(MemberState::RS_UNKNOWN);
    _lastResponse.setElectionTime(Timestamp());
    _lastResponse.setAppliedOpTimeAndWallTime(OpTimeAndWallTime());
    _lastResponse.setWrittenOpTimeAndWallTime(OpTimeAndWallTime());
}

MemberData::HeartbeatChanges MemberData::setUpValues(Date_t now,
                                                     ReplSetHeartbeatResponse&& hbResponse) {
    _health = 1;
    if (_upSince == Date_t()) {
        _upSince = now;
    }
    _authIssue = false;
    _lastHeartbeat = now;
    _lastUpdate = now;
    _lastUpdateStale = false;
    _updatedSinceRestart = true;
    _lastHeartbeatMessage.clear();

    if (!hbResponse.hasState()) {
        hbResponse.setState(MemberState::RS_UNKNOWN);
    }
    if (!hbResponse.hasElectionTime()) {
        hbResponse.setElectionTime(_lastResponse.getElectionTime());
    }
    if (!hbResponse.hasAppliedOpTime()) {
        hbResponse.setAppliedOpTimeAndWallTime(_lastResponse.getAppliedOpTimeAndWallTime());
    }
    if (!hbResponse.hasWrittenOpTime()) {
        hbResponse.setWrittenOpTimeAndWallTime(_lastResponse.getWrittenOpTimeAndWallTime());
    }
    // Log if the state changes
    const bool memberStateChanged = _lastResponse.getState() != hbResponse.getState();
    if (memberStateChanged) {
        LOGV2(21215,
              "Member is in new state",
              "hostAndPort"_attr = _hostAndPort.toString(),
              "priorityPort"_attr = _priorityPort,
              "newState"_attr = hbResponse.getState().toString());
    }

    bool opTimeAdvanced =
        advanceLastAppliedOpTimeAndWallTime(hbResponse.getAppliedOpTimeAndWallTime(), now);
    opTimeAdvanced =
        advanceLastWrittenOpTimeAndWallTime(hbResponse.getWrittenOpTimeAndWallTime(), now) ||
        opTimeAdvanced;
    auto durableOpTimeAndWallTime = hbResponse.hasDurableOpTime()
        ? hbResponse.getDurableOpTimeAndWallTime()
        : OpTimeAndWallTime();
    opTimeAdvanced =
        advanceLastDurableOpTimeAndWallTime(durableOpTimeAndWallTime, now) || opTimeAdvanced;

    // Compare what the member reported against what it reported in
    // the previous heartbeat response, and log and count the event if it went back in time. Also
    // track how far behind its highest reported OpTime it is and when it catches back up. A
    // response from a member that does not report when it generated the response (an old node)
    // carries a null response date and cannot be checked against the ordering.
    checkOpTimeWentBackInTime(hbResponse.getWrittenOpTime(), hbResponse.getResponseDate());

    bool configChanged = (getConfigVersionAndTerm() < hbResponse.getConfigVersionAndTerm());
    if (configChanged) {
        _configTerm = hbResponse.getConfigTerm();
        _configVersion = hbResponse.getConfigVersion();
    }

    if (hbResponse.hasLastStableRecoveryTimestamp()) {
        _lastStableRecoveryTimestamp = hbResponse.getLastStableRecoveryTimestamp();
    }

    _lastResponse = std::move(hbResponse);

    return {opTimeAdvanced, configChanged, memberStateChanged};
}

void MemberData::setDownValues(Date_t now, const std::string& heartbeatMessage) {
    _health = 0;
    _upSince = Date_t();
    _lastHeartbeat = now;
    _authIssue = false;
    _updatedSinceRestart = true;
    _lastHeartbeatMessage = heartbeatMessage;

    if (_lastResponse.getState() != MemberState::RS_DOWN) {
        LOGV2(21216,
              "Member is now in state DOWN",
              "hostAndPort"_attr = _hostAndPort.toString(),
              "heartbeatMessage"_attr = redact(heartbeatMessage));
    }

    _lastResponse = ReplSetHeartbeatResponse();
    _lastResponse.setState(MemberState::RS_DOWN);
    _lastResponse.setElectionTime(Timestamp());
    _lastResponse.setAppliedOpTimeAndWallTime(OpTimeAndWallTime());
    _lastResponse.setWrittenOpTimeAndWallTime(OpTimeAndWallTime());
    _lastResponse.setSyncingTo(HostAndPort());

    // The _lastAppliedOpTime/_lastDurableOpTime fields don't get cleared merely by missing a
    // heartbeat. The went-back-in-time baselines don't either: a member that went back in time is
    // still expected to catch back up to its highest reported OpTime. The member no longer
    // reports being behind anything, though.
    clearTransientMetrics();
}

void MemberData::setAuthIssue(Date_t now) {
    _health = 0;  // set health to 0 so that this doesn't count towards majority.
    _upSince = Date_t();
    _lastHeartbeat = now;
    _authIssue = true;
    _updatedSinceRestart = true;
    _lastHeartbeatMessage.clear();

    if (_lastResponse.getState() != MemberState::RS_UNKNOWN) {
        LOGV2(21217,
              "Member is now in state UNKNOWN due to authentication issue",
              "hostAndPort"_attr = _hostAndPort.toString());
    }

    _lastResponse = ReplSetHeartbeatResponse();
    _lastResponse.setState(MemberState::RS_UNKNOWN);
    _lastResponse.setElectionTime(Timestamp());
    _lastResponse.setAppliedOpTimeAndWallTime(OpTimeAndWallTime());
    _lastResponse.setWrittenOpTimeAndWallTime(OpTimeAndWallTime());
    _lastResponse.setSyncingTo(HostAndPort());

    // Same as setDownValues: the baselines stay, but the member is not reporting being behind
    // anything.
    clearTransientMetrics();
}

void MemberData::setLastWrittenOpTimeAndWallTime(OpTimeAndWallTime opTime, Date_t now) {
    invariant(opTime.opTime.isNull() || opTime.wallTime > Date_t());
    _lastUpdate = now;
    _lastUpdateStale = false;
    _lastWrittenOpTime = opTime.opTime;
    _lastWrittenWallTime = opTime.wallTime;
}

void MemberData::setLastAppliedOpTimeAndWallTime(OpTimeAndWallTime opTime, Date_t now) {
    invariant(opTime.opTime.isNull() || opTime.wallTime > Date_t());
    _lastUpdate = now;
    _lastUpdateStale = false;
    _lastAppliedOpTime = opTime.opTime;
    _lastAppliedWallTime = opTime.wallTime;
}

void MemberData::setLastDurableOpTimeAndWallTime(OpTimeAndWallTime opTime, Date_t now) {
    invariant(opTime.opTime.isNull() || opTime.wallTime > Date_t());
    _lastUpdate = now;
    _lastUpdateStale = false;
    _lastDurableOpTime = opTime.opTime;
    _lastDurableWallTime = opTime.wallTime;
}


bool MemberData::advanceLastWrittenOpTimeAndWallTime(OpTimeAndWallTime opTime, Date_t now) {
    invariant(opTime.opTime.isNull() || opTime.wallTime > Date_t());
    _lastUpdate = now;
    _lastUpdateStale = false;
    if (_lastWrittenOpTime < opTime.opTime) {
        setLastWrittenOpTimeAndWallTime(opTime, now);
        return true;
    }
    return false;
}

bool MemberData::advanceLastAppliedOpTimeAndWallTime(OpTimeAndWallTime opTime, Date_t now) {
    invariant(opTime.opTime.isNull() || opTime.wallTime > Date_t());
    _lastUpdate = now;
    _lastUpdateStale = false;
    if (_lastAppliedOpTime < opTime.opTime) {
        setLastAppliedOpTimeAndWallTime(opTime, now);
        return true;
    }
    return false;
}

bool MemberData::advanceLastDurableOpTimeAndWallTime(OpTimeAndWallTime opTime, Date_t now) {
    invariant(opTime.opTime.isNull() || opTime.wallTime > Date_t());
    _lastUpdate = now;
    _lastUpdateStale = false;
    if (_lastDurableOpTime < opTime.opTime) {
        _lastDurableOpTime = opTime.opTime;
        _lastDurableWallTime = opTime.wallTime;
        return true;
    }
    return false;
}

}  // namespace repl
}  // namespace mongo
