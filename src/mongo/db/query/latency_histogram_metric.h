// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/server_status/histogram_server_status_metric.h"
#include "mongo/db/stats/counters.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"

#include <string_view>
#include <vector>

namespace mongo {

/**
 * A latency distribution published as a single serverStatus leaf metric:
 *   {histogram: [{lowerBound, count}, ...], latency, totalCount}
 * 'histogram' gives the distribution and 'latency' the running sum in microseconds. 'totalCount'
 * is computed at serialization time as the sum of the bucket counts just appended, so it is always
 * consistent with them. The serialization is dense (zero-count buckets included) so the field set
 * never varies, which FTDC depends on.
 *
 * Register with CustomMetricBuilder<LatencyHistogramMetric>. Recording is lock-free.
 */
class [[MONGO_MOD_PUBLIC]] LatencyHistogramMetric {
public:
    // Bucket edges: 64us, 128us, ... ~19.1h. Every edge is also an opLatencies bucket edge, so the
    // metrics stay comparable.
    static std::vector<uint64_t> bucketBounds() {
        return HistogramServerStatusMetric::computeBounds<uint64_t>(31, 64, 2);
    }

    LatencyHistogramMetric() : _histogram{bucketBounds()} {}

    auto& value() {
        return *this;
    }

    void record(Microseconds elapsed) {
        _histogram.increment(static_cast<uint64_t>(durationCount<Microseconds>(elapsed)));
        _latency.increment(elapsed);
    }

    void appendTo(BSONObjBuilder& b, std::string_view leafName) const {
        BSONObjBuilder sub{b.subobjStart(leafName)};
        long long totalCount = 0;
        {
            BSONArrayBuilder arr{sub.subarrayStart("histogram")};
            for (auto&& [count, lower, upper] : _histogram.hist()) {
                BSONObjBuilder{arr.subobjStart()}
                    .append("lowerBound", static_cast<long long>(lower ? *lower : 0))
                    .append("count", static_cast<long long>(count));
                totalCount += count;
            }
        }
        sub.append("latency", static_cast<long long>(_latency.get().count()));
        sub.append("totalCount", totalCount);
    }

private:
    HistogramServerStatusMetric _histogram;
    DurationCounter64<Microseconds> _latency;
};

}  // namespace mongo
