// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_estimator.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_test_util.h"
#include "mongo/db/query/compiler/parsers/matcher/expression_parser.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/unittest/unittest.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mongo::ce {
namespace {

using cost_based_ranker::EstimationSource;

constexpr std::string_view kPath = "a";

// Builds field stats with all counters set and asserts that they pass SingleFieldStats::validate().
SingleFieldStats makeFieldStats(std::vector<std::pair<stats::SBEValue, McvEntryStats>> mcvEntries,
                                double ndv,
                                size_t nonScalarDocsNum,
                                size_t nullDocsNum,
                                size_t missingDocsNum,
                                size_t totalDocsNum,
                                size_t headDocsNum) {
    SingleFieldStats fieldStats{.mcv = mcvMap(std::move(mcvEntries)),
                                .ndv = ndv,
                                .nonScalarDocsNum = nonScalarDocsNum,
                                .nullDocsNum = nullDocsNum,
                                .missingDocsNum = missingDocsNum,
                                .totalDocsNum = totalDocsNum,
                                .headDocsNum = headDocsNum};
    ASSERT_OK(fieldStats.validate());
    return fieldStats;
}

// Builds field stats with no non-scalar, null, or missing documents.
SingleFieldStats makeFieldStats(std::vector<std::pair<stats::SBEValue, McvEntryStats>> mcvEntries,
                                double ndv,
                                size_t totalDocsNum,
                                size_t headDocsNum) {
    return makeFieldStats(std::move(mcvEntries), ndv, 0, 0, 0, totalDocsNum, headDocsNum);
}

// Returns the estimator whose loader serves 'stats'.
FieldStatsEstimator makeEstimatorFor(stdx::unordered_map<std::string, SingleFieldStats> stats,
                                     const CollatorInterface* collator = nullptr) {
    return FieldStatsEstimator{
        [stats =
             std::move(stats)](std::string_view path) -> std::shared_ptr<const SingleFieldStats> {
            const auto it = stats.find(std::string{path});
            return it == stats.end() ? nullptr
                                     : std::make_shared<const SingleFieldStats>(it->second);
        },
        collator};
}

// Builds an estimator holding 'fieldStats' as the statistics of the single field 'kPath'.
FieldStatsEstimator makeEstimator(SingleFieldStats fieldStats,
                                  const CollatorInterface* collator = nullptr) {
    stdx::unordered_map<std::string, SingleFieldStats> stats;
    stats.emplace(std::string{kPath}, std::move(fieldStats));
    return makeEstimatorFor(std::move(stats), collator);
}

// Returns the estimate for 'value' on 'kPath', scaled back to a document count over
// 'totalDocsNum'.
double estimateEqDocs(const FieldStatsEstimator& estimator,
                      std::pair<sbe::value::TypeTags, sbe::value::Value> value,
                      size_t totalDocsNum) {
    auto result = estimator.tryEstimateSelectivityEq(kPath, {value.first, value.second});
    ASSERT(result);
    ASSERT_EQ(result->source(), EstimationSource::McvNdv);
    return result->toDouble() * static_cast<double>(totalDocsNum);
}

/**
 * A parsed filter together with the BSON it was parsed from. The expression's leaves reference
 * elements of that BSON, so the BSON must outlive the expression; 'bson' is declared first so it
 * is destroyed last.
 */
struct ParsedFilter {
    const MatchExpression* get() const {
        return expr.get();
    }

    BSONObj bson;
    std::unique_ptr<MatchExpression> expr;
};

ParsedFilter parse(const char* json) {
    ParsedFilter parsed{fromjson(json), nullptr};
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    auto expr = MatchExpressionParser::parse(parsed.bson,
                                             expCtx,
                                             ExtensionsCallbackNoop(),
                                             MatchExpressionParser::kAllowAllSpecialFeatures);
    ASSERT_OK(expr);
    parsed.expr = std::move(expr.getValue());
    return parsed;
}

TEST(FieldStatsEstimatorTest, NoStatsForFieldReturnsNone) {
    // Statistics exist only for 'kPath': any other field yields no estimate.
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(7), McvEntryStats{90, 0}}}, 64, 200, 90));
    const auto [tag, val] = stats::makeInt32Value(7);
    ASSERT_FALSE(estimator.tryEstimateSelectivityEq("b", {tag, val}));
    ASSERT_FALSE(estimator.tryEstimateSelectivityEq("a.b", {tag, val}));
}

TEST(FieldStatsEstimatorTest, ObjectAndArrayValuesReturnNone) {
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(1), McvEntryStats{100, 0}}}, 2, 200, 100));
    const BSONObj object = BSON("" << BSON("x" << 1));
    ASSERT_FALSE(
        estimator.tryEstimateSelectivityEq(kPath, sbe::bson::convertToView(object.firstElement())));
    const BSONObj array = BSON("" << BSON_ARRAY(1 << 2));
    ASSERT_FALSE(
        estimator.tryEstimateSelectivityEq(kPath, sbe::bson::convertToView(array.firstElement())));
}

