// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_gen.h"
#include "mongo/db/query/compiler/ce/field_stats/mcv_sketch_builder.h"
#include "mongo/db/query/compiler/ce/field_stats/ndv_sketch_builder.h"
#include "mongo/db/query/compiler/stats/ce_histogram.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace mongo::ce {

/**
 * Collects independent per-field statistics (basic counters, type counts, one NDV sketch and one
 * MCV sketch) from the same document observations, and produces one SingleFieldStatsDoc per
 * path. Documents with arrays along or objects at a path are excluded from that field's type
 * counts, NDV and MCV. Validates and normalizes field paths before constructing the builders.
 */
class SingleFieldStatsBuilder {
public:
    // A non-null collator must outlive the builder. nullptr selects binary comparison.
    SingleFieldStatsBuilder(const std::vector<std::string>& fieldPaths,
                            const UUID& collectionUuid,
                            const CollatorInterface* collator);

    void accumulate(const BSONObj& document);

    /** Returns one document per path, in canonical (sorted) path order. */
    std::vector<SingleFieldStatsDoc> getStats() const;

private:
    struct FieldState {
        explicit FieldState(const CollatorInterface* collator)
            : ndv(1, collator), mcv(1, collator) {}

        std::int64_t documentCount = 0;
        std::int64_t trueCount = 0;
        std::int64_t falseCount = 0;
        std::int64_t nanCount = 0;
        // Documents whose value at the path is an empty array; also counted in nonScalarCount.
        std::int64_t emptyArrayCount = 0;
        std::int64_t missingCount = 0;
        // Arrays/objects: excluded from the type counts and sketches.
        std::int64_t nonScalarCount = 0;
        std::map<sbe::value::TypeTags, std::int64_t> typeCounts;
        NdvSketchBuilder ndv;
        McvSketchBuilder mcv;
    };

    const std::vector<FieldPath> _parsedPaths;
    const UUID _collectionUuid;
    const CollatorInterface* const _collator;
    const Date_t _collectedAt = Date_t::now();
    // Same order as '_parsedPaths'. A deque constructs elements in place without relocating.
    std::deque<FieldState> _fields;
    // The oversized-product warning is logged once per builder, not once per document.
    bool _loggedMemoryLimitExceeded = false;
};

/**
 * Collects the NDV of tuples over 2 to kMaxFieldStatsFields paths from the same document
 * observations and produces one CompoundFieldStatsDoc: n + 2 NDV sketches positionally keyed off
 * the canonically sorted paths (see NdvSketchBuilder). Documents with arrays along or objects at
 * any path are excluded from the sketches and counted only in the document count. Validates and
 * normalizes field paths before constructing the builder.
 */
class CompoundFieldStatsBuilder {
public:
    // A non-null collator must outlive the builder. nullptr selects binary comparison.
    CompoundFieldStatsBuilder(const std::vector<std::string>& fieldPaths,
                              const UUID& collectionUuid,
                              const CollatorInterface* collator);

    void accumulate(const BSONObj& document);

    CompoundFieldStatsDoc getStats() const;

private:
    const std::vector<FieldPath> _parsedPaths;
    const UUID _collectionUuid;
    const CollatorInterface* const _collator;
    const Date_t _collectedAt = Date_t::now();
    std::int64_t _documentCount = 0;
    // The oversized-product warning is logged once per builder, not once per document.
    bool _loggedMemoryLimitExceeded = false;
    NdvSketchBuilder _ndv;
};

/**
 * Serializes 'histogram', built from a sample of 'documents' documents drawn at 'sampleRate', into
 * the form stored in SingleFieldStatsDoc::histogram.
 */
HistogramStatistics makeHistogramStatistics(double documents,
                                            double sampleRate,
                                            const stats::CEHistogram& histogram);

}  // namespace mongo::ce
