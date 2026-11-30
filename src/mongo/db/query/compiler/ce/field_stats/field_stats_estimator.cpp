// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_estimator.h"

#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/matcher/expression_leaf.h"
#include "mongo/db/matcher/expression_tree.h"

#include <algorithm>

namespace mongo::ce {

namespace {

using cost_based_ranker::EstimationSource;
using cost_based_ranker::SelectivityEstimate;
using cost_based_ranker::SelectivityType;

/**
 * Returns the estimated number of documents in 'stats' whose field equals 'value'.
 */
double estimateCardinalityEq(const SingleFieldStats& stats, sbe::value::TagValueView value) {
    // Null and missing values are counted separately in 'nullDocsNum' and 'missingDocsNum', not
    // in the MCV list. Missing must not reach the MCV lookup: comparing Nothing with any other
    // type has no result, and stats::compareValues uasserts on it.
    if (value.tag == sbe::value::TypeTags::Null) {
        return static_cast<double>(stats.nullDocsNum);
    }
    if (value.tag == sbe::value::TypeTags::Nothing) {
        return static_cast<double>(stats.missingDocsNum);
    }
    if (const auto* mcv = stats.findMcv(value.tag, value.value)) {
        return static_cast<double>(mcv->estFreq);
    }
    // The residual is the mass not covered by the MCV entries or the other specific counters.
    const double residual = std::max(0.0, stats.residualDocsNum());
    const double residualNdv = std::max(stats.residualNdv(), 1.0);
    return residual / residualNdv;
}

SelectivityEstimate makeSelectivity(double sel) {
    return SelectivityEstimate{SelectivityType{std::clamp(sel, 0.0, 1.0)},
                               EstimationSource::McvNdv};
}

}  // namespace

boost::optional<SelectivityEstimate> FieldStatsEstimator::tryEstimateSelectivityEq(
    std::string_view fieldPath, sbe::value::TagValueView value) const {
    // Object and array values are only counted in 'nonScalarDocsNum', which does not tell how
    // many documents hold a particular one. Undefined is not a value an equality matches by
    // value.
    if (sbe::value::isObject(value.tag) || sbe::value::isArray(value.tag) ||
        value.tag == sbe::value::TypeTags::bsonUndefined) {
        return boost::none;
    }
    // The statistics compare strings binarily; under a collator, values the statistics tell
    // apart may compare equal.
    if (_queryCollator && sbe::value::isStringOrSymbol(value.tag)) {
        return boost::none;
    }
    const auto statsPtr = _singleLoader(fieldPath);
    const auto* stats = statsPtr.get();
    // An array on the path also matches a scalar value equal to one of its elements, which the
    // counters cannot account for.
    if (!stats || stats->totalDocsNum == 0 || stats->nonScalarDocsNum > 0) {
        return boost::none;
    }

    return makeSelectivity(estimateCardinalityEq(*stats, value) /
                           static_cast<double>(stats->totalDocsNum));
}

boost::optional<SelectivityEstimate> FieldStatsEstimator::tryEstimateSelectivityMatchEq(
    std::string_view fieldPath, sbe::value::TagValueView value) const {
    auto sel = tryEstimateSelectivityEq(fieldPath, value);
    if (!sel || value.tag != sbe::value::TypeTags::Null) {
        return sel;
    }
    const auto missingSel = tryEstimateSelectivityEq(fieldPath, {sbe::value::TypeTags::Nothing, 0});
    if (!missingSel) {
        return boost::none;
    }
    return makeSelectivity(sel->toDouble() + missingSel->toDouble());
}

boost::optional<SelectivityEstimate> FieldStatsEstimator::tryEstimateSelectivity(
    const MatchExpression* leaf) const {
    switch (leaf->matchType()) {
        case MatchExpression::EQ: {
            const auto* eq = static_cast<const EqualityMatchExpression*>(leaf);
            return tryEstimateSelectivityMatchEq(eq->path(),
                                                 sbe::bson::convertToView(eq->getData()));
        }
        case MatchExpression::MATCH_IN: {
            const auto* in = static_cast<const InMatchExpression*>(leaf);
            if (in->hasRegex() || in->getEqualities().empty()) {
                return boost::none;
            }
            // The values of an $in are distinct, so their selectivities add up.
            double sum = 0.0;
            for (const auto& value : in->getEqualities()) {
                const auto sel =
                    tryEstimateSelectivityMatchEq(in->path(), sbe::bson::convertToView(value));
                if (!sel) {
                    return boost::none;
                }
                sum += sel->toDouble();
            }
            return makeSelectivity(sum);
        }
        default:
            return boost::none;
    }
}

bool FieldStatsEstimator::canEstimate(const MatchExpression* filter) const {
    if (filter->matchType() == MatchExpression::AND) {
        if (filter->numChildren() == 0) {
            return false;
        }
        for (size_t i = 0; i < filter->numChildren(); ++i) {
            if (!canEstimate(filter->getChild(i))) {
                return false;
            }
        }
        return true;
    }
    return tryEstimateSelectivity(filter).has_value();
}

}  // namespace mongo::ce
