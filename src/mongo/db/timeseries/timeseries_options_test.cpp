// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/timeseries_options.h"

#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/time_support.h"

#include <string>
#include <tuple>
#include <vector>

#include <boost/date_time/posix_time/posix_time.hpp>
#include <boost/date_time/posix_time/time_parsers.hpp>
#include <boost/move/utility_core.hpp>


namespace mongo {

auto createTimeseriesOptionsWithGranularity(BucketGranularityEnum granularity) {
    auto options = TimeseriesOptions{};
    options.setGranularity(granularity);
    return options;
}

auto createTimeseriesOptionsWithBucketMaxSpanAndRoundingSeconds(
    const boost::optional<std::int32_t>& bucketMaxSpanSeconds,
    const boost::optional<std::int32_t>& bucketRoundingSeconds) {
    auto options = TimeseriesOptions{};
    options.setBucketMaxSpanSeconds(bucketMaxSpanSeconds);
    options.setBucketRoundingSeconds(bucketRoundingSeconds);
    return options;
}

TEST(TimeseriesOptionsTest, RoundTimestampToGranularity) {
    TimeseriesOptions optionsSeconds =
        createTimeseriesOptionsWithGranularity(BucketGranularityEnum::Seconds);
    TimeseriesOptions optionsMinutes =
        createTimeseriesOptionsWithGranularity(BucketGranularityEnum::Minutes);
    TimeseriesOptions optionsHours =
        createTimeseriesOptionsWithGranularity(BucketGranularityEnum::Hours);
    std::vector<std::tuple<TimeseriesOptions, std::string, std::string>> testCases{
        {optionsSeconds, "2021-01-01T00:00:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsSeconds, "2021-01-01T00:00:00.001Z", "2021-01-01T00:00:00.000Z"},
        {optionsSeconds, "2021-01-01T00:00:15.555Z", "2021-01-01T00:00:00.000Z"},
        {optionsSeconds, "2021-01-01T00:00:30.555Z", "2021-01-01T00:00:00.000Z"},
        {optionsSeconds, "2021-01-01T00:00:45.555Z", "2021-01-01T00:00:00.000Z"},
        {optionsSeconds, "2021-01-01T00:00:59.999Z", "2021-01-01T00:00:00.000Z"},

        {optionsMinutes, "2021-01-01T00:00:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsMinutes, "2021-01-01T00:00:00.001Z", "2021-01-01T00:00:00.000Z"},
        {optionsMinutes, "2021-01-01T00:15:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsMinutes, "2021-01-01T00:30:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsMinutes, "2021-01-01T00:45:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsMinutes, "2021-01-01T00:59:59.999Z", "2021-01-01T00:00:00.000Z"},

        {optionsHours, "2021-01-01T00:00:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsHours, "2021-01-01T00:00:00.001Z", "2021-01-01T00:00:00.000Z"},
        {optionsHours, "2021-01-01T06:00:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsHours, "2021-01-01T12:00:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsHours, "2021-01-01T18:00:00.000Z", "2021-01-01T00:00:00.000Z"},
        {optionsHours, "2021-01-01T23:59:59.999Z", "2021-01-01T00:00:00.000Z"},
    };

    for (const auto& [granularity, input, expectedOutput] : testCases) {
        auto inputDate = dateFromISOString(input);
        ASSERT_OK(inputDate);
        auto roundedDate =
            timeseries::roundTimestampToGranularity(inputDate.getValue(), granularity);
        EXPECT_EQ(dateToISOStringUTC(roundedDate), expectedOutput);
    }
}

TEST(TimeseriesOptionsTest, RoundTimestampBySeconds) {
    std::vector<std::tuple<long long, std::string, std::string>> testCases{
        {60l, "2024-08-08T00:00:00.000Z", "2024-08-08T00:00:00.000Z"},
        {60l, "2024-08-08T00:00:00.001Z", "2024-08-08T00:00:00.000Z"},
        {60l, "2024-08-08T00:00:15.555Z", "2024-08-08T00:00:00.000Z"},
        {60l, "2024-08-08T00:00:30.555Z", "2024-08-08T00:00:00.000Z"},
        {60l, "2024-08-08T00:00:45.555Z", "2024-08-08T00:00:00.000Z"},
        {60l, "2024-08-08T00:00:59.999Z", "2024-08-08T00:00:00.000Z"},

        {60l, "2024-08-08T05:04:00.000Z", "2024-08-08T05:04:00.000Z"},
        {60l, "2024-08-08T05:04:00.001Z", "2024-08-08T05:04:00.000Z"},
        {60l, "2024-08-08T05:04:15.555Z", "2024-08-08T05:04:00.000Z"},
        {60l, "2024-08-08T05:04:30.555Z", "2024-08-08T05:04:00.000Z"},
        {60l, "2024-08-08T05:04:45.555Z", "2024-08-08T05:04:00.000Z"},
        {60l, "2024-08-08T05:04:59.999Z", "2024-08-08T05:04:00.000Z"},

        {3600l, "2024-08-08T00:00:00.000Z", "2024-08-08T00:00:00.000Z"},
        {3600l, "2024-08-08T00:00:00.001Z", "2024-08-08T00:00:00.000Z"},
        {3600l, "2024-08-08T00:15:00.000Z", "2024-08-08T00:00:00.000Z"},
        {3600l, "2024-08-08T00:30:00.000Z", "2024-08-08T00:00:00.000Z"},
        {3600l, "2024-08-08T00:45:00.000Z", "2024-08-08T00:00:00.000Z"},
        {3600l, "2024-08-08T00:59:59.999Z", "2024-08-08T00:00:00.000Z"},

        {86400l, "2024-08-08T00:00:00.000Z", "2024-08-08T00:00:00.000Z"},
        {86400l, "2024-08-08T00:00:00.001Z", "2024-08-08T00:00:00.000Z"},
        {86400l, "2024-08-08T06:00:00.000Z", "2024-08-08T00:00:00.000Z"},
        {86400l, "2024-08-08T12:00:00.000Z", "2024-08-08T00:00:00.000Z"},
        {86400l, "2024-08-08T18:00:00.000Z", "2024-08-08T00:00:00.000Z"},
        {86400l, "2024-08-08T23:59:59.999Z", "2024-08-08T00:00:00.000Z"},
    };

    for (const auto& [roundingSeconds, input, expectedOutput] : testCases) {
        auto inputDate = dateFromISOString(input);
        ASSERT_OK(inputDate);
        auto roundedDate =
            timeseries::roundTimestampBySeconds(inputDate.getValue(), roundingSeconds);
        EXPECT_EQ(dateToISOStringUTC(roundedDate), expectedOutput);
    }
}

TEST(TimeseriesOptionsTest, ExtendedRangeRoundTimestamp) {
    std::vector<std::tuple<long long, std::string, std::string>> testCases{
        {60l, "1901-01-01T00:00:12.345", "1901-01-01T00:00:00"},
        {60l, "1901-01-01T00:04:12.345", "1901-01-01T00:04:00"},
        {60l, "1901-01-01T02:04:12.345", "1901-01-01T02:04:00"},

        {60l, "1969-01-01T00:00:12.345", "1969-01-01T00:00:00"},
        {60l, "1969-01-01T00:04:12.345", "1969-01-01T00:04:00"},
        {60l, "1969-01-01T02:04:12.345", "1969-01-01T02:04:00"},

        {60l, "2040-01-01T00:00:12.345", "2040-01-01T00:00:00"},
        {60l, "2040-01-01T00:04:12.345", "2040-01-01T00:04:00"},
        {60l, "2040-01-01T02:04:12.345", "2040-01-01T02:04:00"},

        {60l, "2108-01-01T00:00:12.345", "2108-01-01T00:00:00"},
        {60l, "2108-01-01T00:04:12.345", "2108-01-01T00:04:00"},
        {60l, "2108-01-01T02:04:12.345", "2108-01-01T02:04:00"},

        {3600l, "1901-01-01T00:00:12.345", "1901-01-01T00:00:00"},
        {3600l, "1901-01-01T00:04:12.345", "1901-01-01T00:00:00"},
        {3600l, "1901-01-01T02:04:12.345", "1901-01-01T02:00:00"},

        {3600l, "1969-01-01T00:00:12.345", "1969-01-01T00:00:00"},
        {3600l, "1969-01-01T00:04:12.345", "1969-01-01T00:00:00"},
        {3600l, "1969-01-01T02:04:12.345", "1969-01-01T02:00:00"},

        {3600l, "2040-01-01T00:00:12.345", "2040-01-01T00:00:00"},
        {3600l, "2040-01-01T00:04:12.345", "2040-01-01T00:00:00"},
        {3600l, "2040-01-01T02:04:12.345", "2040-01-01T02:00:00"},

        {3600l, "2108-01-01T00:00:12.345", "2108-01-01T00:00:00"},
        {3600l, "2108-01-01T00:04:12.345", "2108-01-01T00:00:00"},
        {3600l, "2108-01-01T02:04:12.345", "2108-01-01T02:00:00"},

        {86400l, "1901-01-01T00:00:12.345", "1901-01-01T00:00:00"},
        {86400l, "1901-01-01T00:04:12.345", "1901-01-01T00:00:00"},
        {86400l, "1901-01-01T02:04:12.345", "1901-01-01T00:00:00"},

        {86400l, "1969-01-01T00:00:12.345", "1969-01-01T00:00:00"},
        {86400l, "1969-01-01T00:04:12.345", "1969-01-01T00:00:00"},
        {86400l, "1969-01-01T02:04:12.345", "1969-01-01T00:00:00"},

        {86400l, "2040-01-01T00:00:12.345", "2040-01-01T00:00:00"},
        {86400l, "2040-01-01T00:04:12.345", "2040-01-01T00:00:00"},
        {86400l, "2040-01-01T02:04:12.345", "2040-01-01T00:00:00"},

        {86400l, "2108-01-01T00:00:12.345", "2108-01-01T00:00:00"},
        {86400l, "2108-01-01T00:04:12.345", "2108-01-01T00:00:00"},
        {86400l, "2108-01-01T02:04:12.345", "2108-01-01T00:00:00"},
    };

    // TODO SERVER-94228: Support ISO 8601 date parsing and formatting of dates prior to 1970.
    static constexpr auto epoch = boost::posix_time::ptime(boost::gregorian::date(1970, 1, 1));
    auto parse = [](const std::string& input) {
        auto ptime = boost::posix_time::from_iso_extended_string(input);
        return Date_t::fromMillisSinceEpoch((ptime - epoch).total_milliseconds());
    };
    auto format = [](Date_t date) {
        boost::posix_time::milliseconds ms(date.toMillisSinceEpoch());
        return boost::posix_time::to_iso_extended_string(epoch + ms);
    };

    for (const auto& [roundingSeconds, input, expectedOutput] : testCases) {
        Date_t inputDate = parse(input);
        auto roundedDate = timeseries::roundTimestampBySeconds(inputDate, roundingSeconds);
        // We should always round down
        EXPECT_LE(roundedDate, inputDate);
        // The rounding amount should be less than the rounding seconds
        EXPECT_LT((inputDate - roundedDate).count(), roundingSeconds * 1000);
        // Ensure that we've rounded to an even number according to our rounding seconds
        EXPECT_EQ(durationCount<Seconds>(roundedDate.toDurationSinceEpoch()) % roundingSeconds, 0);
        // Validate the expected output
        EXPECT_EQ(format(roundedDate), expectedOutput);
    }
}

TEST(TimeseriesOptionsTest, ExtendedRoundMilliTimestampBySeconds) {
    std::vector<std::tuple<long long, Date_t, Date_t>> testCases{
        {60l, Date_t::fromMillisSinceEpoch(-1), Date_t::fromMillisSinceEpoch(-60000)},
        {60l, Date_t::fromMillisSinceEpoch(-1000), Date_t::fromMillisSinceEpoch(-60000)},
        {60l, Date_t::fromMillisSinceEpoch(-1001), Date_t::fromMillisSinceEpoch(-60000)},
        {60l, Date_t::fromMillisSinceEpoch(-60000), Date_t::fromMillisSinceEpoch(-60000)},
        {60l, Date_t::fromMillisSinceEpoch(-60001), Date_t::fromMillisSinceEpoch(-120000)},
        {60l, Date_t::min(), Date_t::min()},

        {3600l, Date_t::fromMillisSinceEpoch(-1), Date_t::fromMillisSinceEpoch(-3600000)},
        {3600l, Date_t::fromMillisSinceEpoch(-1000), Date_t::fromMillisSinceEpoch(-3600000)},
        {3600l, Date_t::fromMillisSinceEpoch(-1001), Date_t::fromMillisSinceEpoch(-3600000)},
        {3600l, Date_t::fromMillisSinceEpoch(-3600000), Date_t::fromMillisSinceEpoch(-3600000)},
        {3600l, Date_t::fromMillisSinceEpoch(-3600001), Date_t::fromMillisSinceEpoch(-7200000)},
        {3600l, Date_t::min(), Date_t::min()},

        {86400l, Date_t::fromMillisSinceEpoch(-1), Date_t::fromMillisSinceEpoch(-86400000)},
        {86400l, Date_t::fromMillisSinceEpoch(-1000), Date_t::fromMillisSinceEpoch(-86400000)},
        {86400l, Date_t::fromMillisSinceEpoch(-1001), Date_t::fromMillisSinceEpoch(-86400000)},
        {86400l, Date_t::fromMillisSinceEpoch(-86400000), Date_t::fromMillisSinceEpoch(-86400000)},
        {86400l, Date_t::fromMillisSinceEpoch(-86400001), Date_t::fromMillisSinceEpoch(-172800000)},
        {86400l, Date_t::min(), Date_t::min()},
    };

    for (const auto& [roundingSeconds, input, expectedOutput] : testCases) {
        auto roundedDate = timeseries::roundTimestampBySeconds(input, roundingSeconds);
        EXPECT_EQ(roundedDate, expectedOutput);
    }
}

TEST(TimeseriesOptionsTest, CanUseFixedBucketOptimizations) {
    auto withFixedBucketing = [](TimeseriesOptions options) {
        options.setFixedBucketing(true);
        return options;
    };

    const auto optionsEqualAndNone =
        createTimeseriesOptionsWithBucketMaxSpanAndRoundingSeconds(boost::none, boost::none);
    const auto optionsEqualNotNone =
        createTimeseriesOptionsWithBucketMaxSpanAndRoundingSeconds(8675309, 8675309);
    const auto optionsMaxSpanAndNone =
        createTimeseriesOptionsWithBucketMaxSpanAndRoundingSeconds(42, boost::none);
    const auto optionsNoneAndRounding =
        createTimeseriesOptionsWithBucketMaxSpanAndRoundingSeconds(boost::none, 10019);
    const auto optionsValuesNotEqual =
        createTimeseriesOptionsWithBucketMaxSpanAndRoundingSeconds(1633, 77);

    // With feature flag off, always returns false regardless of options.
    {
        unittest::ServerParameterGuard flagController("featureFlagFixedBucketingOptimizations",
                                                      false);
        for (const auto& opts : {withFixedBucketing(optionsEqualAndNone),
                                 withFixedBucketing(optionsEqualNotNone),
                                 withFixedBucketing(optionsMaxSpanAndNone),
                                 withFixedBucketing(optionsNoneAndRounding),
                                 withFixedBucketing(optionsValuesNotEqual),
                                 optionsEqualAndNone,
                                 optionsEqualNotNone,
                                 optionsMaxSpanAndNone,
                                 optionsNoneAndRounding,
                                 optionsValuesNotEqual}) {
            EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(opts, false));
        }
    }

    // With feature flag on (the default), no extended range data: result depends on fixedBucketing
    // field and maxSpan == rounding.
    EXPECT_TRUE(
        timeseries::canUseFixedBucketOptimizations(withFixedBucketing(optionsEqualAndNone), false))
        << "BucketMaxSpanSeconds=none, BucketRoundingSeconds=none, "
        << "fixedBucketing=true implies buckets should be fixed.";

    EXPECT_TRUE(
        timeseries::canUseFixedBucketOptimizations(withFixedBucketing(optionsEqualNotNone), false))
        << "BucketMaxSpanSeconds=value, BucketRoundingSeconds=value, "
        << "fixedBucketing=true implies buckets should be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(
        withFixedBucketing(optionsMaxSpanAndNone), false))
        << "BucketMaxSpanSeconds=value, BucketRoundingSeconds=none, "
        << "fixedBucketing=true implies buckets should not be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(
        withFixedBucketing(optionsNoneAndRounding), false))
        << "BucketMaxSpanSeconds=none, BucketRoundingSeconds=value, "
        << "fixedBucketing=true implies buckets should not be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(
        withFixedBucketing(optionsValuesNotEqual), false))
        << "BucketMaxSpanSeconds=value1, BucketRoundingSeconds=value2, "
        << "fixedBucketing=true implies buckets should not be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(optionsEqualAndNone, false))
        << "BucketMaxSpanSeconds=none, BucketRoundingSeconds=none, "
        << "fixedBucketing unset implies buckets should not be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(optionsEqualNotNone, false))
        << "BucketMaxSpanSeconds=value, BucketRoundingSeconds=value, "
        << "fixedBucketing unset implies buckets should not be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(optionsMaxSpanAndNone, false))
        << "BucketMaxSpanSeconds=value, BucketRoundingSeconds=none, "
        << "fixedBucketing unset implies buckets should not be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(optionsNoneAndRounding, false))
        << "BucketMaxSpanSeconds=none, BucketRoundingSeconds=value, "
        << "fixedBucketing unset implies buckets should not be fixed.";

    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(optionsValuesNotEqual, false))
        << "BucketMaxSpanSeconds=value1, BucketRoundingSeconds=value2, "
        << "fixedBucketing unset implies buckets should not be fixed.";
}

