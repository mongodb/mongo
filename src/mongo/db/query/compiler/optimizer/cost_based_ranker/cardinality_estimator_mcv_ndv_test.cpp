// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/json.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_estimator.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cardinality_estimator.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cbr_test_utils.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/unittest/unittest.h"

#include <memory>
#include <string>

namespace mongo::cost_based_ranker {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.coll");

// The collection holds 1000 documents now, while the statistics were collected over 200.
constexpr double kCollCard = 1000;
constexpr size_t kStatsTotalDocs = 200;

ce::SingleFieldStats makeStats() {
    // 'a': the value 7 in 90 documents, 8 in 30, null in 20 and missing in 10. The residual 50
    // documents hold 5 other distinct values (ndv 9 counts 7, 8, null and missing).
    ce::SingleFieldStats stats;
    stats.mcv.emplace(stats::SBEValue(stats::makeInt32Value(7)), ce::McvEntryStats{90, 0});
    stats.mcv.emplace(stats::SBEValue(stats::makeInt32Value(8)), ce::McvEntryStats{30, 0});
    stats.ndv = 9;
    stats.nullDocsNum = 20;
    stats.missingDocsNum = 10;
    stats.totalDocsNum = kStatsTotalDocs;
    stats.headDocsNum = 120;
    ASSERT_OK(stats.validate());
    return stats;
}

class McvNdvCETest : public unittest::Test {
protected:
    McvNdvCETest()
        : _collInfo(buildCollectionInfo({buildSimpleIndexEntry({"a"})}, makeCollStats(kCollCard))),
          _estimator(
              [](std::string_view path) -> std::shared_ptr<const ce::SingleFieldStats> {
                  if (path == "a" || path == "b") {
                      return std::make_shared<const ce::SingleFieldStats>(makeStats());
                  }
                  return nullptr;
              },
              nullptr) {}

    CEResult estimate(const QuerySolution& plan) {
        EstimateMap qsnEstimates;
        CardinalityEstimator estimator{_collInfo,
                                       nullptr /*samplingEstimator*/,
                                       qsnEstimates,
                                       QueryCBRCEModeEnum::kMcvNdvCE,
                                       _ifrContext,
                                       true,
                                       &_estimator};
        return estimator.estimatePlan(plan);
    }

    // Asserts that 'plan' estimates to 'docs' out of kStatsTotalDocs, scaled to kCollCard.
    void assertEstimate(const QuerySolution& plan, double docs) {
        const auto ceRes = estimate(plan);
        ASSERT_OK(ceRes.getStatus());
        ASSERT_APPROX_EQUAL(ceRes.getValue().toDouble(), docs / kStatsTotalDocs * kCollCard, 1e-6);
        ASSERT_EQ(ceRes.getValue().source(), EstimationSource::McvNdv);
    }

