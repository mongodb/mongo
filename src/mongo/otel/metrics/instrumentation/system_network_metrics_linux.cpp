// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/service_context.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/otel/metrics/instrumentation/system_network_metrics.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"
#include "mongo/util/duration.h"
#include "mongo/util/periodic_runner.h"
#include "mongo/util/procparser.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kControl

namespace mongo {

namespace {
using namespace std::literals::string_view_literals;

using otel::metrics::Counter;
using otel::metrics::MetricName;
using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;
using otel::metrics::ServerStatusOptions;

constexpr std::string_view kProcNetSnmpPath = "/proc/net/snmp"sv;
constexpr std::string_view kProcNetNetstatPath = "/proc/net/netstat"sv;

// The sections of the two files above that hold the counters in kTcpLossCounters.
const std::vector<std::string_view> kNetstatSections{"Tcp:"sv, "TcpExt:"sv};

struct SystemNetworkOtelMetricsState {
    SystemNetworkMetrics metrics;
    PeriodicJobAnchor job;
};

const auto getSystemNetworkOtelMetricsState =
    ServiceContext::declareDecoration<SystemNetworkOtelMetricsState>();

// The counters are also reported in serverStatus, so they have to be registered during static
// initialization rather than when the metrics are installed.
Counter<int64_t>& makeTcpCounter(MetricName name,
                                 std::string description,
                                 std::string_view serverStatusField) {
    return MetricsService::instance().createInt64Counter(
        name,
        std::move(description) + " Host-wide, read from /proc/net.",
        MetricUnit::kCount,
        {.serverStatusOptions = ServerStatusOptions{
             .dottedPath = std::string{"system.network.tcp."} + std::string{serverStatusField},
             .role = ClusterRole::None}});
}

/** Ties one kernel counter to the OTel counter it feeds. */
struct TcpLossCounter {
    // Key in the output of procparser::parseProcNetstatFile, which is "<section>:<name>".
    std::string_view procKey;
    Counter<int64_t>& counter;
};

const auto kTcpLossCounters = std::to_array<TcpLossCounter>({
    {"Tcp:RetransSegs"sv,
     makeTcpCounter(MetricNames::kTcpRetransmittedSegments,
                    "TCP segments retransmitted (Tcp:RetransSegs).",
                    "retransmittedSegments"sv)},
    {"TcpExt:TCPFastRetrans"sv,
     makeTcpCounter(MetricNames::kTcpFastRetransmits,
                    "TCP fast retransmits (TcpExt:TCPFastRetrans).",
                    "fastRetransmits"sv)},
    {"TcpExt:TCPTimeouts"sv,
     makeTcpCounter(MetricNames::kTcpRetransmitTimeouts,
                    "TCP retransmission timer expirations (TcpExt:TCPTimeouts).",
                    "retransmitTimeouts"sv)},
    {"TcpExt:TCPLostRetransmit"sv,
     makeTcpCounter(MetricNames::kTcpLostRetransmits,
                    "TCP retransmissions that were themselves lost (TcpExt:TCPLostRetransmit).",
                    "lostRetransmits"sv)},
    {"TcpExt:TCPSackRecovery"sv,
     makeTcpCounter(MetricNames::kTcpSackRecoveries,
                    "TCP SACK-based loss recovery episodes (TcpExt:TCPSackRecovery).",
                    "sackRecoveries"sv)},
    {"TcpExt:DelayedACKLost"sv,
     makeTcpCounter(MetricNames::kTcpDelayedAckLost,
                    "Duplicate TCP data received because our ACK was lost (TcpExt:DelayedACKLost).",
                    "delayedAckLost"sv)},
    {"TcpExt:ListenOverflows"sv,
     makeTcpCounter(MetricNames::kTcpListenOverflows,
                    "Connections dropped because a listen queue was full (TcpExt:ListenOverflows).",
                    "listenOverflows"sv)},
});

/** Reads the kernel's current counters from /proc/net and publishes them. */
Status sampleSystemNetworkMetrics(SystemNetworkMetrics& metrics) {
    BSONObjBuilder builder;
    for (std::string_view path : {kProcNetSnmpPath, kProcNetNetstatPath}) {
        if (Status s = procparser::parseProcNetstatFile(kNetstatSections, path, &builder);
            !s.isOK()) {
            return s.withContext(std::string{path});
        }
    }
    return metrics.update(builder.obj());
}

void runSystemNetworkCollectionCycle(SystemNetworkMetrics& metrics) {
    Status s = sampleSystemNetworkMetrics(metrics);
    if (s.isOK()) {
        return;
    }
    static logv2::SeveritySuppressor suppressor(
        Minutes{1}, logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(3));
    if (auto sev = suppressor(); shouldLog(MONGO_LOGV2_DEFAULT_COMPONENT, sev)) {
        LOGV2_DEBUG(
            13500500, sev.toInt(), "Failed to collect /proc/net statistics", "error"_attr = s);
    }
}

}  // namespace

Status SystemNetworkMetrics::update(const BSONObj& netstat) {
    for (const auto& c : kTcpLossCounters) {
        if (!netstat[c.procKey].isNumber()) {
            return Status(ErrorCodes::NoSuchKey,
                          fmt::format("Missing /proc/net counter {}", c.procKey));
        }
    }
    for (const auto& c : kTcpLossCounters) {
        // A decrease means the kernel's counter was reset. Counters must never go down, so it adds
        // nothing, and the new value becomes the baseline. Before the first sample _prev is empty,
        // which reads as zero.
        const int64_t delta =
            netstat[c.procKey].safeNumberLong() - _prev[c.procKey].safeNumberLong();
        if (delta > 0) {
            c.counter.add(delta);
        }
    }
    _prev = netstat.getOwned();
    return Status::OK();
}

void installSystemNetworkOtelMetrics(ServiceContext* svcCtx) {
    auto& state = getSystemNetworkOtelMetricsState(svcCtx);
    state.job = svcCtx->getPeriodicRunner()->makeJob(PeriodicRunner::PeriodicJob{
        "SystemNetworkOtelMetrics",
        [&state](Client*) { runSystemNetworkCollectionCycle(state.metrics); },
        Seconds(1),
        false /*isKillableByStepdown*/});
    state.job.start();
}

}  // namespace mongo