TEST(TimeseriesOptionsTest, CanUseFixedBucketOptimizationsRequiresKnownExtendedRangeState) {
    auto options = createTimeseriesOptionsWithBucketMaxSpanAndRoundingSeconds(3600, 3600);
    options.setFixedBucketing(true);

    // Otherwise-eligible options only unlock the optimization when the caller affirmatively
    // knows there's no extended-range data. Omitting the argument, or explicitly passing
    // boost::none or true, must conservatively disable it.
    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(options))
        << "Omitting hasExtendedRangeData should conservatively disable the optimization.";
    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(options, boost::none))
        << "Unknown extended-range status should conservatively disable the optimization.";
    EXPECT_FALSE(timeseries::canUseFixedBucketOptimizations(options, true))
        << "Known extended-range data must disable the optimization.";
    EXPECT_TRUE(timeseries::canUseFixedBucketOptimizations(options, false))
        << "Confirmed absence of extended-range data should allow the optimization.";
}

TEST(TimeseriesOptionsTest, OptionsAreEqualFixedBucketing) {
    auto makeOptions = [](boost::optional<bool> fixedBucketing) {
        TimeseriesOptions options{"time"};
        if (fixedBucketing.has_value()) {
            options.setFixedBucketing(*fixedBucketing);
        }
        return options;
    };

    const auto unset = makeOptions(boost::none);
    const auto enabled = makeOptions(true);
    const auto disabled = makeOptions(false);

    // Same values compare equal.
    EXPECT_TRUE(timeseries::optionsAreEqual(unset, unset));
    EXPECT_TRUE(timeseries::optionsAreEqual(enabled, enabled));
    EXPECT_TRUE(timeseries::optionsAreEqual(disabled, disabled));

    // Different values compare unequal. In particular `unset` is distinct from `false` — even
    // though `OptionalBool::operator bool()` would conflate them, optionsAreEqual treats all
    // three states (unset, false, true) as distinct.
    EXPECT_FALSE(timeseries::optionsAreEqual(unset, enabled));
    EXPECT_FALSE(timeseries::optionsAreEqual(unset, disabled));
    EXPECT_FALSE(timeseries::optionsAreEqual(enabled, disabled));
}

