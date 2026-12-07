// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/otel/metrics/instrumentation/system_network_metrics.h"

namespace mongo {

Status SystemNetworkMetrics::update(const BSONObj&) {
    return Status::OK();
}

void installSystemNetworkOtelMetrics(ServiceContext*) {}

}  // namespace mongo