TEST(FieldStatsEstimatorTest, NonScalarDocsReturnNone) {
    // An array holding 1 also matches {a: 1}, which the counters cannot account for.
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(1), McvEntryStats{100, 0}}}, 2, 1, 0, 0, 200, 100));
    const auto [tag, val] = stats::makeInt32Value(1);
    ASSERT_FALSE(estimator.tryEstimateSelectivityEq(kPath, {tag, val}));
}

TEST(FieldStatsEstimatorTest, UndefinedAndEmptyCollectionReturnNone) {
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(1), McvEntryStats{100, 0}}}, 2, 200, 100));
    ASSERT_FALSE(
        estimator.tryEstimateSelectivityEq(kPath, {sbe::value::TypeTags::bsonUndefined, 0}));

    const auto empty = makeEstimator(makeFieldStats({}, 0, 0, 0));
    const auto [tag, val] = stats::makeInt32Value(1);
    ASSERT_FALSE(empty.tryEstimateSelectivityEq(kPath, {tag, val}));
}

TEST(FieldStatsEstimatorTest, CollatorLeavesNumericEstimatesUnchanged) {
    const CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);
    const auto estimator = makeEstimator(
        makeFieldStats({{intValue(7), McvEntryStats{90, 0}}}, 64, 200, 90), &collator);
    ASSERT_EQ(estimateEqDocs(estimator, stats::makeInt32Value(7), 200), 90.0);
}

TEST(FieldStatsEstimatorTest, EstimatesStringEqualityWithCollation) {
    const CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    const auto estimator = makeEstimator(
        makeFieldStats(
            {{stats::SBEValue{sbe::value::makeNewString("cba")}, McvEntryStats{2, 0}}}, 2, 3, 2),
        &collator);
    const auto query = BSON("" << "abc");
    const auto sel =
        estimator.tryEstimateSelectivityEq(kPath, sbe::bson::convertToView(query.firstElement()));
    ASSERT(sel);
    ASSERT_EQ(sel->toDouble(), 2.0 / 3.0);
}

TEST(FieldStatsEstimatorTest, HitIsSelectivityOfTotalDocs) {
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(7), McvEntryStats{90, 0}}}, 64, 200, 90));
    const auto [tag, val] = stats::makeInt32Value(7);
    const auto sel = estimator.tryEstimateSelectivityEq(kPath, {tag, val});
    ASSERT(sel);
    ASSERT_EQ(sel->toDouble(), 90.0 / 200.0);
    ASSERT_EQ(sel->source(), EstimationSource::McvNdv);
}

TEST(FieldStatsEstimatorTest, HitWithErrTermReturnsUpperEstimate) {
    // The guaranteed interval is [82, 90]; the estimate returns the upper bound.
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(7), McvEntryStats{90, 8}}}, 64, 200, 82));
    ASSERT_EQ(estimateEqDocs(estimator, stats::makeInt32Value(7), 200), 90.0);
}