// Verify `applyTimeseriesOptionsModifications`'s `fixedBucketing` handling across the matrix of
// {unset, false, true} × {bucketing change, no change}: only `true + change` flips to false,
// all other combinations leave the field unchanged. Spot-check the `true → false` case for
// granularity changes at the end since they share the same code path.
TEST(TimeseriesOptionsTest, FixedBucketingHandling) {
    auto makeOptions = [](boost::optional<bool> fixedBucketing) {
        TimeseriesOptions options{"time"};
        options.setBucketMaxSpanSeconds(100);
        options.setBucketRoundingSeconds(100);
        if (fixedBucketing.has_value()) {
            options.setFixedBucketing(*fixedBucketing);
        }
        return options;
    };

    CollModTimeseries changeMod;
    changeMod.setBucketMaxSpanSeconds(200);
    changeMod.setBucketRoundingSeconds(200);

    // Same span/rounding values as the collection — no-op via numerical comparison.
    CollModTimeseries sameValuesMod;
    sameValuesMod.setBucketMaxSpanSeconds(100);
    sameValuesMod.setBucketRoundingSeconds(100);

    // unset + bucketing change → fixedBucketing stays unset.
    {
        auto res =
            timeseries::applyTimeseriesOptionsModifications(makeOptions(boost::none), changeMod);
        ASSERT_OK(res.getStatus());
        auto [newOpts, updated] = res.getValue();
        ASSERT_TRUE(updated);
        ASSERT_FALSE(newOpts.getFixedBucketing().has_value());
    }

    // false + bucketing change → fixedBucketing stays false.
    {
        auto res = timeseries::applyTimeseriesOptionsModifications(makeOptions(false), changeMod);
        ASSERT_OK(res.getStatus());
        auto [newOpts, updated] = res.getValue();
        ASSERT_TRUE(updated);
        ASSERT_TRUE(newOpts.getFixedBucketing().has_value());
        ASSERT_FALSE(newOpts.getFixedBucketing());
    }

    // true + bucketing change → fixedBucketing becomes false.
    {
        auto res = timeseries::applyTimeseriesOptionsModifications(makeOptions(true), changeMod);
        ASSERT_OK(res.getStatus());
        auto [newOpts, updated] = res.getValue();
        ASSERT_TRUE(updated);
        ASSERT_TRUE(newOpts.getFixedBucketing().has_value());
        ASSERT_FALSE(newOpts.getFixedBucketing());
    }

    // true + same bucketing values → fixedBucketing untouched, no update.
    {
        auto res =
            timeseries::applyTimeseriesOptionsModifications(makeOptions(true), sameValuesMod);
        ASSERT_OK(res.getStatus());
        auto [newOpts, updated] = res.getValue();
        ASSERT_FALSE(updated);
        ASSERT_TRUE(newOpts.getFixedBucketing().has_value());
        ASSERT_TRUE(newOpts.getFixedBucketing());
    }

    // Granularity changes go through the same code path as explicit span/rounding changes. Only
    // test the significant true → false case; the other cases (where fixedBucketing stays
    // unchanged) are already covered by the sub-blocks above.
    {
        TimeseriesOptions opts{"time"};
        opts.setGranularity(BucketGranularityEnum::Seconds);
        opts.setFixedBucketing(true);

        CollModTimeseries mod;
        mod.setGranularity(BucketGranularityEnum::Minutes);

        auto res = timeseries::applyTimeseriesOptionsModifications(opts, mod);
        ASSERT_OK(res.getStatus());
        auto [newOpts, updated] = res.getValue();
        ASSERT_TRUE(updated);
        ASSERT_TRUE(newOpts.getFixedBucketing().has_value());
        ASSERT_FALSE(newOpts.getFixedBucketing());
    }
}

