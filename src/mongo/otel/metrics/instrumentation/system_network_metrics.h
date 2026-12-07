// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/util/modules.h"

namespace mongo {

class ServiceContext;

/**
 * Publishes host-wide network metrics:
 *   - mongodb.system.network.tcp.*: counters of various network events
 *
 * Every value covers all sockets on the host, not only the ones that belong to this process.
 */
class SystemNetworkMetrics {
public:
    /**
     * Takes the combined output of procparser::parseProcNetstatFile for /proc/net/snmp and
     * /proc/net/netstat, and adds the increase since the previous sample. The first call adds the
     * whole since-boot value, so a counter equals the kernel's value as of the latest sample.
     *
     * Fails without publishing anything if any counter is missing, since publishing it as zero
     * would reset its baseline and double-count on the next good sample.
     */
    Status update(const BSONObj& netstat);

private:
    BSONObj _prev;
};

/**
 * Starts a periodic job (1 Hz) that samples host-wide network statistics from /proc/net and
 * publishes them through SystemNetworkMetrics. No-op on unsupported platforms.
 */
[[MONGO_MOD_PUBLIC]] void installSystemNetworkOtelMetrics(ServiceContext* svcCtx);

}  // namespace mongo
