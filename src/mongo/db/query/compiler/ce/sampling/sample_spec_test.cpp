// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"

#include "mongo/db/query/compiler/ce/persistence/persistent_stats_config_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_settings/query_settings.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

#include <boost/optional/optional.hpp>

namespace mongo::ce {
namespace {

constexpr std::string_view kSampleSizeOverrideKnob = "internalSamplingSizeOverride";
constexpr std::string_view kJoinSampleSizeKnob = "internalJoinPlanSamplingSize";

/**
 * A QueryKnobConfiguration must be built after the knob guards are in place: it snapshots the knob
 * values at construction.
 */
QueryKnobConfiguration makeKnobConfiguration() {
    return QueryKnobConfiguration{query_settings::QuerySettings{}};
}

boost::optional<PersistentStatsConfig> makeConfig(boost::optional<std::int32_t> sampleSize,
                                                  boost::optional<std::int32_t> joinSampleSize) {
    PersistentStatsSamplesConfig samples;
    samples.setSampleSize(sampleSize);
    samples.setJoinSampleSize(joinSampleSize);

    PersistentStatsConfig config;
    config.setSamples(samples);
    return config;
}

TEST(CalculatePersistentSampleSizeTest, NoConfigTakesTheLargerKnob) {
    {
        unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 100);
        unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 250);
        ASSERT_EQ(size_t{250}, calculatePersistentSampleSize(boost::none, makeKnobConfiguration()));
    }
    {
        unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 300);
        unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 250);
        ASSERT_EQ(size_t{300}, calculatePersistentSampleSize(boost::none, makeKnobConfiguration()));
    }
}

TEST(CalculatePersistentSampleSizeTest, ConfiguredSampleSizeReplacesItsKnob) {
    unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 5000);
    unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 10);
    ASSERT_EQ(
        size_t{20},
        calculatePersistentSampleSize(makeConfig(/*sampleSize=*/20, /*joinSampleSize=*/boost::none),
                                      makeKnobConfiguration()));
}

TEST(CalculatePersistentSampleSizeTest, ConfiguredJoinSampleSizeReplacesItsKnob) {
    unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 10);
    unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 5000);
    ASSERT_EQ(
        size_t{20},
        calculatePersistentSampleSize(makeConfig(/*sampleSize=*/boost::none, /*joinSampleSize=*/20),
                                      makeKnobConfiguration()));
}

TEST(CalculatePersistentSampleSizeTest, ConfiguredSampleSizeReplacesTheDerivedDefault) {
    // With the override knob set to 0, the CBR size is derived from the confidence interval and
    // margin of error; a configured size replaces that too.
    constexpr std::int32_t kConfiguredSampleSize = 7;
    constexpr std::int32_t kJoinKnobValue = 2;

    unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 0);
    unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, kJoinKnobValue);
    const auto qkc = makeKnobConfiguration();

    ASSERT_GT(calculateSampleSize(qkc), static_cast<size_t>(kConfiguredSampleSize));
    ASSERT_GT(kConfiguredSampleSize, kJoinKnobValue);

    ASSERT_EQ(
        static_cast<size_t>(kConfiguredSampleSize),
        calculatePersistentSampleSize(
            makeConfig(/*sampleSize=*/kConfiguredSampleSize, /*joinSampleSize=*/boost::none), qkc));
}

TEST(CalculatePersistentSampleSizeTest, UnsetSizeFallsBackToItsKnob) {
    {
        unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 400);
        unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 1);
        ASSERT_EQ(size_t{400},
                  calculatePersistentSampleSize(
                      makeConfig(/*sampleSize=*/boost::none, /*joinSampleSize=*/10),
                      makeKnobConfiguration()));
    }
    {
        unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 1);
        unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 400);
        ASSERT_EQ(size_t{400},
                  calculatePersistentSampleSize(
                      makeConfig(/*sampleSize=*/10, /*joinSampleSize=*/boost::none),
                      makeKnobConfiguration()));
    }
}

TEST(CalculatePersistentSampleSizeTest, BothSizesConfiguredTakesTheLarger) {
    unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 1);
    unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 1);
    ASSERT_EQ(size_t{70},
              calculatePersistentSampleSize(makeConfig(/*sampleSize=*/30, /*joinSampleSize=*/70),
                                            makeKnobConfiguration()));
    ASSERT_EQ(size_t{70},
              calculatePersistentSampleSize(makeConfig(/*sampleSize=*/70, /*joinSampleSize=*/30),
                                            makeKnobConfiguration()));
}

TEST(CalculatePersistentSampleSizeTest, ConfigWithoutSampleSizesFallsBackToKnobs) {
    unittest::ServerParameterGuard sizeGuard(kSampleSizeOverrideKnob, 100);
    unittest::ServerParameterGuard joinGuard(kJoinSampleSizeKnob, 250);

    // A configuration carrying no sample sizes is rejected by create/collMod, but the resolution
    // must not depend on that validation.
    ASSERT_EQ(size_t{250},
              calculatePersistentSampleSize(PersistentStatsConfig{}, makeKnobConfiguration()));
    ASSERT_EQ(size_t{250},
              calculatePersistentSampleSize(
                  makeConfig(/*sampleSize=*/boost::none, /*joinSampleSize=*/boost::none),
                  makeKnobConfiguration()));
}

}  // namespace
}  // namespace mongo::ce