// Verify `setFixedBucketingDefaultForNewCollection`: only flagEnabled=true with an unset field
// sets fixedBucketing to true; all other combinations leave the field unchanged.
// Parameters: (flagEnabled, initialValue, expectedValue).
using SetFixedBucketingTestParams = std::tuple<bool, boost::optional<bool>, boost::optional<bool>>;
class SetFixedBucketingDefaultTest : public testing::TestWithParam<SetFixedBucketingTestParams> {};

TEST_P(SetFixedBucketingDefaultTest, SetFixedBucketingDefaultForNewCollection) {
    auto [flagEnabled, initial, expected] = GetParam();
    TimeseriesOptions opts{"time"};
    if (initial.has_value())
        opts.setFixedBucketing(*initial);
    timeseries::setFixedBucketingDefaultForNewCollection(opts, flagEnabled);
    ASSERT_EQ(opts.getFixedBucketing().has_value(), expected.has_value());
    if (expected.has_value()) {
        ASSERT_EQ(static_cast<bool>(opts.getFixedBucketing()), *expected);
    }
}

INSTANTIATE_TEST_SUITE_P(TimeseriesOptions,
                         SetFixedBucketingDefaultTest,
                         testing::Values(
                             // flag on: unset => true, explicit values preserved
                             SetFixedBucketingTestParams{true, boost::none, true},
                             SetFixedBucketingTestParams{true, false, false},
                             SetFixedBucketingTestParams{true, true, true},
                             // flag off: no-op regardless of initial value
                             SetFixedBucketingTestParams{false, boost::none, boost::none},
                             SetFixedBucketingTestParams{false, false, false},
                             SetFixedBucketingTestParams{false, true, true}));