    CollectionInfo _collInfo;
    ce::FieldStatsEstimator _estimator;
    IncrementalFeatureRolloutContext _ifrContext;
};

TEST_F(McvNdvCETest, CollScanEquality) {
    assertEstimate(*makeCollScanPlan(parse(fromjson("{a: 7}"))), 90);
    // A value outside the MCV list gets its share of the residual: 50 over 5 values.
    assertEstimate(*makeCollScanPlan(parse(fromjson("{a: 42}"))), 10);
}

TEST_F(McvNdvCETest, CollScanInSumsItsValues) {
    assertEstimate(*makeCollScanPlan(parse(fromjson("{a: {$in: [7, 8, 42]}}"))), 130);
}

TEST_F(McvNdvCETest, CollScanNullMatchesNullAndMissing) {
    assertEstimate(*makeCollScanPlan(parse(fromjson("{a: null}"))), 30);
}

TEST_F(McvNdvCETest, CollScanConjunctionCombinesSelectivities) {
    const auto conj = estimate(*makeCollScanPlan(parse(fromjson("{a: 7, b: 8}"))));
    ASSERT_OK(conj.getStatus());
    ASSERT_EQ(conj.getValue().source(), EstimationSource::McvNdv);
    // Exponential backoff lies between the independent product and the most selective term.
    const double selA = 90.0 / kStatsTotalDocs;
    const double selB = 30.0 / kStatsTotalDocs;
    ASSERT_GTE(conj.getValue().toDouble(), selA * selB * kCollCard - 1e-6);
    ASSERT_LTE(conj.getValue().toDouble(), selB * kCollCard + 1e-6);
}

TEST_F(McvNdvCETest, IndexScanPointBounds) {
    assertEstimate(*makeIndexScanFetchPlan(kNss, makePointIntervalBounds(7.0, "a"), {"a"}), 90);
}

TEST_F(McvNdvCETest, IndexScanNullPointIsNullAndMissing) {
    BSONObj nullPoint = BSON("" << BSONNULL);
    IndexBounds bounds;
    bounds.fields.push_back(makePointInterval(nullPoint, "a"));
    assertEstimate(*makeIndexScanFetchPlan(kNss, std::move(bounds), {"a"}), 30);
}

TEST_F(McvNdvCETest, IndexScanWithFetchFilter) {
    const auto res = estimate(*makeIndexScanFetchPlan(
        kNss, makePointIntervalBounds(7.0, "a"), {"a"}, nullptr, parse(fromjson("{b: 8}"))));
    ASSERT_OK(res.getStatus());
    ASSERT_EQ(res.getValue().source(), EstimationSource::McvNdv);
    ASSERT_LTE(res.getValue().toDouble(), 90.0 / kStatsTotalDocs * kCollCard);
}

TEST_F(McvNdvCETest, UnsupportedShapesFallBackToMultiPlanning) {
    // The planner only selects mcvNdvCE for equalities with statistics; anything else is
    // reported as unsupported so planning falls back to the multi-planner rather than failing.
    auto range = estimate(*makeCollScanPlan(parse(fromjson("{a: {$gt: 7}}"))));
    ASSERT_EQ(range.getStatus().code(), ErrorCodes::UnsupportedCbrNode);

    auto noStats = estimate(*makeCollScanPlan(parse(fromjson("{c: 7}"))));
    ASSERT_EQ(noStats.getStatus().code(), ErrorCodes::UnsupportedCbrNode);

    auto rangeBounds = estimate(*makeIndexScanFetchPlan(
        kNss,
        makeRangeIntervalBounds(
            BSON("" << 1 << "" << 5), BoundInclusion::kIncludeBothStartAndEndKeys, "a"),
        {"a"}));
    ASSERT_EQ(rangeBounds.getStatus().code(), ErrorCodes::UnsupportedCbrNode);
}

TEST_F(McvNdvCETest, HashedIndexScanIsUnsupported) {
    // The bounds of a hashed index hold hashes, not field values, so they must not be looked up
    // in the MCV list. The point is the raw MCV value 7: the scan is rejected before any lookup.
    IndexEntry hashedIndex{BSON("a" << IndexNames::HASHED),
                           IndexType::INDEX_HASHED,
                           IndexConfig::kLatestIndexVersion,
                           false /*multikey*/,
                           {} /*multikeyPaths*/,
                           {} /*multikeyPathSet*/,
                           false /*sparse*/,
                           false /*unique*/,
                           CoreIndexInfo::Identifier("a_hashed"),
                           BSONObj() /*infoObj*/,
                           nullptr /*wildcardProjection*/};
    auto indexScan = std::make_unique<IndexScanNode>(kNss, std::move(hashedIndex));
    indexScan->bounds = makePointIntervalBounds(7.0, "a");
    QuerySolution plan;
    plan.setRoot(std::make_unique<FetchNode>(std::move(indexScan), kNss));

    ASSERT_EQ(estimate(plan).getStatus().code(), ErrorCodes::UnsupportedCbrNode);
}

TEST_F(McvNdvCETest, CollatedIndexScanIsUnsupported) {
    // The bounds of an index with a collation hold collation keys for strings, not field values,
    // so they must not be looked up in the MCV list. The scan is rejected before any lookup.
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    IndexEntry collatedIndex = buildSimpleIndexEntry({"a"});
    collatedIndex.collator = &collator;
    auto indexScan = std::make_unique<IndexScanNode>(kNss, std::move(collatedIndex));
    indexScan->bounds = makePointIntervalBounds(7.0, "a");
    QuerySolution plan;
    plan.setRoot(std::make_unique<FetchNode>(std::move(indexScan), kNss));

    ASSERT_EQ(estimate(plan).getStatus().code(), ErrorCodes::UnsupportedCbrNode);
}

}  // namespace
}  // namespace mongo::cost_based_ranker
