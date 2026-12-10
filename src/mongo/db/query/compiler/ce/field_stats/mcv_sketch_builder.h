// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_gen.h"
#include "mongo/db/query/compiler/stats/space_saving.h"

#include <cstddef>
#include <deque>
#include <span>

namespace mongo::ce {

/**
 * Computes independent per-field MCVs in tuple order, excluding null, undefined, and missing
 * values. Retains at most the configured number of counters per field; a zero limit produces
 * one empty sketch per field.
 */
class McvSketchBuilder {
public:
    // A non-null collator must outlive the builder. nullptr selects binary comparison.
    McvSketchBuilder(size_t numFields,
                     const CollatorInterface* collator,
                     size_t maxCountersPerField);

    /**
     * Values must follow the same field order on every call to match the corresponding sketches.
     * Values with an estimated memory size above 1 KiB are skipped.
     * Retained values are copied so they can outlive the caller's document.
     */
    void accumulate(std::span<const sbe::value::TagValueView> values);

    /**
     * Each retained value's true frequency lies in [estFreq - err, estFreq]. Keeps only the heavy
     * hitters relative to the number of values accumulated into each sketch so far.
     */
    std::vector<McvSketch> getStats() const;

private:
    const size_t _maxCountersPerField;

    // Deque constructs nonmovable sketches in place without relocating existing elements.
    std::deque<stats::SpaceSavingSketch> _sketches;

    // Number of values accumulated into each sketch; a value skipped as nullish or oversized
    // does not count. Used as the input size when extracting heavy hitters.
    std::vector<size_t> _numAccumulated;
};

}  // namespace mongo::ce
