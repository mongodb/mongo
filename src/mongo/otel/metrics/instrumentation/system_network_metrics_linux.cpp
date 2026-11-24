// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/topology/cluster_role.h"
#include "mongo/otel/metrics/instrumentation/system_network_metrics.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace mongo {

namespace {
using namespace std::literals::string_view_literals;

using otel::metrics::Counter;
using otel::metrics::MetricName;
using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;
using otel::metrics::ServerStatusOptions;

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

/** Ties one field of SystemNetworkSnapshot to the counter it feeds. */
struct TcpLossCounter {
    int64_t SystemNetworkSnapshot::* field;
    Counter<int64_t>& counter;
};

const auto kTcpLossCounters = std::to_array<TcpLossCounter>({
    {&SystemNetworkSnapshot::retransmittedSegments,
     makeTcpCounter(MetricNames::kTcpRetransmittedSegments,
                    "TCP segments retransmitted (Tcp:RetransSegs).",
                    "retransmittedSegments"sv)},
    {&SystemNetworkSnapshot::fastRetransmits,
     makeTcpCounter(MetricNames::kTcpFastRetransmits,
                    "TCP fast retransmits (TcpExt:TCPFastRetrans).",
                    "fastRetransmits"sv)},
    {&SystemNetworkSnapshot::retransmitTimeouts,
     makeTcpCounter(MetricNames::kTcpRetransmitTimeouts,
                    "TCP retransmission timer expirations (TcpExt:TCPTimeouts).",
                    "retransmitTimeouts"sv)},
    {&SystemNetworkSnapshot::lostRetransmits,
     makeTcpCounter(MetricNames::kTcpLostRetransmits,
                    "TCP retransmissions that were themselves lost (TcpExt:TCPLostRetransmit).",
                    "lostRetransmits"sv)},
    {&SystemNetworkSnapshot::sackRecoveries,
     makeTcpCounter(MetricNames::kTcpSackRecoveries,
                    "TCP SACK-based loss recovery episodes (TcpExt:TCPSackRecovery).",
                    "sackRecoveries"sv)},
    {&SystemNetworkSnapshot::delayedAckLost,
     makeTcpCounter(MetricNames::kTcpDelayedAckLost,
                    "Duplicate TCP data received because our ACK was lost (TcpExt:DelayedACKLost).",
                    "delayedAckLost"sv)},
    {&SystemNetworkSnapshot::listenOverflows,
     makeTcpCounter(MetricNames::kTcpListenOverflows,
                    "Connections dropped because a listen queue was full (TcpExt:ListenOverflows).",
                    "listenOverflows"sv)},
});

}  // namespace

void SystemNetworkMetrics::update(const SystemNetworkSnapshot& snap) {
    for (const auto& c : kTcpLossCounters) {
        // A decrease means the kernel's counter was reset. Counters must never go down, so it adds
        // nothing, and the new value becomes the baseline.
        const int64_t current = snap.*c.field;
        const int64_t delta =
            std::max<int64_t>(current - std::exchange(_prev.*c.field, current), 0);
        if (delta > 0) {
            c.counter.add(delta);
        }
    }
}

}  // namespace mongo