// Verify `inheritFixedBucketingIfOmitted`: if requested has no fixedBucketing, inherit from
// existing; if requested has it set (true or false), leave it unchanged.
// Parameters: (requestedValue, existingValue, expectedValue).
using InheritFixedBucketingTestParams =
    std::tuple<boost::optional<bool>, boost::optional<bool>, boost::optional<bool>>;
class InheritFixedBucketingTest : public testing::TestWithParam<InheritFixedBucketingTestParams> {};

TEST_P(InheritFixedBucketingTest, InheritFixedBucketingIfOmitted) {
    auto [requestedVal, existingVal, expectedVal] = GetParam();
    TimeseriesOptions requested{"time"};
    if (requestedVal.has_value())
        requested.setFixedBucketing(*requestedVal);
    TimeseriesOptions existing{"time"};
    if (existingVal.has_value())
        existing.setFixedBucketing(*existingVal);
    timeseries::inheritFixedBucketingIfOmitted(requested, existing);
    ASSERT_EQ(requested.getFixedBucketing().has_value(), expectedVal.has_value());
    if (expectedVal.has_value()) {
        ASSERT_EQ(static_cast<bool>(requested.getFixedBucketing()), *expectedVal);
    }
}

INSTANTIATE_TEST_SUITE_P(TimeseriesOptions,
                         InheritFixedBucketingTest,
                         testing::Values(
                             // requested unset: inherits from existing
                             InheritFixedBucketingTestParams{boost::none, true, true},
                             InheritFixedBucketingTestParams{boost::none, false, false},
                             InheritFixedBucketingTestParams{boost::none, boost::none, boost::none},
                             // requested set: unchanged regardless of existing
                             InheritFixedBucketingTestParams{true, true, true},
                             InheritFixedBucketingTestParams{true, false, true},
                             InheritFixedBucketingTestParams{true, boost::none, true},
                             InheritFixedBucketingTestParams{false, true, false},
                             InheritFixedBucketingTestParams{false, false, false},
                             InheritFixedBucketingTestParams{false, boost::none, false}));

