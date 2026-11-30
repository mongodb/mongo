// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/matcher/expression.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/util/assert_util.h"

#include <memory>
#include <string_view>
#include <utility>

#include <boost/optional.hpp>

namespace mongo::ce {

/**
 * Cardinality estimator for sargable predicates, based on single-field statistics.
 */
class FieldStatsEstimator {
public:
    FieldStatsEstimator(SingleFieldStatsLoader singleLoader, const CollatorInterface* queryCollator)
        : _singleLoader(std::move(singleLoader)), _queryCollator(queryCollator) {
        tassert(13817402,
                "FieldStatsEstimator requires a field statistics loader",
                static_cast<bool>(_singleLoader));
    }

    /**
     * Estimates the fraction of documents whose field 'fieldPath' equals 'value', where null and
     * missing are distinct values. Returns boost::none if there are no usable statistics for
     * 'fieldPath', or if the statistics cannot answer for 'value':
     * - the field holds arrays or objects in some documents ('nonScalarDocsNum' > 0), since an
     *   array would also match a scalar value;
     * - 'value' is an object, an array, or undefined;
     * - 'value' is a string or symbol and the query has a collator, since the statistics are
     *   collected with binary comparison.
     *
     * A null value estimates as 'nullDocsNum' and a missing value as 'missingDocsNum'. A value
     * monitored by the MCV list estimates as its 'estFreq'. A value not monitored estimates as the
     * residual mass (SingleFieldStats::residualDocsNum()) spread evenly over the distinct values
     * the MCV entries do not cover (SingleFieldStats::residualNdv()).
     */
    boost::optional<cost_based_ranker::SelectivityEstimate> tryEstimateSelectivityEq(
        std::string_view fieldPath, sbe::value::TagValueView value) const;

    /**
     * Like tryEstimateSelectivityEq(), with the semantics of a match-language equality: a null
     * value matches both null and missing.
     */
    boost::optional<cost_based_ranker::SelectivityEstimate> tryEstimateSelectivityMatchEq(
        std::string_view fieldPath, sbe::value::TagValueView value) const;

    /**
     * Estimates an equality leaf: an EQ, or a MATCH_IN whose values are all equalities (no
     * regexes). A MATCH_IN estimates as the sum over its values. Returns boost::none for any
     * other expression, or if any value cannot be estimated.
     */
    boost::optional<cost_based_ranker::SelectivityEstimate> tryEstimateSelectivity(
        const MatchExpression* leaf) const;

    /**
     * Returns true if this estimator can estimate the whole of 'filter': 'filter' is an equality
     * leaf accepted by tryEstimateSelectivity(), or an AND whose children all are such
     * filters, recursively. An empty AND is not accepted. Loads the statistics of every path.
     */
    bool canEstimate(const MatchExpression* filter) const;

private:
    SingleFieldStatsLoader _singleLoader;
    const CollatorInterface* _queryCollator;
};

}  // namespace mongo::ce
