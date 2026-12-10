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
#include "mongo/db/query/util/path_tree.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mongo::ce {

/**
 * Collects independent per-field statistics (basic counters, type counts, one NDV sketch and one
 * MCV sketch) from the same document observations, and produces one SingleFieldStatsDoc per
 * path. Documents with arrays along or objects at a path are excluded from that field's type
 * counts, NDV and MCV.
 */
class SingleFieldStatsBuilder {
public:
    /**
     * A non-null collator must outlive the builder. nullptr selects binary comparison.
     * The required path tree, including prefixes, counts toward maxFieldPaths. Required paths
     * are always collected.
     */
    SingleFieldStatsBuilder(const std::vector<FieldPath>& requiredFieldPaths,
                            const UUID& collectionUuid,
                            const CollatorInterface* collator,
                            size_t maxMcvCountersPerField,
                            size_t maxFieldPaths = 0);

    void accumulate(const BSONObj& document);

    /** Returns one document per path. */
    std::vector<SingleFieldStatsDoc> getStats() const;

    /** Returns the path of each document of getStats(), in the same order. */
    std::vector<std::string> getFieldPaths() const;

private:
    struct FieldState {
        FieldState(const CollatorInterface* collator, size_t maxMcvCountersPerField)
            : ndv(1, collator), mcv(1, collator, maxMcvCountersPerField) {}

        void observe(const BSONElement& element);

        std::int64_t trueCount = 0;
        std::int64_t falseCount = 0;
        std::int64_t nanCount = 0;
        // Documents whose value at the path is an empty array; also counted in nonScalarCount.
        std::int64_t emptyArrayCount = 0;
        // Arrays/objects: excluded from the type counts and sketches.
        std::int64_t nonScalarCount = 0;
        stats::TypeCounts typeCounts;
        NdvSketchBuilder ndv;
        McvSketchBuilder mcv;
    };

    struct PathState {
        std::unique_ptr<FieldState> field;
        // Descendants are never visited inside an array, so they are non-scalar there too.
        std::int64_t arrayCount = 0;
        std::int64_t lastSeenDocument = 0;
    };
    using PathNode = PathTreeNode<std::unique_ptr<PathState>>;

    void observeObject(PathNode& parent, const BSONObj& object);

    SingleFieldStatsDoc makeStatsDoc(std::string path,
                                     const FieldState& field,
                                     std::int64_t arraysAlongPathCount) const;

    // Returns the node for a new path under 'parent', or nullptr if its name is not a valid path
    // segment. A path first seen as an array gets a tombstone, a node without state, so it is never
    // tracked and nothing is discovered under it.
    PathNode* discoverChild(PathNode& parent, const BSONElement& element);

    const UUID _collectionUuid;
    const CollatorInterface* const _collator;
    const size_t _maxMcvCountersPerField;
    size_t _remainingAdditionalPaths;
    const Date_t _collectedAt = Date_t::now();
    std::int64_t _documentCount = 0;
    std::unique_ptr<PathNode> _root = std::make_unique<PathNode>();
};

/**
 * Collects the NDV of tuples over 2 to kMaxFieldStatsFields paths from the same document
 * observations and produces one CompoundFieldStatsDoc: n + 2 NDV sketches positionally keyed off
 * the canonically sorted paths (see NdvSketchBuilder). Documents with arrays along or objects at
 * any path are excluded from the sketches and counted only in the document count. Validates the
 * number of paths and normalizes them before constructing the builder.
 */
class CompoundFieldStatsBuilder {
public:
    // A non-null collator must outlive the builder. nullptr selects binary comparison.
    CompoundFieldStatsBuilder(std::vector<FieldPath> fieldPaths,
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

/** Collects one compound statistics document per path tuple from the same observations. */
class CompoundFieldStatsBatchBuilder {
public:
    // A non-null collator must outlive the builder. nullptr selects binary comparison.
    CompoundFieldStatsBatchBuilder(std::vector<std::vector<FieldPath>> pathTuples,
                                   const UUID& collectionUuid,
                                   const CollatorInterface* collator);

    void accumulate(const BSONObj& document);

    std::vector<CompoundFieldStatsDoc> getStats() const;

private:
    std::vector<CompoundFieldStatsBuilder> _builders;
};

/**
 * Serializes 'histogram', built from a sample of 'documents' documents drawn at 'sampleRate', into
 * the form stored in SingleFieldStatsDoc::histogram.
 */
HistogramStatistics makeHistogramStatistics(double documents,
                                            double sampleRate,
                                            const stats::CEHistogram& histogram);

}  // namespace mongo::ce
