// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/util/histogram.h"
#include "mongo/util/modules.h"

#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace [[MONGO_MOD_PUBLIC]] mongo {

/**
 * Records samples, exposing the aggregate statistics in Server Status as a
 * Histogram.
 *
 * The histogram is represented as a BSON array of bucket BSON
 * objects.
 *
 * Like all ServerStatusMetric counters, instances of this class should
 * be static duration objects at namespace scope.
 *
 * `T` must be integral (bounds are published as `NumberLong`) or a floating type such as `double`
 * (bounds are published as `NumberDouble`).
 */
template <typename T>
class BasicHistogramServerStatusMetric {
public:
    explicit BasicHistogramServerStatusMetric(std::vector<T> bounds) : _hist{std::move(bounds)} {}

    void increment(T value) {
        _hist.increment(value);
    }

    /**
     * Returns an exponential sequence of `sz` elements. Starts at `base`
     * and increase by a ratio of `rate` between successive elements.
     * This is used to make a `bounds` argument for the constructor.
     */
    template <typename U>
    static std::vector<U> computeBounds(size_t sz, U base, int rate) {
        std::vector<U> v;
        v.reserve(sz);
        for (; sz--; base *= rate)
            v.push_back(base);
        return v;
    }

    const Histogram<T>& hist() const {
        return _hist;
    }

private:
    Histogram<T> _hist;
};

using HistogramServerStatusMetric = BasicHistogramServerStatusMetric<uint64_t>;

/**
 * Publishes any histogram-shaped metric in serverStatus as [{lowerBound, count}, ...]. Integral
 * bounds keep the cast to `long long` because BSON has no uint64_t representation; floating bounds
 * are appended as-is.
 */
template <typename T>
struct ServerStatusMetricPolicySelection<BasicHistogramServerStatusMetric<T>> {
    class Policy {
    public:
        explicit Policy(std::vector<T> bounds) : _v{std::move(bounds)} {}

        auto& value() {
            return _v;
        }

        void appendTo(BSONObjBuilder& bob, std::string_view leafName) const {
            BSONArrayBuilder arr{bob.subarrayStart(leafName)};
            for (auto&& [count, lower, upper] : _v.hist()) {
                BSONObjBuilder sub{arr.subobjStart()};
                if constexpr (std::is_integral_v<T>) {
                    sub.append("lowerBound", static_cast<long long>(lower ? *lower : 0));
                } else {
                    sub.append("lowerBound", lower ? *lower : T{0});
                }
                sub.append("count", count);
            }
        }

    private:
        BasicHistogramServerStatusMetric<T> _v;
    };
    using type = Policy;
};

}  // namespace mongo