TEST(TimeseriesOptionsTest, ValidateAndSetBucketingParametersNonOverlappingDefaults) {
    // No parameters: non-overlapping defaults store equal span and rounding, with no granularity.
    {
        TimeseriesOptions opts;
        ASSERT_OK(timeseries::validateAndSetNonOverlappingBucketingParameters(opts));
        ASSERT_FALSE(opts.getGranularity());
        ASSERT_EQ(opts.getBucketMaxSpanSeconds(), 3600);
        ASSERT_EQ(opts.getBucketRoundingSeconds(), 3600);
    }
    // Granularity only: granularity is dropped in favor of span/rounding.
    {
        auto opts = createTimeseriesOptionsWithGranularity(BucketGranularityEnum::Hours);
        ASSERT_OK(timeseries::validateAndSetNonOverlappingBucketingParameters(opts));
        ASSERT_FALSE(opts.getGranularity());
        ASSERT_EQ(opts.getBucketMaxSpanSeconds(), 2592000);
        ASSERT_EQ(opts.getBucketRoundingSeconds(), 2592000);
    }
}

TEST(TimeseriesOptionsTest, ValidateAndSetBucketingParametersLegacyDefaults) {
    // No parameters: legacy format stores seconds granularity and only the max span.
    {
        TimeseriesOptions opts;
        ASSERT_OK(timeseries::validateAndSetBucketingParameters(opts));
        ASSERT_EQ(opts.getGranularity(), BucketGranularityEnum::Seconds);
        ASSERT_EQ(opts.getBucketMaxSpanSeconds(), 3600);
        ASSERT_FALSE(opts.getBucketRoundingSeconds());
    }
    // Granularity only: granularity is kept.
    {
        auto opts = createTimeseriesOptionsWithGranularity(BucketGranularityEnum::Minutes);
        ASSERT_OK(timeseries::validateAndSetBucketingParameters(opts));
        ASSERT_EQ(opts.getGranularity(), BucketGranularityEnum::Minutes);
        ASSERT_EQ(opts.getBucketMaxSpanSeconds(), 86400);
        ASSERT_FALSE(opts.getBucketRoundingSeconds());
    }
}

