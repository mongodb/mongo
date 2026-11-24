// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include <cstdint>

namespace mongo {

/**
 * Snapshot of host-wide network statistics sampled from /proc/net/snmp and /proc/net/netstat.
 *
 * Every value covers all sockets on the host, not only the ones that belong to this process.
 */
struct SystemNetworkSnapshot {
    // TCP loss counters, cumulative since boot.
    int64_t retransmittedSegments{0};
    int64_t fastRetransmits{0};
    int64_t retransmitTimeouts{0};
    int64_t lostRetransmits{0};
    int64_t sackRecoveries{0};
    int64_t delayedAckLost{0};
    int64_t listenOverflows{0};
};

/**
 * Publishes host-wide network metrics:
 *   - mongodb.system.network.tcp.*: counters of various network events
 *
 * Each call to update() adds the increase since the previous snapshot. The first call adds the
 * whole since-boot value, so a counter equals the kernel's value as of the latest snapshot.
 */
class SystemNetworkMetrics {
public:
    void update(const SystemNetworkSnapshot& snap);

private:
    SystemNetworkSnapshot _prev;
};

}  // namespace mongo
