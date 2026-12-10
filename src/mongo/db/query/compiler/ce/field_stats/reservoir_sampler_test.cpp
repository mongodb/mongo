// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/reservoir_sampler.h"

#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <vector>

namespace mongo::ce {
namespace {

TEST(ReservoirSamplerLTest, StreamShorterThanReservoirKeepsEverything) {
    ReservoirSamplerL<int> sampler(10, 1);
    for (int i = 0; i < 4; ++i) {
        sampler.offer([&] { return i; });
    }
    ASSERT_EQ(sampler.sample(), (std::vector<int>{0, 1, 2, 3}));
    ASSERT_EQ(sampler.seen(), 4u);
}

TEST(ReservoirSamplerLTest, ZeroSizeNeverSamples) {
    ReservoirSamplerL<int> sampler(0, 1);
    size_t made = 0;
    for (int i = 0; i < 100; ++i) {
        sampler.offer([&] { return static_cast<int>(made++); });
    }
    ASSERT_EQ(made, 0u);
    ASSERT_TRUE(sampler.sample().empty());
}

TEST(ReservoirSamplerLTest, SampleHasRequestedSizeAndDistinctItems) {
    ReservoirSamplerL<int> sampler(100, 42);
    for (int i = 0; i < 100000; ++i) {
        sampler.offer([&] { return i; });
    }
    const auto& sample = sampler.sample();
    ASSERT_EQ(sample.size(), 100u);
    ASSERT_EQ(std::set<int>(sample.begin(), sample.end()).size(), 100u);
    ASSERT_EQ(sampler.seen(), 100000u);
}

TEST(ReservoirSamplerLTest, SameSeedIsDeterministic) {
    auto run = [](std::int64_t seed) {
        ReservoirSamplerL<int> sampler(50, seed);
        for (int i = 0; i < 10000; ++i) {
            sampler.offer([&] { return i; });
        }
        return sampler.takeSample();
    };
    ASSERT_EQ(run(7), run(7));
    ASSERT_NE(run(7), run(8));
}

TEST(ReservoirSamplerLTest, MakeItemCalledOnlyForSelectedItems) {
    ReservoirSamplerL<int> sampler(10, 3);
    size_t made = 0;
    for (int i = 0; i < 100000; ++i) {
        sampler.offer([&] {
            ++made;
            return i;
        });
    }
    // Expected selections are k * (1 + ln(n / k)) ~ 102.
    ASSERT_LT(made, 1000u);
}

TEST(ReservoirSamplerLTest, SelectionIsApproximatelyUniform) {
    // Each of 100 items should be in a sample of 10 with probability 0.1.
    constexpr int kN = 100;
    constexpr int kRuns = 20000;
    std::vector<int> hits(kN, 0);
    for (int run = 0; run < kRuns; ++run) {
        ReservoirSamplerL<int> sampler(10, run);
        for (int i = 0; i < kN; ++i) {
            sampler.offer([&] { return i; });
        }
        for (int v : sampler.sample()) {
            ++hits[v];
        }
    }
    for (int count : hits) {
        // Expected 2000, standard deviation ~42; allow ~7 sigma.
        ASSERT_GTE(count, 1700);
        ASSERT_LTE(count, 2300);
    }
}

}  // namespace
}  // namespace mongo::ce