TEST(TimeseriesOptionsTest, InferGranularityFromBucketingParameters) {
    // Granularity already set: return it directly.
    {
        TimeseriesOptions opts;
        opts.setGranularity(BucketGranularityEnum::Minutes);
        ASSERT_EQ(*timeseries::inferGranularityFromBucketingParameters(opts),
                  BucketGranularityEnum::Minutes);
    }
    // maxSpan == rounding == canonical granularity value: infer granularity.
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(3600);
        opts.setBucketRoundingSeconds(3600);
        ASSERT_EQ(*timeseries::inferGranularityFromBucketingParameters(opts),
                  BucketGranularityEnum::Seconds);
    }
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(86400);
        opts.setBucketRoundingSeconds(86400);
        ASSERT_EQ(*timeseries::inferGranularityFromBucketingParameters(opts),
                  BucketGranularityEnum::Minutes);
    }
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(2592000);
        opts.setBucketRoundingSeconds(2592000);
        ASSERT_EQ(*timeseries::inferGranularityFromBucketingParameters(opts),
                  BucketGranularityEnum::Hours);
    }
    // maxSpan != rounding: cannot infer.
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(3600);
        opts.setBucketRoundingSeconds(60);
        ASSERT_FALSE(timeseries::inferGranularityFromBucketingParameters(opts).has_value());
    }
    // maxSpan == rounding but not a canonical value: cannot infer.
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(120);
        opts.setBucketRoundingSeconds(120);
        ASSERT_FALSE(timeseries::inferGranularityFromBucketingParameters(opts).has_value());
    }
    // Only one of the two parameters set: cannot infer.
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(3600);
        ASSERT_FALSE(timeseries::inferGranularityFromBucketingParameters(opts).has_value());
    }
}

namespace {
TimeseriesOptions makeEqualityOptions(boost::optional<BucketGranularityEnum> granularity,
                                      boost::optional<int32_t> maxSpan,
                                      boost::optional<int32_t> rounding) {
    TimeseriesOptions opts{"t"};
    opts.setGranularity(granularity);
    opts.setBucketMaxSpanSeconds(maxSpan);
    opts.setBucketRoundingSeconds(rounding);
    return opts;
}

void assertEqualFixedBucketing(const TimeseriesOptions& a, const TimeseriesOptions& b) {
    ASSERT_TRUE(timeseries::optionsAreEqualFixedBucketing(a, b));
    ASSERT_TRUE(timeseries::optionsAreEqualFixedBucketing(b, a));
}

void assertNotEqualFixedBucketing(const TimeseriesOptions& a, const TimeseriesOptions& b) {
    ASSERT_FALSE(timeseries::optionsAreEqualFixedBucketing(a, b));
    ASSERT_FALSE(timeseries::optionsAreEqualFixedBucketing(b, a));
}
}  // namespace

TEST(TimeseriesOptionsTest, OptionsAreEqualFixedBucketingBareSpecVsNewFormat) {
    // A bare spec resolves to the new-format defaults {3600, 3600}.
    assertEqualFixedBucketing(makeEqualityOptions(boost::none, boost::none, boost::none),
                              makeEqualityOptions(boost::none, 3600, 3600));
    assertNotEqualFixedBucketing(makeEqualityOptions(boost::none, boost::none, boost::none),
                                 makeEqualityOptions(boost::none, 86400, 86400));
}

TEST(TimeseriesOptionsTest, OptionsAreEqualFixedBucketingBareGranularityVsNewFormat) {
    // A granularity-only spec resolves to new-format with rounding == the granularity's max span.
    for (auto g : {BucketGranularityEnum::Seconds,
                   BucketGranularityEnum::Minutes,
                   BucketGranularityEnum::Hours}) {
        const auto span = timeseries::getMaxSpanSecondsFromGranularity(g);
        assertEqualFixedBucketing(makeEqualityOptions(g, boost::none, boost::none),
                                  makeEqualityOptions(boost::none, span, span));
    }
}

TEST(TimeseriesOptionsTest, OptionsAreEqualFixedBucketingOldFormat) {
    for (auto g : {BucketGranularityEnum::Seconds,
                   BucketGranularityEnum::Minutes,
                   BucketGranularityEnum::Hours}) {
        const auto span = timeseries::getMaxSpanSecondsFromGranularity(g);
        const auto oldFormat = makeEqualityOptions(g, span, boost::none);

        // Old format equals itself, but is distinct from the new format with rounding == maxSpan,
        // because their bucketing behavior differs.
        assertEqualFixedBucketing(oldFormat, oldFormat);
        assertNotEqualFixedBucketing(oldFormat, makeEqualityOptions(boost::none, span, span));
    }
}

TEST(TimeseriesOptionsTest, OptionsAreEqualFixedBucketingInvalidSpecsAreNeverEqual) {
    // Combinations that creation rejects have no resolved form, even compared with themselves.
    const std::vector<TimeseriesOptions> invalid{
        // Rounding alongside granularity.
        makeEqualityOptions(BucketGranularityEnum::Seconds, boost::none, 60),
        makeEqualityOptions(BucketGranularityEnum::Seconds, 3600, 3600),
        // maxSpan that differs from the granularity default.
        makeEqualityOptions(BucketGranularityEnum::Seconds, 7200, boost::none),
        // Only one of the pair without granularity, or an unequal pair.
        makeEqualityOptions(boost::none, 3600, boost::none),
        makeEqualityOptions(boost::none, boost::none, 3600),
        makeEqualityOptions(boost::none, 3600, 60),
    };
    // Note: the explicit pair {3600, 60} is in this list even though it spells out the legacy
    // seconds rounding. Without a granularity, creation requires rounding == maxSpan.
    const auto valid = makeEqualityOptions(boost::none, 3600, 3600);
    for (const auto& opts : invalid) {
        assertNotEqualFixedBucketing(opts, opts);
        assertNotEqualFixedBucketing(opts, valid);
    }
}

