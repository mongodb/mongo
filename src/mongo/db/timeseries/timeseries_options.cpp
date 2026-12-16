// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/timeseries_options.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"

#include <cstdint>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo {

namespace timeseries {

namespace {

BSONObj wrapInArrayIf(bool doWrap, BSONObj&& obj) {
    if (doWrap) {
        return (::mongo::BSONArrayBuilder() << std::move(obj)).arr();
    }
    return std::move(obj);
}

enum class MissingParameterTolerance {
    kSetToDefault,
    kError,
};

/**
 * Validates the combination of 'granularity', 'bucketMaxSpanSeconds' and 'bucketRoundingSeconds'.
 * With kSetToDefault, omitted parameters are filled in: the non-overlapping format if
 * 'nonOverlappingDefaults' is true, otherwise the legacy granularity-based format. With kError,
 * omitted parameters are an error and 'timeseriesOptions' is not modified.
 */
Status checkBucketingParameters(TimeseriesOptions& timeseriesOptions,
                                MissingParameterTolerance tolerance,
                                bool nonOverlappingDefaults) {
    auto roundingSeconds = timeseriesOptions.getBucketRoundingSeconds();
    auto maxSpanSeconds = timeseriesOptions.getBucketMaxSpanSeconds();
    auto granularity = timeseriesOptions.getGranularity();

    auto maxSpanSecondsFromGranularity =
        getMaxSpanSecondsFromGranularity(granularity.get_value_or(BucketGranularityEnum::Seconds));

    if (granularity) {
        if (maxSpanSeconds && maxSpanSeconds != maxSpanSecondsFromGranularity) {
            return {ErrorCodes::InvalidOptions,
                    fmt::format("Time-series 'bucketMaxSpanSeconds' cannot be set to a value other "
                                "than the default of {} for the provided granularity",
                                maxSpanSecondsFromGranularity)};
        }

        if (roundingSeconds) {
            return {ErrorCodes::InvalidOptions,
                    "Time-series 'bucketRoundingSeconds' cannot be set alongside the granularity "
                    "parameter"};
        }

        if (!maxSpanSeconds) {
            switch (tolerance) {
                case MissingParameterTolerance::kSetToDefault:
                    if (nonOverlappingDefaults) {
                        // Only granularity was specified: clear granularity from storage and use
                        // the non-overlapping default.
                        timeseriesOptions.setGranularity(boost::none);
                        timeseriesOptions.setBucketMaxSpanSeconds(maxSpanSecondsFromGranularity);
                        timeseriesOptions.setBucketRoundingSeconds(maxSpanSecondsFromGranularity);
                    } else {
                        // Legacy format: keep granularity and store only bucketMaxSpanSeconds.
                        timeseriesOptions.setBucketMaxSpanSeconds(maxSpanSecondsFromGranularity);
                    }
                    break;
                case MissingParameterTolerance::kError:
                    return {ErrorCodes::InvalidOptions,
                            "Time-series 'bucketMaxSpanSeconds' is missing"};
            }
        }
    } else if (maxSpanSeconds || roundingSeconds) {
        if (roundingSeconds != maxSpanSeconds) {
            return {ErrorCodes::InvalidOptions,
                    "Time-series 'bucketRoundingSeconds' must be equal to 'bucketMaxSpanSeconds'"};
        }
    } else {
        if (maxSpanSeconds && maxSpanSecondsFromGranularity != maxSpanSeconds) {
            return {ErrorCodes::InvalidOptions,
                    fmt::format("Timeseries 'bucketMaxSpanSeconds' cannot be set to a value other "
                                "than the default of {} for the provided granularity",
                                maxSpanSecondsFromGranularity)};
        }
        if (tolerance == MissingParameterTolerance::kError) {
            return {ErrorCodes::InvalidOptions, "Time-series 'granularity' is missing"};
        }
        if (nonOverlappingDefaults) {
            // Seconds-sized defaults. 'granularity' is not stored; the defaults are represented via
            // bucketMaxSpanSeconds and bucketRoundingSeconds.
            timeseriesOptions.setBucketMaxSpanSeconds(maxSpanSecondsFromGranularity);
            timeseriesOptions.setBucketRoundingSeconds(maxSpanSecondsFromGranularity);
        } else {
            // Legacy format: seconds granularity with its default bucketMaxSpanSeconds.
            timeseriesOptions.setGranularity(BucketGranularityEnum::Seconds);
            timeseriesOptions.setBucketMaxSpanSeconds(maxSpanSecondsFromGranularity);
        }
    }

    return Status::OK();
}

}  // namespace

bool canUseFixedBucketOptimizations(const TimeseriesOptions& options,
                                    boost::optional<bool> hasExtendedRangeData) {
    return feature_flags::gFixedBucketingOptimizations.isEnabled() &&
        options.getFixedBucketing().value_or(false) &&
        options.getBucketMaxSpanSeconds() == options.getBucketRoundingSeconds() &&
        hasExtendedRangeData.has_value() && !hasExtendedRangeData.value();
}

Status isTimeseriesGranularityValidAndUnchanged(const TimeseriesOptions& currentOptions,
                                                const CollModTimeseries& targetOptions,
                                                bool* shouldUpdateOptions) {
    auto currentGranularity = currentOptions.getGranularity();
    auto targetGranularity = targetOptions.getGranularity();

    // If the timeseries options are completely empty, we can skip updating them.
    if (!targetGranularity.has_value() && !targetOptions.getBucketMaxSpanSeconds().has_value() &&
        !targetOptions.getBucketRoundingSeconds().has_value()) {
        if (shouldUpdateOptions)
            *shouldUpdateOptions = false;
        return Status::OK();
    }

    if (shouldUpdateOptions) {
        *shouldUpdateOptions = true;
    }

    int32_t targetMaxSpanSeconds = 0;
    int32_t targetRoundingSeconds = 0;

    if (targetGranularity) {
        // If maxSpanSeconds was given along granularity it must be the default value.
        if (targetOptions.getBucketMaxSpanSeconds() &&
            targetOptions.getBucketMaxSpanSeconds() !=
                getMaxSpanSecondsFromGranularity(targetGranularity.get())) {
            return Status{ErrorCodes::InvalidOptions,
                          "Timeseries 'bucketMaxSpanSeconds' is not configurable to a value "
                          "other than the default for the provided granularity"};
        }

        // BucketRoundingSeconds should not be passed alongside the granularity.
        if (targetOptions.getBucketRoundingSeconds()) {
            return Status{ErrorCodes::InvalidOptions,
                          "Timeseries 'bucketRoundingSeconds' is not configurable alongside the "
                          "granularity parameter"};
        }

        if (currentGranularity) {
            if (currentGranularity == targetGranularity) {
                if (shouldUpdateOptions)
                    *shouldUpdateOptions = false;
                return Status::OK();
            }
            switch (currentGranularity.get()) {
                case BucketGranularityEnum::Seconds: {
                    return Status::OK();
                }
                case BucketGranularityEnum::Minutes: {
                    if (targetGranularity != BucketGranularityEnum::Hours) {
                        return Status{
                            ErrorCodes::InvalidOptions,
                            "Invalid transition for timeseries.granularity. Can only transition "
                            "from 'seconds' to 'minutes' or 'minutes' to 'hours'."};
                    }
                    return Status::OK();
                }
                case BucketGranularityEnum::Hours: {
                    return Status{
                        ErrorCodes::InvalidOptions,
                        "Invalid transition for timeseries.granularity. Can only transition "
                        "from 'seconds' to 'minutes' or 'minutes' to 'hours'."};
                }
            }
        }

        targetMaxSpanSeconds = getMaxSpanSecondsFromGranularity(targetGranularity.get());
        targetRoundingSeconds = getBucketRoundingSecondsFromGranularity(targetGranularity.get());
    } else {
        if (!targetOptions.getBucketMaxSpanSeconds() || !targetOptions.getBucketRoundingSeconds()) {
            return Status{
                ErrorCodes::InvalidOptions,
                "Timeseries 'bucketMaxSpanSeconds' and 'bucketRoundingSeconds' need to be "
                "set alongside each other"};
        }

        targetMaxSpanSeconds = targetOptions.getBucketMaxSpanSeconds().get();
        targetRoundingSeconds = targetOptions.getBucketRoundingSeconds().get();

        if (targetMaxSpanSeconds != targetRoundingSeconds) {
            return Status{ErrorCodes::InvalidOptions,
                          "Timeseries 'bucketRoundingSeconds' needs to be equal to "
                          "'bucketMaxSpanSeconds'"};
        }
    }

    // Fall back to values derived from granularity, then to values from default granularity if not
    // specified.
    int32_t currentMaxSpanSeconds =
        currentOptions.getBucketMaxSpanSeconds().value_or(getMaxSpanSecondsFromGranularity(
            currentGranularity.value_or(BucketGranularityEnum::Seconds)));

    int32_t currentBucketRoundingSeconds = getEffectiveBucketRoundingSeconds(currentOptions);

    // Check if we are trying to set the bucketing parameters to the existing values. If so, we do
    // not need to update any existing options.
    if (currentMaxSpanSeconds == targetMaxSpanSeconds) {
        if (currentBucketRoundingSeconds == targetRoundingSeconds) {
            if (shouldUpdateOptions)
                *shouldUpdateOptions = false;
            return Status::OK();
        }
    }

    if (currentMaxSpanSeconds > targetMaxSpanSeconds) {
        return Status{
            ErrorCodes::InvalidOptions,
            "Timeseries 'bucketMaxSpanSeconds' needs to be equal or greater to transition"};
    }

    if (currentBucketRoundingSeconds > targetRoundingSeconds) {
        return Status{
            ErrorCodes::InvalidOptions,
            "Timeseries 'bucketRoundingSeconds' needs to be equal or greater to transition"};
    }

    return Status::OK();
}

int getMaxSpanSecondsFromGranularity(BucketGranularityEnum granularity) {
    switch (granularity) {
        case BucketGranularityEnum::Seconds:
            // 3600 seconds in an hour
            return 60 * 60;
        case BucketGranularityEnum::Minutes:
            // 1440 minutes in a day
            return 60 * 60 * 24;
        case BucketGranularityEnum::Hours:
            // 720 hours in an average month. Note that this only affects internal bucketing and
            // query optimizations, but users should not depend on or be aware of this estimation.
            return 60 * 60 * 24 * 30;
    }
    MONGO_UNREACHABLE;
}

StatusWith<std::pair<TimeseriesOptions, bool>> applyTimeseriesOptionsModifications(
    const TimeseriesOptions& currentOptions, const CollModTimeseries& mod) {
    TimeseriesOptions newOptions = currentOptions;
    bool shouldUpdateBucketingOptions = true;
    bool updated = false;
    auto targetGranularity = mod.getGranularity();

    auto isValidTransition = isTimeseriesGranularityValidAndUnchanged(
        currentOptions, mod, &shouldUpdateBucketingOptions);
    if (!isValidTransition.isOK()) {
        return isValidTransition;
    }

    if (shouldUpdateBucketingOptions) {
        int32_t targetMaxSpanSeconds = 0;
        boost::optional<int32_t> targetRoundingSeconds = boost::none;

        if (targetGranularity) {
            targetMaxSpanSeconds = getMaxSpanSecondsFromGranularity(targetGranularity.get());
            newOptions.setGranularity(targetGranularity.get());
        } else {
            targetMaxSpanSeconds = mod.getBucketMaxSpanSeconds().get();
            targetRoundingSeconds = mod.getBucketRoundingSeconds();
            newOptions.setGranularity(boost::none);
        }

        newOptions.setBucketMaxSpanSeconds(targetMaxSpanSeconds);
        newOptions.setBucketRoundingSeconds(targetRoundingSeconds);
        updated = true;

        // If bucketing parameters are changing, set fixedBucketing to false (if currently set
        // to true). Leave unset and false unchanged, so legacy collections (where the field is
        // never set to true) are unaffected.
        if (currentOptions.getFixedBucketing()) {
            newOptions.setFixedBucketing(false);
        }
    }

    return std::make_pair(newOptions, updated);
}

BSONObj generateViewPipeline(const TimeseriesOptions& options, bool asArray) {
    // TODO(SERVER-76411): Remove this and read the value directly after 'bucketMaxSpanSeconds' is
    // guaranteed to be present.
    // Generates the 'bucketMaxSpanSeconds' field if missing.
    auto maxSpanSeconds =
        options.getBucketMaxSpanSeconds().get_value_or(getMaxSpanSecondsFromGranularity(
            options.getGranularity().get_value_or(BucketGranularityEnum::Seconds)));

    if (options.getMetaField()) {
        return wrapInArrayIf(
            asArray,
            BSON("$_internalUnpackBucket" << BSON(
                     "timeField" << options.getTimeField() << "metaField" << *options.getMetaField()
                                 << "bucketMaxSpanSeconds" << maxSpanSeconds)));
    }
    return wrapInArrayIf(asArray,
                         BSON("$_internalUnpackBucket"
                              << BSON("timeField" << options.getTimeField()
                                                  << "bucketMaxSpanSeconds" << maxSpanSeconds)));
}

namespace {

bool fixedBucketingStatesMatch(const TimeseriesOptions& option1, const TimeseriesOptions& option2) {
    // The fixedBucketing option must match exactly. Treat unset, false, and true as three distinct
    // states.
    // NOTE: in practice, calling code normalizes the 'unset' case for brand-new collections, but
    // legacy timeseries collections still have 'unset'.
    // TODO(SERVER-127534): assert that 'fixedBucketing' is never unset once support for legacy
    // timeseries is fully removed (NOTE: some malformed legacy timeseries can survive in FCV 9.0)
    if (option1.getFixedBucketing().has_value() != option2.getFixedBucketing().has_value()) {
        return false;
    }
    if (bool(option1.getFixedBucketing()) != bool(option2.getFixedBucketing())) {
        return false;
    }
    return true;
}

// Resolves the bucketing parameters of 'opts' the way collection creation does when non-overlapping
// defaults are in effect: a granularity-only or empty spec becomes {maxSpan, rounding} with
// rounding equal to maxSpan and no stored granularity, while old-format options (granularity plus
// explicit maxSpan) are kept as is. Returns boost::none for combinations creation would reject.
// TODO(SERVER-139739): Replace with the shared defaults logic once checkBucketingParameters
// supports non-overlapping defaults.
boost::optional<TimeseriesOptions> resolveBucketingWithNonOverlappingDefaults(
    TimeseriesOptions opts) {
    const auto granularity = opts.getGranularity();
    const auto maxSpan = opts.getBucketMaxSpanSeconds();
    const auto rounding = opts.getBucketRoundingSeconds();

    if (granularity) {
        const auto defaultMaxSpan = getMaxSpanSecondsFromGranularity(*granularity);
        if (rounding || (maxSpan && *maxSpan != defaultMaxSpan)) {
            return boost::none;
        }
        if (!maxSpan) {
            opts.setGranularity(boost::none);
            opts.setBucketMaxSpanSeconds(defaultMaxSpan);
            opts.setBucketRoundingSeconds(defaultMaxSpan);
        }
    } else if (maxSpan || rounding) {
        if (maxSpan != rounding) {
            return boost::none;
        }
    } else {
        const auto defaultMaxSpan =
            getMaxSpanSecondsFromGranularity(BucketGranularityEnum::Seconds);
        opts.setBucketMaxSpanSeconds(defaultMaxSpan);
        opts.setBucketRoundingSeconds(defaultMaxSpan);
    }
    return opts;
}

// TODO(SERVER-139741): Remove this dead body once the flag enabling non-overlapping defaults is
// removed and optionsAreEqual calls optionsAreEqualFixedBucketing directly.
bool legacyOptionsAreEqual(const TimeseriesOptions& option1, const TimeseriesOptions& option2) {
    // The time field for both options must match.
    if (option1.getTimeField() != option2.getTimeField()) {
        return false;
    }

    // The meta field for both options must match.
    if (option1.getMetaField() != option2.getMetaField()) {
        return false;
    }

    // The granularities must match. An unspecified granularity is equal to
    // BucketGranularityEnum::Seconds.
    auto granularity1 = option1.getGranularity().get_value_or(BucketGranularityEnum::Seconds);
    auto granularity2 = option2.getGranularity().get_value_or(BucketGranularityEnum::Seconds);
    if (granularity1 != granularity2) {
        return false;
    }

    const auto option1BucketSpan = option1.getBucketMaxSpanSeconds().get_value_or(
        getMaxSpanSecondsFromGranularity(granularity1));
    const auto option2BucketSpan = option2.getBucketMaxSpanSeconds().get_value_or(
        getMaxSpanSecondsFromGranularity(granularity2));
    if (option1BucketSpan != option2BucketSpan) {
        return false;
    }

    const auto option1BucketRounding = option1.getBucketRoundingSeconds().get_value_or(
        getLegacyBucketRoundingSecondsFromGranularity(granularity1));
    const auto option2BucketRounding = option2.getBucketRoundingSeconds().get_value_or(
        getLegacyBucketRoundingSecondsFromGranularity(granularity2));
    if (option1BucketRounding != option2BucketRounding) {
        return false;
    }

    if (!fixedBucketingStatesMatch(option1, option2)) {
        return false;
    }

    return true;
}

}  // namespace

bool optionsAreEqual(const TimeseriesOptions& option1, const TimeseriesOptions& option2) {
    // TODO(SERVER-139739): Dispatch to optionsAreEqualFixedBucketing when the flag enabling
    // non-overlapping defaults is on.
    // TODO(SERVER-139741): Remove this forwarder and legacyOptionsAreEqual once the flag is gone.
    return legacyOptionsAreEqual(option1, option2);
}

bool optionsAreEqualFixedBucketing(const TimeseriesOptions& option1,
                                   const TimeseriesOptions& option2) {
    if (option1.getTimeField() != option2.getTimeField() ||
        option1.getMetaField() != option2.getMetaField()) {
        return false;
    }

    // Options that creation would reject have no resolved form and are never equal.
    auto resolved1 = resolveBucketingWithNonOverlappingDefaults(option1);
    auto resolved2 = resolveBucketingWithNonOverlappingDefaults(option2);
    if (!resolved1 || !resolved2) {
        return false;
    }

    if (resolved1->getBucketMaxSpanSeconds() != resolved2->getBucketMaxSpanSeconds() ||
        getEffectiveBucketRoundingSeconds(*resolved1) !=
            getEffectiveBucketRoundingSeconds(*resolved2)) {
        return false;
    }

    return fixedBucketingStatesMatch(option1, option2);
}

boost::optional<BucketGranularityEnum> inferGranularityFromBucketingParameters(
    const TimeseriesOptions& opts) {
    if (auto g = opts.getGranularity()) {
        return g;
    }
    auto maxSpan = opts.getBucketMaxSpanSeconds();
    auto rounding = opts.getBucketRoundingSeconds();
    if (!maxSpan || !rounding || *maxSpan != *rounding) {
        return boost::none;
    }
    for (auto g : {BucketGranularityEnum::Seconds,
                   BucketGranularityEnum::Minutes,
                   BucketGranularityEnum::Hours}) {
        if (*maxSpan == getMaxSpanSecondsFromGranularity(g)) {
            return g;
        }
    }
    return boost::none;
}

int getLegacyBucketRoundingSecondsFromGranularity(BucketGranularityEnum granularity) {
    switch (granularity) {
        case BucketGranularityEnum::Seconds:
            // Round down to nearest minute.
            return 60;
        case BucketGranularityEnum::Minutes:
            // Round down to nearest hour.
            return 60 * 60;
        case BucketGranularityEnum::Hours:
            // Round down to nearest day.
            return 60 * 60 * 24;
    }
    MONGO_UNREACHABLE;
}

// TODO(SERVER-139739): Dispatch to getMaxSpanSecondsFromGranularity when the flag enabling
// non-overlapping defaults is on.
int getBucketRoundingSecondsFromGranularity(BucketGranularityEnum granularity) {
    return getLegacyBucketRoundingSecondsFromGranularity(granularity);
}

int32_t getEffectiveBucketRoundingSeconds(const TimeseriesOptions& options) {
    if (auto rounding = options.getBucketRoundingSeconds()) {
        return *rounding;
    }
    return getLegacyBucketRoundingSecondsFromGranularity(
        options.getGranularity().value_or(BucketGranularityEnum::Seconds));
}

Date_t roundTimestampToGranularity(const Date_t& time, const TimeseriesOptions& options) {
    return roundTimestampBySeconds(time, getEffectiveBucketRoundingSeconds(options));
}

Date_t roundTimestampBySeconds(const Date_t& time, const long long roundingSeconds) {
    long long roundingMilliSeconds = roundingSeconds * 1000;
    long long timeMilliSeconds = time.toMillisSinceEpoch();
    long long roundedTimeMilliSeconds =
        (timeMilliSeconds - (timeMilliSeconds % roundingMilliSeconds));
    // Make sure we always round down and not towards epoch, even for dates prior to 1970 with a
    // negative duration since epoch.
    if (roundedTimeMilliSeconds > timeMilliSeconds) {
        // It is possible that we can underflow performing the subtraction below for extreme
        // cases where the input time is close to Date_t::min(). If this would be the case then just
        // return Date_t::min() instead.
        if (roundedTimeMilliSeconds < Date_t::min().toMillisSinceEpoch() + roundingMilliSeconds) {
            return Date_t::min();
        }
        roundedTimeMilliSeconds -= roundingMilliSeconds;
    }
    return Date_t::fromMillisSinceEpoch(roundedTimeMilliSeconds);
}

void setFixedBucketingDefaultForNewCollection(TimeseriesOptions& timeseriesOptions,
                                              bool fixedBucketingEnabled) {
    // TODO SERVER-127534: Remove the featureFlagFixedBucketingCatalog gating and default
    // 'fixedBucketing' unconditionally once 9.0 becomes last LTS.
    // Default 'fixedBucketing' to true when the user omitted it. No-op when the feature flag is
    // off or the user set the field explicitly (an explicit false is preserved). Use has_value()
    // (not operator bool()) so that an explicit false is preserved.
    if (fixedBucketingEnabled && !timeseriesOptions.getFixedBucketing().has_value()) {
        timeseriesOptions.setFixedBucketing(true);
    }
}

void inheritFixedBucketingIfOmitted(TimeseriesOptions& requested,
                                    const TimeseriesOptions& existing) {
    if (!requested.getFixedBucketing().has_value()) {
        requested.setFixedBucketing(existing.getFixedBucketing());
    }
}

Status validateAndSetNonOverlappingBucketingParameters(TimeseriesOptions& timeseriesOptions) {
    return checkBucketingParameters(timeseriesOptions,
                                    MissingParameterTolerance::kSetToDefault,
                                    /*nonOverlappingDefaults=*/true);
}

Status validateAndSetBucketingParameters(TimeseriesOptions& timeseriesOptions) {
    return checkBucketingParameters(timeseriesOptions,
                                    MissingParameterTolerance::kSetToDefault,
                                    /*nonOverlappingDefaults=*/false);
}

Status validateBucketingParameters(const TimeseriesOptions& timeseriesOptions) {
    return checkBucketingParameters(const_cast<TimeseriesOptions&>(timeseriesOptions),
                                    MissingParameterTolerance::kError,
                                    /*nonOverlappingDefaults=*/true);
}

}  // namespace timeseries
}  // namespace mongo
