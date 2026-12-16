// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <utility>

#include <boost/optional.hpp>

[[MONGO_MOD_PUBLIC]];

namespace mongo::timeseries {

/**
 * Evaluates whether fixed-bucket query optimizations can be used.
 *
 * Returns true if fixed-bucket query optimizations are enabled (via
 * featureFlagFixedBucketingOptimizations), applicable to the specified timeseries options, and the
 * caller has confirmed there is no extended-range data to worry about. 'hasExtendedRangeData' is
 * boost::none when the caller cannot determine this (e.g. on the router, which lacks per-shard
 * extended-range information) and the optimizations must conservatively be disabled.
 */
bool canUseFixedBucketOptimizations(const TimeseriesOptions& options,
                                    boost::optional<bool> hasExtendedRangeData = boost::none);

/**
 * Evaluates whether the transition of timeseries granularities is valid (returning Status::OK if
 * the transition is acceptable) and if a pointer is given, it will be modified to reflect if the
 * options have changed.
 */
Status isTimeseriesGranularityValidAndUnchanged(const TimeseriesOptions& currentOptions,
                                                const CollModTimeseries& targetOptions,
                                                bool* shouldUpdateOptions = nullptr);

/**
 * Returns the default bucket timespan associated with the given granularity.
 */
int getMaxSpanSecondsFromGranularity(BucketGranularityEnum granularity);

StatusWith<std::pair<TimeseriesOptions, bool>> applyTimeseriesOptionsModifications(
    const TimeseriesOptions& current, const CollModTimeseries& mod);

BSONObj generateViewPipeline(const TimeseriesOptions& options, bool asArray);

bool optionsAreEqual(const TimeseriesOptions& option1, const TimeseriesOptions& option2);

/**
 * Like optionsAreEqual, but compares options as they would be resolved with non-overlapping
 * defaults: a granularity-only or empty spec is equal to the explicit {maxSpan, rounding} options
 * (rounding == maxSpan) it would resolve to, and old-format options (granularity plus explicit
 * maxSpan) use the legacy per-granularity rounding. Options that creation would reject compare
 * unequal to everything.
 *
 * TODO(SERVER-139739): Not yet used by optionsAreEqual; to be wired in when the flag that enables
 * non-overlapping defaults is on.
 */
bool optionsAreEqualFixedBucketing(const TimeseriesOptions& option1,
                                   const TimeseriesOptions& option2);

/**
 * Returns the number of seconds used to round down the bucket ID and control.min timestamp.
 * TODO(SERVER-139739): Dispatch to getMaxSpanSecondsFromGranularity when the flag enabling
 * non-overlapping defaults is on.
 */
int getBucketRoundingSecondsFromGranularity(BucketGranularityEnum granularity);

/**
 * Returns the legacy per-granularity rounding seconds used by old-format
 * collections that store granularity without an explicit bucketRoundingSeconds.
 */
int getLegacyBucketRoundingSecondsFromGranularity(BucketGranularityEnum granularity);

/**
 * Returns the number of seconds used to round down the bucket ID and control.min timestamp for the
 * given (already resolved) options. An explicit bucketRoundingSeconds wins; otherwise the legacy
 * per-granularity value for the stored granularity is used, defaulting to seconds granularity.
 */
int32_t getEffectiveBucketRoundingSeconds(const TimeseriesOptions& options);

/**
 * Infers the granularity from bucketMaxSpanSeconds and bucketRoundingSeconds when they match a
 * standard granularity value (both equal getMaxSpanSecondsFromGranularity). Returns the granularity
 * if already set or if it can be inferred; otherwise returns boost::none.
 */
boost::optional<BucketGranularityEnum> inferGranularityFromBucketingParameters(
    const TimeseriesOptions& opts);

/**
 * Rounds down timestamp to the specified granularity.
 */
Date_t roundTimestampToGranularity(const Date_t& time, const TimeseriesOptions& options);

/**
 * Rounds down timestamp by the specified seconds.
 */
Date_t roundTimestampBySeconds(const Date_t& time, long long roundingSeconds);

/**
 * Defaults the 'fixedBucketing' option to true for a NEW viewless time-series collection when the
 * user omitted it. No-op when 'fixedBucketingEnabled' (featureFlagFixedBucketingCatalog) is false,
 * or when the field was set explicitly (an explicit false is preserved). Only call for viewless
 * collections; the caller is responsible for the viewless check.
 */
void setFixedBucketingDefaultForNewCollection(TimeseriesOptions& timeseriesOptions,
                                              bool fixedBucketingEnabled);

/**
 * Inherits the 'fixedBucketing' value from 'existing' into 'requested' if the field is absent
 * in 'requested'.
 */
void inheritFixedBucketingIfOmitted(TimeseriesOptions& requested,
                                    const TimeseriesOptions& existing);

/**
 * Validates the combination of bucketRoundingSeconds, bucketMaxSpanSeconds and granularity in
 * TimeseriesOptions. If the parameters are not valid we return a bad status and if no parameters
 * are passed through we set them to their default values.
 *
 * The non-overlapping variant is the target behavior: granularity-only and no-parameter specs get
 * bucketRoundingSeconds equal to bucketMaxSpanSeconds and no stored granularity. New collections
 * use it once featureFlagFixedBucketingDefault is enabled.
 *
 * validateAndSetBucketingParameters keeps the pre-existing (legacy) format: a stored granularity
 * (seconds if omitted) with only bucketMaxSpanSeconds. It is used for new collections while the
 * flag is disabled, and to normalize a request against an existing legacy-format collection, which
 * can exist indefinitely.
 *
 * TODO SERVER-139741: Clean up the old interface, e.g. rename validateAndSetBucketingParameters to
 * make its legacy behavior explicit or remove it.
 */
Status validateAndSetNonOverlappingBucketingParameters(TimeseriesOptions& timeseriesOptions);
Status validateAndSetBucketingParameters(TimeseriesOptions& timeseriesOptions);

/**
 * Validates the combination of bucketRoundingSeconds, bucketMaxSpanSeconds and granularity in
 * TimeseriesOptions. Returns a non-OK status if the options are not valid or if required parameters
 * are missing.
 */
Status validateBucketingParameters(const TimeseriesOptions&);
}  // namespace mongo::timeseries