TEST(TimeseriesOptionsTest, OptionsAreEqualFixedBucketingComparesOtherFields) {
    auto base = makeEqualityOptions(boost::none, 3600, 3600);

    auto differentTime = base;
    differentTime.setTimeField("other");
    assertNotEqualFixedBucketing(base, differentTime);

    auto withMeta = base;
    withMeta.setMetaField(std::string("m"));
    assertNotEqualFixedBucketing(base, withMeta);

    // fixedBucketing: unset, false and true are three distinct states.
    auto fixedTrue = base;
    fixedTrue.setFixedBucketing(true);
    auto fixedFalse = base;
    fixedFalse.setFixedBucketing(false);
    assertEqualFixedBucketing(fixedTrue, fixedTrue);
    assertNotEqualFixedBucketing(base, fixedTrue);
    assertNotEqualFixedBucketing(base, fixedFalse);
    assertNotEqualFixedBucketing(fixedTrue, fixedFalse);
}

TEST(TimeseriesOptionsTest, EffectiveBucketRoundingSeconds) {
    const std::vector<std::pair<BucketGranularityEnum, int32_t>> legacy{
        {BucketGranularityEnum::Seconds, 60},
        {BucketGranularityEnum::Minutes, 60 * 60},
        {BucketGranularityEnum::Hours, 60 * 60 * 24}};

    // Explicit bucketRoundingSeconds wins, with or without a stored granularity.
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(3600);
        opts.setBucketRoundingSeconds(120);
        ASSERT_EQ(timeseries::getEffectiveBucketRoundingSeconds(opts), 120);
        opts.setGranularity(BucketGranularityEnum::Hours);
        ASSERT_EQ(timeseries::getEffectiveBucketRoundingSeconds(opts), 120);
    }
    for (auto [granularity, expected] : legacy) {
        // Old format: granularity and maxSpan, no rounding -> legacy per-granularity value.
        TimeseriesOptions oldFormat;
        oldFormat.setGranularity(granularity);
        oldFormat.setBucketMaxSpanSeconds(
            timeseries::getMaxSpanSecondsFromGranularity(granularity));
        ASSERT_EQ(timeseries::getEffectiveBucketRoundingSeconds(oldFormat), expected);

        // Granularity only -> still the legacy value, not the max span.
        TimeseriesOptions granularityOnly;
        granularityOnly.setGranularity(granularity);
        ASSERT_EQ(timeseries::getEffectiveBucketRoundingSeconds(granularityOnly), expected);
    }
    // Nothing set -> legacy seconds default.
    ASSERT_EQ(timeseries::getEffectiveBucketRoundingSeconds(TimeseriesOptions{}), 60);
}

TEST(TimeseriesOptionsTest, RoundTimestampToGranularityUsesEffectiveRounding) {
    auto parse = [](const char* s) {
        return dateFromISOString(s).getValue();
    };
    auto roundedTo = [&](const TimeseriesOptions& opts, const char* ts) {
        return dateToISOStringUTC(timeseries::roundTimestampToGranularity(parse(ts), opts));
    };

    // Explicit rounding (new format, no granularity).
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(3600);
        opts.setBucketRoundingSeconds(3600);
        ASSERT_EQ(roundedTo(opts, "2021-01-01T01:30:00.000Z"), "2021-01-01T01:00:00.000Z");
    }
    // Explicit custom rounding.
    {
        TimeseriesOptions opts;
        opts.setBucketMaxSpanSeconds(3600);
        opts.setBucketRoundingSeconds(120);
        ASSERT_EQ(roundedTo(opts, "2021-01-01T01:03:45.000Z"), "2021-01-01T01:02:00.000Z");
    }
    // Old format: legacy per-granularity rounding (seconds -> minute).
    {
        TimeseriesOptions opts;
        opts.setGranularity(BucketGranularityEnum::Seconds);
        opts.setBucketMaxSpanSeconds(3600);
        ASSERT_EQ(roundedTo(opts, "2021-01-01T01:30:45.000Z"), "2021-01-01T01:30:00.000Z");
    }
}

TEST(TimeseriesOptionsTest, LegacyBucketRoundingSecondsFromGranularity) {
    ASSERT_EQ(
        timeseries::getLegacyBucketRoundingSecondsFromGranularity(BucketGranularityEnum::Seconds),
        60);
    ASSERT_EQ(
        timeseries::getLegacyBucketRoundingSecondsFromGranularity(BucketGranularityEnum::Minutes),
        60 * 60);
    ASSERT_EQ(
        timeseries::getLegacyBucketRoundingSecondsFromGranularity(BucketGranularityEnum::Hours),
        60 * 60 * 24);
}

}  // namespace mongo