TEST(FieldStatsEstimatorTest, CrossTypeNumericHit) {
    // BSON numeric equality: an Int64 predicate finds the Int32 entry for the same number.
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(7), McvEntryStats{3, 0}}}, 3, 5, 3));
    ASSERT_APPROX_EQUAL(estimateEqDocs(estimator, stats::makeInt64Value(7), 5), 3.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, MCVMissSpreadsResidualOverRemainingNdv) {
    // Ten exact entries (err 0) with lower bounds summing to headDocsNum 98; totalDocsNum 105
    // leaves a residual of 7, spread over residual ndv 15 - 10 = 5.
    std::vector<std::pair<stats::SBEValue, McvEntryStats>> entries;
    for (int32_t i = 1; i <= 9; ++i) {
        entries.emplace_back(intValue(i), McvEntryStats{10, 0});
    }
    entries.emplace_back(intValue(10), McvEntryStats{8, 0});
    const auto estimator = makeEstimator(makeFieldStats(std::move(entries), 15, 105, 98));
    ASSERT_APPROX_EQUAL(estimateEqDocs(estimator, stats::makeInt32Value(42), 105), 7.0 / 5.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, MissResidualExcludesSpecificCounters) {
    // Of 100 documents, 40 are covered by the MCV entry and 20 + 10 = 30 are null or missing:
    // the residual is 30. The ndv of 5 counts the MCV entry, null, and missing, so the residual
    // is spread over 5 - 1 - 2 = 2 distinct values.
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(1), McvEntryStats{40, 0}}}, 5, 0, 20, 10, 100, 40));
    ASSERT_APPROX_EQUAL(estimateEqDocs(estimator, stats::makeInt32Value(42), 100), 15.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, MissDenominatorClampedToOne) {
    // ndv equals the 3 entries, so no distinct value remains outside the list: the
    // denominator clamps to 1 and the estimate is the whole residual.
    std::vector<std::pair<stats::SBEValue, McvEntryStats>> entries;
    for (int32_t i = 1; i <= 3; ++i) {
        entries.emplace_back(intValue(i), McvEntryStats{2, 0});
    }
    const auto estimator = makeEstimator(makeFieldStats(std::move(entries), 3, 10, 6));
    ASSERT_APPROX_EQUAL(estimateEqDocs(estimator, stats::makeInt32Value(42), 10), 4.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, EmptyMcvListTreatsEveryValueAsMiss) {
    // With no entries the residual is the whole input, spread over max(ndv, 1) values.
    const auto estimator = makeEstimator(makeFieldStats({}, 25, 50, 0));
    ASSERT_APPROX_EQUAL(estimateEqDocs(estimator, stats::makeInt32Value(7), 50), 2.0, 1e-9);
    const auto zeroNdv = makeEstimator(makeFieldStats({}, 0, 50, 0));
    ASSERT_APPROX_EQUAL(estimateEqDocs(zeroNdv, stats::makeInt32Value(7), 50), 50.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, MissingValueEstimatesAsMissingDocsNum) {
    // A missing value estimates as 'missingDocsNum' (5). It must not reach the MCV lookup: the
    // list is non-empty, and comparing missing (Nothing) with an int32 value uasserts.
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(1), McvEntryStats{50, 0}}}, 10, 0, 30, 5, 200, 50));
    ASSERT_APPROX_EQUAL(
        estimateEqDocs(estimator, {sbe::value::TypeTags::Nothing, 0}, 200), 5.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, NullValueEstimatesAsNullDocsNum) {
    // Nulls are estimated from the special counter 'nullDocsNum' (30), not as a share
    // of the residual or from the MCV list.
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(1), McvEntryStats{50, 0}}}, 10, 0, 30, 5, 200, 50));
    ASSERT_APPROX_EQUAL(estimateEqDocs(estimator, stats::makeNullValue(), 200), 30.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, MatchEqNullAddsMissing) {
    // A match-language {a: null} matches null (30) and missing (5).
    const auto estimator =
        makeEstimator(makeFieldStats({{intValue(1), McvEntryStats{50, 0}}}, 10, 0, 30, 5, 200, 50));
    const auto [tag, val] = stats::makeNullValue();
    const auto sel = estimator.tryEstimateSelectivityMatchEq(kPath, {tag, val});
    ASSERT(sel);
    ASSERT_APPROX_EQUAL(sel->toDouble(), 35.0 / 200.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, EstimatesEqualityLeaves) {
    const auto estimator = makeEstimator(
        makeFieldStats({{intValue(1), McvEntryStats{50, 0}}, {intValue(2), McvEntryStats{20, 0}}},
                       10,
                       0,
                       30,
                       5,
                       200,
                       70));

    auto eq = parse("{a: 1}");
    auto sel = estimator.tryEstimateSelectivity(eq.get());
    ASSERT(sel);
    ASSERT_APPROX_EQUAL(sel->toDouble(), 50.0 / 200.0, 1e-9);

    // $in sums its values: 50 + 20 + (null 30 + missing 5).
    auto in = parse("{a: {$in: [1, 2, null]}}");
    sel = estimator.tryEstimateSelectivity(in.get());
    ASSERT(sel);
    ASSERT_APPROX_EQUAL(sel->toDouble(), 105.0 / 200.0, 1e-9);

    auto eqNull = parse("{a: null}");
    sel = estimator.tryEstimateSelectivity(eqNull.get());
    ASSERT(sel);
    ASSERT_APPROX_EQUAL(sel->toDouble(), 35.0 / 200.0, 1e-9);
}

TEST(FieldStatsEstimatorTest, CanEstimateOnlyEqualitiesWithStats) {
    stdx::unordered_map<std::string, SingleFieldStats> stats;
    stats.emplace("a", makeFieldStats({{intValue(1), McvEntryStats{50, 0}}}, 10, 200, 50));
    stats.emplace("b", makeFieldStats({{intValue(1), McvEntryStats{50, 0}}}, 10, 200, 50));
    stats.emplace("arr",
                  makeFieldStats({{intValue(1), McvEntryStats{50, 0}}}, 10, 1, 0, 0, 200, 50));
    const auto estimator = makeEstimatorFor(std::move(stats));

    for (const char* accepted : {"{a: 1}",
                                 "{a: null}",
                                 "{a: {$in: [1, 2]}}",
                                 "{a: 1, b: 2}",
                                 "{$and: [{a: 1}, {$and: [{b: {$in: [3, 4]}}]}]}"}) {
        ASSERT_TRUE(estimator.canEstimate(parse(accepted).get())) << accepted;
    }
    for (const char* rejected : {"{}",
                                 "{a: {$gt: 1}}",
                                 "{a: 1, b: {$gt: 1}}",
                                 "{a: 1, c: 1}",
                                 "{arr: 1}",
                                 "{$or: [{a: 1}, {b: 1}]}",
                                 "{a: {$ne: 1}}",
                                 "{a: {$in: [1, /x/]}}",
                                 "{a: {$in: [1, [2]]}}",
                                 "{a: {x: 1}}",
                                 "{a: {$elemMatch: {$eq: 1}}}",
                                 "{$expr: {$eq: ['$a', 1]}}"}) {
        ASSERT_FALSE(estimator.canEstimate(parse(rejected).get())) << rejected;
    }
}

}  // namespace
}  // namespace mongo::ce
