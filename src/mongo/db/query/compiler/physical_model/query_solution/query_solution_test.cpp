// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"

#include "mongo/base/checked_cast.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/index_names.h"
#include "mongo/db/matcher/expression_geo.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_parser.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_policies.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/index_bounds_builder.h"
#include "mongo/db/query/compiler/optimizer/join/join_predicate.h"
#include "mongo/db/query/compiler/parsers/matcher/expression_parser.h"
#include "mongo/db/query/compiler/physical_model/interval/interval.h"
#include "mongo/db/query/compiler/physical_model/query_solution/eof_node_type.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution_test_util.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/planner_wildcard_helpers.h"
#include "mongo/db/query/query_test_service_context.h"
#include "mongo/db/query/wildcard_test_utils.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/stdx/type_traits.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <memory>
#include <ostream>
#include <set>
#include <utility>

#include <boost/none.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

/**
 * Output stream operator for FieldAvailability values is required by ASSERT_ macros in tests.
 */
std::ostream& operator<<(std::ostream& os, FieldAvailability value) {
    switch (value) {
        case FieldAvailability::kNotProvided:
            return os << "NotProvided";
        case FieldAvailability::kHashedValueProvided:
            return os << "HashedValueProvided";
        case FieldAvailability::kFullyProvided:
            return os << "FullyProvided";
    }
    MONGO_UNREACHABLE;
}

/**
 * Output stream operator for ProvidedSortSet instances is required by ASSERT_ macros in tests.
 */
std::ostream& operator<<(std::ostream& os, const ProvidedSortSet& value) {
    return os << value.debugString();
}

/**
 * Equality operator for ProvidedSortSet instances is required by ASSERT_EQ macros in tests.
 * This operator uses 'BSONObj::woCompare()' method for comparing base sort patterns.
 */
bool operator==(const ProvidedSortSet& lhs, const ProvidedSortSet& rhs) {
    return (lhs.getIgnoredFields() == rhs.getIgnoredFields() &&
            lhs.getBaseSortPattern().woCompare(rhs.getBaseSortPattern()) == 0);
}

/**
 * Non-equality operator for ProvidedSortSet instances is required by ASSERT_NE macros in tests.
 * This operator uses 'BSONObj::woCompare()' method for comparing base sort patterns.
 */
bool operator!=(const ProvidedSortSet& lhs, const ProvidedSortSet& rhs) {
    return !(lhs == rhs);
}

}  // namespace mongo

namespace {
using namespace std::literals::string_view_literals;

using namespace mongo;

void assertNamespaceVectorsAreEqual(const std::vector<NamespaceStringOrUUID>& secondaryNssVector,
                                    const std::vector<NamespaceStringOrUUID>& expectedNssVector) {
    ASSERT_EQ(secondaryNssVector.size(), expectedNssVector.size());

    // Use multisets to perform a comparison that ignores order.
    std::multiset<NamespaceString> secondaryNssMultiset;
    std::multiset<NamespaceString> expectedNssMultiset;

    for (size_t i = 0; i < secondaryNssVector.size(); ++i) {
        ASSERT(secondaryNssVector[i].isNamespaceString());
        secondaryNssMultiset.emplace(secondaryNssVector[i].nss());

        ASSERT(expectedNssVector[i].isNamespaceString());
        expectedNssMultiset.emplace(expectedNssVector[i].nss());
    }

    ASSERT_EQ(secondaryNssMultiset, expectedNssMultiset);
}

TEST(QuerySolutionTest, IndexScanBatchingDefaultsToDisabled) {
    const auto nss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode scan{nss, buildSimpleIndexEntry(BSON("a" << 1))};
    ASSERT_FALSE(scan.allowBatching);
}

TEST(QuerySolutionTest, BatchedIndexScanFetchEligibilityDefaultsToFalse) {
    QuerySolution solution;
    ASSERT_FALSE(solution.eligibleForBatchedIndexScanFetch);
}

TEST(QuerySolutionTest, FetchClonePreservesBatchingHint) {
    const auto nss = NamespaceString::createNamespaceString_forTest("db.main");
    auto child = std::make_unique<IndexScanNode>(nss, buildSimpleIndexEntry(BSON("a" << 1)));
    FetchNode fetch{std::move(child), nss};
    ASSERT_EQ(fetch.batchingHint, FetchNode::BatchingHint::kDisallow);
    for (auto hint :
         {FetchNode::BatchingHint::kDisallow, FetchNode::BatchingHint::kAllowBatching}) {
        fetch.batchingHint = hint;
        auto clone = fetch.clone();
        ASSERT_EQ(clone->getType(), STAGE_FETCH);
        ASSERT_EQ(static_cast<const FetchNode&>(*clone).batchingHint, hint);
    }
}

TEST(QuerySolutionTest, BatchedFetchProvidesFetchedFields) {
    const auto nss = NamespaceString::createNamespaceString_forTest("db.main");
    auto child = std::make_unique<IndexScanNode>(nss, buildSimpleIndexEntry(BSON("a" << 1)));
    FetchNode fetch{std::move(child), nss, FetchNode::BatchingHint::kAllowBatching};
    fetch.computeProperties();

    ASSERT_TRUE(fetch.fetched());
    ASSERT_EQ(fetch.getFieldAvailability("a"), FieldAvailability::kFullyProvided);
    ASSERT_EQ(fetch.getFieldAvailability("b"), FieldAvailability::kFullyProvided);
}

TEST(QuerySolutionTest, BatchingHintDoesNotChangeFetchStageNameOrHash) {
    const auto nss = NamespaceString::createNamespaceString_forTest("db.main");
    auto child = std::make_unique<IndexScanNode>(nss, buildSimpleIndexEntry(BSON("a" << 1)));
    FetchNode orderedFetch{child->clone(), nss};
    FetchNode batchedFetch{std::move(child), nss, FetchNode::BatchingHint::kAllowBatching};

    ASSERT_EQ(nodeStageTypeToString(&orderedFetch), "FETCH"sv);
    ASSERT_EQ(nodeStageTypeToString(&batchedFetch), "FETCH"sv);
    ASSERT_EQ(nodeStageTypeToString(&batchedFetch, true), "FETCH"sv);
    ASSERT_EQ(orderedFetch.toString().find("FETCH\n"), 0u);
    ASSERT_EQ(batchedFetch.toString().find("FETCH\n"), 0u);
    ASSERT_EQ(absl::Hash<QuerySolutionNode>{}(orderedFetch),
              absl::Hash<QuerySolutionNode>{}(batchedFetch));
}

TEST(QuerySolutionTest, OnlyOrderedFetchPreservesProvidedSorts) {
    const auto nss = NamespaceString::createNamespaceString_forTest("db.main");
    auto scan =
        std::make_unique<IndexScanNode>(nss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));
    scan->bounds.isSimpleRange = true;
    scan->bounds.startKey = BSON("a" << 1 << "b" << 1);
    scan->bounds.endKey = BSON("a" << 1 << "b" << 2);
    FetchNode batchedFetch{scan->clone(), nss, FetchNode::BatchingHint::kAllowBatching};
    FetchNode fetch{std::move(scan), nss};
    fetch.computeProperties();
    batchedFetch.computeProperties();

    ASSERT_EQ(fetch.providedSorts(), ProvidedSortSet(BSON("b" << 1), {"a"}));
    ASSERT_EQ(batchedFetch.children[0]->providedSorts(), fetch.providedSorts());
    ASSERT_EQ(batchedFetch.providedSorts(), kEmptySet);
    ASSERT_EQ(batchedFetch.clone()->providedSorts(), kEmptySet);
}

TEST(QuerySolutionTest, OnlyOrderedFetchPreservesDiskLocOrder) {
    const auto nss = NamespaceString::createNamespaceString_forTest("db.main");
    auto scan = std::make_unique<IndexScanNode>(nss, buildSimpleIndexEntry(BSON("a" << 1)));
    scan->bounds.isSimpleRange = true;
    scan->bounds.startKey = BSON("a" << 1);
    scan->bounds.endKey = BSON("a" << 1);
    FetchNode batchedFetch{scan->clone(), nss, FetchNode::BatchingHint::kAllowBatching};
    FetchNode fetch{std::move(scan), nss};
    fetch.computeProperties();
    batchedFetch.computeProperties();

    ASSERT_TRUE(fetch.sortedByDiskLoc());
    ASSERT_TRUE(batchedFetch.children[0]->sortedByDiskLoc());
    ASSERT_FALSE(batchedFetch.sortedByDiskLoc());
    ASSERT_FALSE(batchedFetch.clone()->sortedByDiskLoc());
}

// Index: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Min: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Max: {a: 1, b: 1, c: 1, d: 1, e: 1}
TEST(QuerySolutionTest, SimpleRangeAllEqual) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1))};
    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    node.bounds.endKey = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    node.computeProperties();

    // Expected sort orders
    ASSERT_EQ(node.providedSorts(), ProvidedSortSet(BSONObj(), {"a", "b", "c", "d", "e"}));

    ASSERT(node.providedSorts().contains(
        BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << -1 << "c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << -1 << "b" << -1)));
    ASSERT(node.providedSorts().contains(BSON("d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("b" << 1 << "c" << 1 << "e" << 1 << "d" << -1)));
    ASSERT(node.providedSorts().contains(BSON("c" << -1 << "b" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("b" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("e" << 1)));
}

// Index: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Min: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Max: {a: 2, b: 2, c: 2, d: 2, e: 2}
TEST(QuerySolutionTest, SimpleRangeNoneEqual) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1))};
    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    node.bounds.endKey = BSON("a" << 2 << "b" << 2 << "c" << 2 << "d" << 2 << "e" << 2);
    node.computeProperties();

    // Expected sort orders
    ASSERT_EQ(node.providedSorts(),
              ProvidedSortSet(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1), {}));
    ASSERT(node.providedSorts().contains(
        BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("b" << 1)));
}

// Index: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Min: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Max: {a: 1, b: 1, c: 2, d: 2, e: 2}
TEST(QuerySolutionTest, SimpleRangeSomeEqual) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1))};
    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    node.bounds.endKey = BSON("a" << 1 << "b" << 1 << "c" << 2 << "d" << 2 << "e" << 2);
    node.computeProperties();

    // Expected sort orders
    ASSERT_EQ(node.providedSorts(),
              ProvidedSortSet(BSON("c" << 1 << "d" << 1 << "e" << 1), {"a", "b"}));

    ASSERT(node.providedSorts().contains(
        BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
    ASSERT(node.providedSorts().contains(BSON("b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1)));
}

// Index: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Intervals: a: [1,1], b: [1,1], c: [1,1], d: [1,1], e: [1,1]
TEST(QuerySolutionTest, IntervalListAllPoints) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1))};

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(c);

    OrderedIntervalList d{};
    d.name = "d";
    d.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(d);

    OrderedIntervalList e{};
    e.name = "e";
    e.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(e);

    node.computeProperties();

    // Expected internal state of 'ProvidedSortSet'.
    ASSERT_EQ(node.providedSorts(), ProvidedSortSet(BSONObj(), {"a", "b", "c", "d", "e"}));

    // Expected sort orders.
    ASSERT(node.providedSorts().contains(
        BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << -1 << "b" << 1 << "c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
    ASSERT(node.providedSorts().contains(BSON("b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("d" << 1 << "e" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("b" << 1 << "d" << 1 << "a" << 1)));

    // Verify that the order of equality fields is irrelvant.
    ASSERT(node.providedSorts().contains(BSON("a" << -1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("b" << -1 << "d" << -1 << "a" << -1)));
    ASSERT(node.providedSorts().contains(BSON("d" << 1 << "e" << -1)));
    ASSERT(node.providedSorts().contains(BSON("b" << 1 << "c" << -1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << -1)));
}


// Index: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Intervals: a: [1,2], b: [1,2], c: [1,2], d: [1,2], e: [1,2]
TEST(QuerySolutionTest, IntervalListNoPoints) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1))};

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    OrderedIntervalList d{};
    d.name = "d";
    d.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(d);

    OrderedIntervalList e{};
    e.name = "e";
    e.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(e);

    node.computeProperties();

    // Expected sort orders
    ASSERT_EQ(node.providedSorts(),
              ProvidedSortSet(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1), {}));

    ASSERT(node.providedSorts().contains(
        BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
}

// Index: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Intervals: a: [1,1], b: [1,1], c: [1,2], d: [1,2], e: [1,2]
TEST(QuerySolutionTest, IntervalListSomePoints) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1))};

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    OrderedIntervalList d{};
    d.name = "d";
    d.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(d);

    OrderedIntervalList e{};
    e.name = "e";
    e.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(e);

    node.computeProperties();

    // Expected sort orders
    ASSERT_EQ(node.providedSorts(),
              ProvidedSortSet(BSON("c" << 1 << "d" << 1 << "e" << 1), {"a", "b"}));

    ASSERT(node.providedSorts().contains(
        BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
    ASSERT(node.providedSorts().contains(BSON("b" << 1 << "c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1 << "d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "c" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "c" << 1 << "d" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << -1 << "c" << 1 << "d" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("c" << 1 << "b" << -1 << "d" << 1 << "a" << 1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("a" << 1 << "d" << 1)));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesFieldsContainingStrings) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys));
    bounds.fields.push_back(oilA);

    OrderedIntervalList oilB{};
    oilB.name = "b";
    oilB.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << false << "" << true), BoundInclusion::kIncludeBothStartAndEndKeys));
    bounds.fields.push_back(oilB);

    OrderedIntervalList oilC{};
    oilC.name = "c";
    oilC.intervals.push_back(
        IndexBoundsBuilder::makeRangeInterval(BSON("" << "a"
                                                      << ""
                                                      << "b"),
                                              BoundInclusion::kIncludeBothStartAndEndKeys));
    bounds.fields.push_back(oilC);

    OrderedIntervalList oilD{};
    oilD.name = "d";
    oilD.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << BSON("foo" << 1) << "" << BSON("foo" << 2)),
        BoundInclusion::kIncludeBothStartAndEndKeys));
    bounds.fields.push_back(oilD);

    OrderedIntervalList oilE{};
    oilE.name = "e";
    oilE.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << BSON_ARRAY(1 << 2 << 3) << "" << BSON_ARRAY(2 << 3 << 4)),
        BoundInclusion::kIncludeBothStartAndEndKeys));
    bounds.fields.push_back(oilE);

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 3U);
    ASSERT_FALSE(fields.count("a"));
    ASSERT_FALSE(fields.count("b"));
    ASSERT_TRUE(fields.count("c"));
    ASSERT_TRUE(fields.count("d"));
    ASSERT_TRUE(fields.count("e"));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesStringsFromNonPointBounds) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = BSON("a" << 1 << "b" << 2 << "c" << 3 << "d" << 4 << "e" << 5);
    bounds.endKey = BSON("a" << 1 << "b" << 2 << "c" << 3 << "d" << 5 << "e" << 5);
    bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 1U);
    ASSERT_FALSE(fields.count("a"));
    ASSERT_FALSE(fields.count("b"));
    ASSERT_FALSE(fields.count("c"));
    ASSERT_FALSE(fields.count("d"));
    ASSERT_TRUE(fields.count("e"));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesStringsFromStringTypePointBounds) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = fromjson("{'a': 1, 'b': 'a', 'c': 3, 'd': 4, 'e': 5}");
    bounds.endKey = bounds.startKey;
    bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 4U);
    ASSERT_FALSE(fields.count("a"));
    ASSERT_TRUE(fields.count("b"));
    ASSERT_TRUE(fields.count("c"));
    ASSERT_TRUE(fields.count("d"));
    ASSERT_TRUE(fields.count("e"));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesStringsFromArrayTypeBounds) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = fromjson("{'a': 1, 'b': [1,2], 'c': 3, 'd': 4, 'e': 5}");
    bounds.endKey = bounds.startKey;
    bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 4U);
    ASSERT_FALSE(fields.count("a"));
    ASSERT_TRUE(fields.count("b"));
    ASSERT_TRUE(fields.count("c"));
    ASSERT_TRUE(fields.count("d"));
    ASSERT_TRUE(fields.count("e"));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesStringsFromObjectTypeBounds) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = fromjson("{'a': 1, 'b': {'foo': 2}, 'c': 3, 'd': 4, 'e': 5}");
    bounds.endKey = bounds.startKey;
    bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 4U);
    ASSERT_FALSE(fields.count("a"));
    ASSERT_TRUE(fields.count("b"));
    ASSERT_TRUE(fields.count("c"));
    ASSERT_TRUE(fields.count("d"));
    ASSERT_TRUE(fields.count("e"));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesStringsWithExclusiveBounds) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1 << "b" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = fromjson("{'a': 1, 'b': 1}");
    bounds.endKey = fromjson("{'a': 2, 'b': 2}");
    bounds.boundInclusion = BoundInclusion::kExcludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 1U);
    ASSERT_FALSE(fields.count("a"));
    ASSERT_TRUE(fields.count("b"));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesStringsWithExclusiveBoundsOnBoundary) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1 << "b" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = fromjson("{'a': 1, 'b': 1}");
    bounds.endKey = fromjson("{'a': '', 'b': 1}");
    bounds.boundInclusion = BoundInclusion::kExcludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 2U);
    ASSERT_TRUE(fields.count("a"));
    ASSERT_TRUE(fields.count("b"));
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesNoStringsWithEmptyExclusiveBounds) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = fromjson("{'a': 1}");
    bounds.endKey = fromjson("{'a': ''}");
    bounds.boundInclusion = BoundInclusion::kExcludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 0U);
}

TEST(QuerySolutionTest, GetFieldsWithStringBoundsIdentifiesStringsWithInclusiveBounds) {
    IndexBounds bounds;
    BSONObj keyPattern = BSON("a" << 1);
    bounds.isSimpleRange = true;
    bounds.startKey = fromjson("{'a': 1}");
    bounds.endKey = fromjson("{'a': ''}");
    bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;

    auto fields = IndexScanNode::getFieldsWithStringBounds(bounds, keyPattern);
    ASSERT_EQUALS(fields.size(), 1U);
    ASSERT_TRUE(fields.count("a"));
}

TEST(QuerySolutionTest, IndexScanNodeRemovesNonMatchingCollatedFieldsFromSortsOnSimpleBounds) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.queryCollator = &queryCollator;

    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 1);
    node.bounds.endKey = BSON("a" << 2 << "b" << 1);
    node.bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;

    node.computeProperties();

    auto sorts = node.providedSorts();
    ASSERT_EQ(sorts, ProvidedSortSet(BSON("a" << 1), {}));
    ASSERT_TRUE(sorts.contains(BSON("a" << 1)));
}

TEST(QuerySolutionTest, IndexScanNodeGetFieldsWithStringBoundsCorrectlyHandlesEndKeyInclusive) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.queryCollator = &queryCollator;

    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 1);
    node.bounds.endKey = BSON("a" << 1 << "b"
                                  << "");
    node.bounds.boundInclusion = BoundInclusion::kIncludeStartKeyOnly;
    node.computeProperties();

    auto sorts = node.providedSorts();
    ASSERT_EQ(sorts, ProvidedSortSet(BSON("b" << 1), {"a"}));

    ASSERT_TRUE(sorts.contains(BSON("a" << 1)));
    ASSERT_TRUE(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT_TRUE(sorts.contains(BSON("b" << 1)));

    node.bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;
    node.computeProperties();

    sorts = node.providedSorts();
    ASSERT_EQ(sorts, ProvidedSortSet(BSONObj(), {"a"}));

    ASSERT_TRUE(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1)));
}

// Index: {a: 1}
// Bounds: [MINKEY, MAXKEY]
TEST(QuerySolutionTest, IndexScanNodeRemovesCollatedFieldsFromSortsIfCollationDifferent) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilA);

    node.computeProperties();

    auto sorts = node.providedSorts();
    ASSERT_EQ(sorts, kEmptySet);
    ASSERT_FALSE(sorts.contains(BSON("a" << 1)));
}

TEST(QuerySolutionTest, IndexScanNodeDoesNotRemoveCollatedFieldsFromSortsIfCollationMatches) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilA);

    node.computeProperties();

    auto sorts = node.providedSorts();
    ASSERT_EQ(sorts, ProvidedSortSet(BSON("a" << 1), {}));

    ASSERT_TRUE(sorts.contains(BSON("a" << 1)));
}

// Index: {a: 1, b: "hashed", c: 1}
// Bounds: a: [1, 1], b: [MINKEY, MAXKEY], c: [1, 2]
TEST(QuerySolutionTest, HashedIndexScanNodeTruncatesSort) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss,
                       buildSimpleIndexEntry(BSON("a" << 1 << "b"
                                                      << "hashed"
                                                      << "c" << 1))};
    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // The hashed field cannot be part of the provided sort and forces the rest of the sort to be
    // truncated.
    ASSERT_EQ(sorts, ProvidedSortSet(BSONObj(), {"a"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1 << "c" << 1)));
}

// Index: {a: 1, b: "hashed", c: 1}
// Bounds: a: [1, 1], b: [MINKEY, MAXKEY], c: [1, 1]
TEST(QuerySolutionTest, HashedIndexScanNodeTruncatesSortUnlessFollowedByEquality) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss,
                       buildSimpleIndexEntry(BSON("a" << 1 << "b"
                                                      << "hashed"
                                                      << "c" << 1))};
    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(c);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // The hashed field cannot be part of the provided sort and forces the rest of the sort to be
    // truncated except for following equalities.
    ASSERT_EQ(sorts, ProvidedSortSet(BSONObj(), {"a", "c"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1)));
    ASSERT(sorts.contains(BSON("c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(sorts.contains(BSON("a" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1 << "c" << 1)));
}

// Index: {a: 1, b: "hashed", c: 1}
// Bounds: a: [1, 1], b: [1, 1], c: [MINKEY, MAXKEY]
TEST(QuerySolutionTest, HashedIndexScanNodeDoesNotTruncateSortWhenEquality) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss,
                       buildSimpleIndexEntry(BSON("a" << 1 << "b"
                                                      << "hashed"
                                                      << "c" << 1))};
    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // The hashed field can be part of the sort when its bounds are a point interval (equality). It
    // does not cause truncation in this case.
    ASSERT_EQ(sorts, ProvidedSortSet(BSON("c" << 1), {"a", "b"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT(sorts.contains(BSON("b" << 1)));
    ASSERT(sorts.contains(BSON("c" << 1)));
    ASSERT(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(sorts.contains(BSON("a" << 1 << "c" << 1)));
    ASSERT(sorts.contains(BSON("b" << 1 << "c" << 1)));
}

// Index: {a: 1, b: "hashed", c: 1}
// Bounds: a: [1, 1], b: ["p", "p"], c: [MINKEY, MAXKEY]
TEST(QuerySolutionTest, HashedIndexScanNodeDoesTruncatesSortWhenCollationDoesntMatch) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss,
                       buildSimpleIndexEntry(BSON("a" << 1 << "b"
                                                      << "hashed"
                                                      << "c" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kToLowerString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << "p")));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // The hashed field cannot be part of the sort when its bounds are a point interval (equality)
    // that is affected by collation and the query and index collation do not match. It forces the
    // rest of the sort to be truncated.
    ASSERT_EQ(sorts, ProvidedSortSet(BSONObj(), {"a"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1 << "c" << 1)));
}

// Index: {a: 1, b: "hashed", c: 1}
// Bounds: a: [1, 1], b: ["a", "b"], c: [MINKEY, MAXKEY]
TEST(QuerySolutionTest,
     HashedIndexScanNodeDoesTruncatesSortWhenCollationDoesntMatchWithRangeQuery) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss,
                       buildSimpleIndexEntry(BSON("a" << 1 << "b"
                                                      << "hashed"
                                                      << "c" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kToLowerString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(
        IndexBoundsBuilder::makeRangeInterval(BSON("" << "a"
                                                      << ""
                                                      << "b"),
                                              BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // The hashed field cannot be part of the sort when its bounds are a range interval that is
    // affected by collation and the query and index collation do not match. It forces the rest of
    // the sort to be truncated.
    ASSERT_EQ(sorts, ProvidedSortSet(BSONObj(), {"a"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1 << "c" << 1)));
}

// Expanded wildcard index: {a: 1, b.$**: 1, c: 1}
// Bounds: a: [1, 1], $_path: ["b", "b"], b: [1, 2], c: [2, 3]
TEST(QuerySolutionTest, WildcardIndexSupportsSortWhenIndexOnlyNeedsToLookAtOnePath) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");

    mongo::wildcard_planning::WildcardIndexEntryMock wildcardIndex{
        BSON("a" << 1 << "b.$**" << 1 << "c" << 1), BSONObj{}, {}};

    // The following setup mimics a query that queries against fields "a", "b.d", and "c". This
    // matches the bounds we generate for those fields below. However, only pass "b.d" as 'fields'
    // here, because we only want to consider the expanded index with that field plugged in.
    std::set<std::string> fields{"b.d"};
    std::vector<IndexEntry> expandedIndexes{};
    mongo::wildcard_planning::expandWildcardIndexEntry(
        *wildcardIndex.indexEntry, fields, &expandedIndexes);

    ASSERT_EQ(expandedIndexes.size(), 1);
    IndexScanNode node{mainNss, expandedIndexes.at(0)};

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b.d";
    b.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));

    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 2 << "" << 3), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    std::vector<interval_evaluation_tree::Builder> ietBuilders;
    mongo::wildcard_planning::finalizeWildcardIndexScanConfiguration(&node, &ietBuilders);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // When the wildcard path is only on one point, it can provide a sort on the wildcard field
    // (b.d). "$_path" is a reserved key used for describing the wildcard path. It appears here in
    // fields with equality bounds.
    ASSERT_EQ(sorts,
              ProvidedSortSet(BSON("b.d" << 1 << "c" << 1), {"a", "$_path"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT(sorts.contains(BSON("b.d" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("c" << 1)));
    ASSERT(sorts.contains(BSON("a" << 1 << "b.d" << 1)));
    ASSERT(sorts.contains(BSON("b.d" << 1 << "c" << 1)));
    ASSERT(sorts.contains(BSON("a" << 1 << "b.d" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "c" << 1)));
}

// Index: {a: 1, b.$**: 1, c: 1}
// Bounds: a: [1, 1], b: [MINKEY, MAXKEY], c: [2, 3]
TEST(QuerySolutionTest, WildcardIndexDoesNotSupportSortWhenIndexNeedsToLookAtMultiplePaths) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");

    // The following setup mimics a query that queries against fields "a", "b", and "c". This
    // matches the bounds we generate for those fields below. However, only pass "b" as 'fields'
    // here, because we only want to consider the expanded index with that field plugged in.
    mongo::wildcard_planning::WildcardIndexEntryMock wildcardIndex{
        BSON("a" << 1 << "b.$**" << 1 << "c" << 1), BSONObj{}, {}};
    std::set<std::string> fields{"b"};
    std::vector<IndexEntry> expandedIndexes{};
    mongo::wildcard_planning::expandWildcardIndexEntry(
        *wildcardIndex.indexEntry, fields, &expandedIndexes);

    ASSERT_EQ(expandedIndexes.size(), 1);
    IndexScanNode node{mainNss, expandedIndexes.at(0)};

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 2 << "" << 3), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    std::vector<interval_evaluation_tree::Builder> ietBuilders;
    mongo::wildcard_planning::finalizeWildcardIndexScanConfiguration(&node, &ietBuilders);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // When the wildcard path is a union, it cannot provide a sort on any wildcard field.
    ASSERT_EQ(sorts, ProvidedSortSet(BSONObj(), {"a"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b.d" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "c" << 1)));
}

// Index: {a: 1, b.$**: 1, c: 1}
// Bounds: a: [1, 1], b: ["p", "p"], c: [2, 3]
TEST(QuerySolutionTest, WildcardIndexDoesNotSupportSortWhenCollationDoesntMatch) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");

    // The following setup mimics a query that queries against fields "a", "b.d", and "c". This
    // matches the bounds we generate for those fields below.  However, only pass "b.d" as 'fields'
    // here, because we only want to consider the expanded index with that field plugged in.
    mongo::wildcard_planning::WildcardIndexEntryMock wildcardIndex{
        BSON("a" << 1 << "b.$**" << 1 << "c" << 1), BSONObj{}, {}};
    std::set<std::string> fields{"b.d"};
    std::vector<IndexEntry> expandedIndexes{};
    mongo::wildcard_planning::expandWildcardIndexEntry(
        *wildcardIndex.indexEntry, fields, &expandedIndexes);

    ASSERT_EQ(expandedIndexes.size(), 1);
    IndexScanNode node{mainNss, expandedIndexes.at(0)};

    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kToLowerString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b.d";
    b.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << "p")));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 2 << "" << 3), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);


    std::vector<interval_evaluation_tree::Builder> ietBuilders;
    mongo::wildcard_planning::finalizeWildcardIndexScanConfiguration(&node, &ietBuilders);

    node.computeProperties();

    // When the wildcard path is only on one point, but the wildcard field matches string values
    // and the query and indxex collation differ, then the index cannot provide a sort on the
    // wildcard field (b.d). It does not cause truncation because the bounds for b.d are a point.
    auto sorts = node.providedSorts();
    ASSERT_EQ(sorts, ProvidedSortSet(BSON("c" << 1), {"a"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b.d" << 1)));
    ASSERT(sorts.contains(BSON("c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b.d" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b.d" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b.d" << 1 << "c" << 1)));
    ASSERT(sorts.contains(BSON("a" << 1 << "c" << 1)));
}

// Index: {a: 1, b.$**: 1, c: 1}
// Bounds: a: [1, 1], b: ["a", "b"], c: [2, 3]
TEST(QuerySolutionTest, WildcardIndexDoesNotSupportSortWhenCollationDoesntMatchWithRangeQuery) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");

    // The following setup mimics a query that queries against fields "a", "b.d", and "c". This
    // matches the bounds we generate for those fields below. However, only pass "b.d" as 'fields'
    // here, because we only want to consider the expanded index with that field plugged in.
    mongo::wildcard_planning::WildcardIndexEntryMock wildcardIndex{
        BSON("a" << 1 << "b.$**" << 1 << "c" << 1), BSONObj{}, {}};
    std::set<std::string> fields{"b.d"};
    std::vector<IndexEntry> expandedIndexes{};
    mongo::wildcard_planning::expandWildcardIndexEntry(
        *wildcardIndex.indexEntry, fields, &expandedIndexes);

    ASSERT_EQ(expandedIndexes.size(), 1);
    IndexScanNode node{mainNss, expandedIndexes.at(0)};

    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kToLowerString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b.d";
    b.intervals.push_back(
        IndexBoundsBuilder::makeRangeInterval(BSON("" << "a"
                                                      << ""
                                                      << "b"),
                                              BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 2 << "" << 3), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    std::vector<interval_evaluation_tree::Builder> ietBuilders;
    mongo::wildcard_planning::finalizeWildcardIndexScanConfiguration(&node, &ietBuilders);

    node.computeProperties();
    auto sorts = node.providedSorts();

    // When the wildcard path is only on one point, but the wildcard field matches string values
    // and the query and indxex collation differ, then the index cannot provide a sort on the
    // wildcard field (b.d). It also causes truncation because the bounds for b.d are a range.
    ASSERT_EQ(sorts, ProvidedSortSet(BSONObj(), {"a"} /* equality fields */));
    ASSERT(sorts.contains(BSON("a" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b.d" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b.d" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("b.d" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "b.d" << 1 << "c" << 1)));
    ASSERT_FALSE(sorts.contains(BSON("a" << 1 << "c" << 1)));
}

// Index: {a: 1, b: 1, c: 1, d: 1, e: 1}
// Intervals: a: [1,1], b: ['p','p'], c: [1,2], d: [MinKey, MaxKey], e: [1,2]
TEST(QuerySolutionTest, CompoundIndexWithNonMatchingCollationFiltersAllSortsWithCollatedField) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");

    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.queryCollator = &queryCollator;

    node.index =
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1 << "e" << 1));

    OrderedIntervalList a{};
    a.name = "a";
    a.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
    node.bounds.fields.push_back(a);

    OrderedIntervalList b{};
    b.name = "b";
    b.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << "p")));
    node.bounds.fields.push_back(b);

    OrderedIntervalList c{};
    c.name = "c";
    c.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(c);

    OrderedIntervalList d{};
    d.name = "d";
    d.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(d);

    OrderedIntervalList e{};
    e.name = "e";
    e.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(e);

    node.computeProperties();

    // Expected sort orders
    ASSERT_EQ(node.providedSorts(), ProvidedSortSet(BSON("c" << 1), {"a"}));

    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "c" << 1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("a" << 1 << "c" << 1 << "d" << 1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("a" << 1 << "c" << 1 << "e" << 1)));
}

// Index: {a : 1}
// Bounds: [{}, {}]
TEST(QuerySolutionTest, IndexScanNodeWithNonMatchingCollationFiltersObjectField) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << BSON("foo" << 1) << "" << BSON("foo" << 2)),
        BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilA);

    node.computeProperties();

    ASSERT_EQ(node.providedSorts(), kEmptySet);
}

// Index: {a : 1}
// Bounds: [[], []]
TEST(QuerySolutionTest, IndexScanNodeWithNonMatchingCollationFiltersArrayField) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(
        IndexBoundsBuilder::makeRangeInterval(BSON("" << BSON_ARRAY(1) << "" << BSON_ARRAY(2)),
                                              BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilA);

    node.computeProperties();

    ASSERT_EQ(node.providedSorts(), kEmptySet);
}

TEST(QuerySolutionTest, WithNonMatchingCollatorAndNoEqualityPrefixSortsAreNotDuplicated) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1))};
    CollatorInterfaceMock queryCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.queryCollator = &queryCollator;

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilA);

    OrderedIntervalList oilB{};
    oilB.name = "b";
    oilB.intervals.push_back(
        IndexBoundsBuilder::makeRangeInterval(BSON("" << "a"
                                                      << ""
                                                      << "b"),
                                              BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilB);
    node.computeProperties();

    // Expected sort orders
    ASSERT_EQ(node.providedSorts(), ProvidedSortSet(BSON("a" << 1), {}));
    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
}

TEST(QuerySolutionTest, IndexScanNodeHasFieldIncludesStringFieldWhenNoCollator) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1))};

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(
        IndexBoundsBuilder::makeRangeInterval(BSON("" << "str"
                                                      << ""
                                                      << "str"),
                                              BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilA);

    OrderedIntervalList oilB{};
    oilB.name = "b";
    oilB.intervals.push_back(IndexBoundsBuilder::allValues());
    node.bounds.fields.push_back(oilB);

    ASSERT_TRUE(node.hasField("a"));
    ASSERT_TRUE(node.hasField("b"));
}

TEST(QuerySolutionTest, IndexScanNodeHasFieldIncludesSimpleBoundsStringFieldWhenNoCollator) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1))};

    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 2);
    node.bounds.endKey = BSON("a" << 2 << "b" << 1);
    node.bounds.boundInclusion = BoundInclusion::kIncludeStartKeyOnly;

    ASSERT_TRUE(node.hasField("a"));
    ASSERT_TRUE(node.hasField("b"));
}

TEST(QuerySolutionTest, IndexScanNodeHasFieldExcludesStringFieldWhenIndexHasCollator) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1))};
    CollatorInterfaceMock indexCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.index.collator = &indexCollator;

    OrderedIntervalList oilA{};
    oilA.name = "a";
    oilA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    node.bounds.fields.push_back(oilA);

    OrderedIntervalList oilB{};
    oilB.name = "b";
    oilB.intervals.push_back(
        IndexBoundsBuilder::makeRangeInterval(BSON("" << "bar"
                                                      << ""
                                                      << "foo"),
                                              BoundInclusion::kIncludeStartKeyOnly));
    node.bounds.fields.push_back(oilB);

    ASSERT_TRUE(node.hasField("a"));
    ASSERT_FALSE(node.hasField("b"));
}

TEST(QuerySolutionTest, IndexScanNodeHasFieldExcludesSimpleBoundsStringFieldWhenIndexHasCollator) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1))};
    CollatorInterfaceMock indexCollator(CollatorInterfaceMock::MockType::kReverseString);
    node.index.collator = &indexCollator;

    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 2);
    node.bounds.endKey = BSON("a" << 2 << "b" << 1);
    node.bounds.boundInclusion = BoundInclusion::kIncludeStartKeyOnly;

    ASSERT_TRUE(node.hasField("a"));
    ASSERT_FALSE(node.hasField("b"));
}

auto createMatchExprAndProjection(const BSONObj& query, const BSONObj& projObj) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    StatusWithMatchExpression queryMatchExpr = MatchExpressionParser::parse(query, expCtx);
    ASSERT(queryMatchExpr.isOK());
    projection_ast::Projection res = projection_ast::parseAndAnalyze(
        expCtx, projObj, queryMatchExpr.getValue().get(), query, ProjectionPolicies{});
    return std::make_pair(std::move(queryMatchExpr.getValue()), std::move(res));
}

TEST(QuerySolutionTest, InclusionProjectionPreservesSort) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");

    auto index = buildSimpleIndexEntry(BSON("a" << 1));
    auto node = std::make_unique<IndexScanNode>(mainNss, index);

    BSONObj projection = BSON("a" << 1);
    BSONObj match;

    auto matchExprAndProjection = createMatchExprAndProjection(match, projection);

    ProjectionNodeDefault proj{
        std::move(node), matchExprAndProjection.first.get(), matchExprAndProjection.second};
    proj.computeProperties();

    ASSERT_EQ(proj.providedSorts(), ProvidedSortSet(BSON("a" << 1), {}));
    ASSERT(proj.providedSorts().contains(BSON("a" << 1)));
}

TEST(QuerySolutionTest, ExclusionProjectionDoesNotPreserveSort) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto index = buildSimpleIndexEntry(BSON("a" << 1));
    auto node = std::make_unique<IndexScanNode>(mainNss, index);

    BSONObj projection = BSON("a" << 0);
    BSONObj match;

    auto matchExprAndProjection = createMatchExprAndProjection(match, projection);

    ProjectionNodeDefault proj{
        std::move(node), matchExprAndProjection.first.get(), matchExprAndProjection.second};
    proj.computeProperties();

    ASSERT_EQ(proj.providedSorts(), kEmptySet);
    ASSERT(!proj.providedSorts().contains(BSON("a" << 1)));
}

TEST(QuerySolutionTest, InclusionProjectionTruncatesSort) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto node =
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));

    BSONObj projection = BSON("a" << 1);
    BSONObj match;

    auto matchExprAndProjection = createMatchExprAndProjection(match, projection);

    ProjectionNodeDefault proj{
        std::move(node), matchExprAndProjection.first.get(), matchExprAndProjection.second};
    proj.computeProperties();

    ASSERT_EQ(proj.providedSorts(), ProvidedSortSet(BSON("a" << 1), {}));
    ASSERT(proj.providedSorts().contains(BSON("a" << 1)));
}

TEST(QuerySolutionTest, ExclusionProjectionTruncatesSort) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto node =
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));

    BSONObj projection = BSON("b" << 0);
    BSONObj match;

    auto matchExprAndProjection = createMatchExprAndProjection(match, projection);

    ProjectionNodeDefault proj{
        std::move(node), matchExprAndProjection.first.get(), matchExprAndProjection.second};
    proj.computeProperties();

    ASSERT_EQ(proj.providedSorts(), ProvidedSortSet(BSON("a" << 1), {}));
    ASSERT(proj.providedSorts().contains(BSON("a" << 1)));
    ASSERT_FALSE(proj.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
}

TEST(QuerySolutionTest, NonMultikeyIndexWithoutPathLevelInfoCanCoverItsFields) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto node = std::make_unique<IndexScanNode>(
        mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b.c.d" << 1)));
    node->index.multikey = false;
    node->index.multikeyPaths = MultikeyPaths{};
    ASSERT_TRUE(node->hasField("a"));
    ASSERT_TRUE(node->hasField("b.c.d"));
    ASSERT_FALSE(node->hasField("b.c"));
    ASSERT_FALSE(node->hasField("b"));
    ASSERT_FALSE(node->hasField("e"));
}

TEST(QuerySolutionTest, NonMultikeyIndexWithPathLevelInfoCanCoverItsFields) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto node = std::make_unique<IndexScanNode>(
        mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b.c.d" << 1)));
    node->index.multikey = false;
    node->index.multikeyPaths = MultikeyPaths{{}, {}};
    ASSERT_TRUE(node->hasField("a"));
    ASSERT_TRUE(node->hasField("b.c.d"));
    ASSERT_FALSE(node->hasField("b.c"));
    ASSERT_FALSE(node->hasField("b"));
    ASSERT_FALSE(node->hasField("e"));
}

TEST(QuerySolutionTest, MultikeyIndexWithoutPathLevelInfoCannotCoverAnyFields) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto node = std::make_unique<IndexScanNode>(
        mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b.c.d" << 1)));
    node->index.multikey = true;
    node->index.multikeyPaths = MultikeyPaths{};
    ASSERT_FALSE(node->hasField("a"));
    ASSERT_FALSE(node->hasField("b.c.d"));
    ASSERT_FALSE(node->hasField("b.c"));
    ASSERT_FALSE(node->hasField("b"));
    ASSERT_FALSE(node->hasField("e"));
}

TEST(QuerySolutionTest, MultikeyIndexWithPathLevelInfoCanCoverNonMultikeyFields) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto node = std::make_unique<IndexScanNode>(
        mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1)));

    // Add metadata indicating that "b" is multikey.
    node->index.multikey = true;
    node->index.multikeyPaths = MultikeyPaths{{}, {0U}, {}};

    ASSERT_TRUE(node->hasField("a"));
    ASSERT_FALSE(node->hasField("b"));
    ASSERT_FALSE(node->hasField("b.c"));
    ASSERT_TRUE(node->hasField("c"));
}

TEST(QuerySolutionTest, MultikeyIndexCannotCoverFieldWithAnyMultikeyPathComponent) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto node = std::make_unique<IndexScanNode>(
        mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b.c.d" << 1 << "e" << 1)));

    // Add metadata indicating that "b.c" is multikey.
    node->index.multikey = true;
    node->index.multikeyPaths = MultikeyPaths{{}, {1U}, {}};

    ASSERT_TRUE(node->hasField("a"));
    ASSERT_FALSE(node->hasField("b"));
    ASSERT_FALSE(node->hasField("b.c"));
    ASSERT_FALSE(node->hasField("b.c.d"));
    ASSERT_TRUE(node->hasField("e"));
}

TEST(QuerySolutionTest, MultikeyIndexWithoutPathLevelInfoCannotProvideAnySorts) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c" << 1))};
    node.index.multikey = true;

    {
        OrderedIntervalList oil{};
        oil.name = "a";
        oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
        node.bounds.fields.push_back(oil);
    }

    for (auto&& name : {"b"sv, "c"sv}) {
        OrderedIntervalList oil{};
        oil.name = std::string{name};
        oil.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
            BSON("" << 1 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
        node.bounds.fields.push_back(oil);
    }

    node.computeProperties();
    ASSERT_EQ(node.providedSorts(), kEmptySet);
}

// Index: {a: 1, b: 1, 'c.z': 1, d: 1, e: 1}
// Intervals: a: [1,1], b: [1,1], 'c.z': [1,1], d: [1, 1], e: [1,2]
// Multikeys: ['b', 'c.z']
TEST(QuerySolutionTest, SimpleRangeWithEqualIgnoresFieldWithMultikeyComponent) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c.z" << 1 << "d" << 1 << "e" << 1))};
    node.bounds.isSimpleRange = true;
    node.bounds.startKey = BSON("a" << 1 << "b" << 1 << "c.z" << 1 << "d" << 1 << "e" << 1);
    node.bounds.endKey = BSON("a" << 1 << "b" << 1 << "c.z" << 1 << "d" << 1 << "e" << 2);

    // Add metadata indicating that 'b', 'c.z' is multikey.
    node.index.multikey = true;
    node.index.multikeyPaths = MultikeyPaths{{}, {1U}, {1U}, {}, {}};

    node.computeProperties();

    ASSERT_EQ(node.providedSorts(), ProvidedSortSet(BSON("e" << 1), {"a", "d"}));

    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
    ASSERT(node.providedSorts().contains(BSON("d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "d" << -1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("e" << 1)));

    // Cannot provide sorts that include a multikey field.
    ASSERT_FALSE(node.providedSorts().contains(BSON("a" << 1 << "b" << -1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("a" << 1 << "c.z" << 1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("c.z" << 1)));
}

TEST(QuerySolutionTest, MultikeyFieldsEmptyWhenIndexIsNotMultikey) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a.b" << 1 << "c.d" << 1))};
    node.index.multikey = false;
    node.index.multikeyPaths = MultikeyPaths{};
    node.computeProperties();
    ASSERT(node.multikeyFields.empty());
}

TEST(QuerySolutionTest, MultikeyFieldsEmptyWhenIndexHasNoMultikeynessMetadata) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("a.b" << 1 << "c.d" << 1))};
    node.index.multikey = true;
    node.index.multikeyPaths = MultikeyPaths{};
    node.computeProperties();
    ASSERT(node.multikeyFields.empty());
}

TEST(QuerySolutionTest, MultikeyFieldsChosenCorrectlyWhenIndexHasPathLevelMultikeyMetadata) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss,
                       buildSimpleIndexEntry(BSON("a.b" << 1 << "c.d" << 1 << "e.f" << 1))};
    node.index.multikey = true;
    node.index.multikeyPaths = MultikeyPaths{{0U}, {}, {0U, 1U}};
    node.computeProperties();
    ASSERT_EQ(node.multikeyFields.size(), 2U);
    ASSERT(node.multikeyFields.count("a.b"));
    ASSERT(node.multikeyFields.count("e.f"));
}

TEST(QuerySolutionTest, NonSimpleRangeAllEqualExcludesFieldWithMultikeyComponent) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{
        mainNss,
        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c.z" << 1 << "d" << 1 << "e" << 1))};
    // Add metadata indicating that "c.z" is multikey.
    node.index.multikey = true;
    node.index.multikeyPaths = MultikeyPaths{{}, {}, {1U}, {}, {}};

    for (auto&& name : {"a"sv, "b"sv, "c.z"sv, "d"sv, "e"sv}) {
        OrderedIntervalList oil{};
        oil.name = std::string{name};
        oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
        node.bounds.fields.push_back(oil);
    }

    node.computeProperties();
    ASSERT_EQ(node.providedSorts(), ProvidedSortSet(BSONObj(), {"a", "b", "d", "e"}));

    ASSERT(node.providedSorts().contains(BSON("a" << 1 << "b" << 1)));
    ASSERT(node.providedSorts().contains(BSON("a" << 1)));
    ASSERT(node.providedSorts().contains(BSON("d" << 1 << "e" << 1)));
    ASSERT(node.providedSorts().contains(BSON("e" << 1)));
    ASSERT_FALSE(node.providedSorts().contains(BSON("a" << 1 << "b" << 1 << "c.z" << 1)));
}

TEST(QuerySolutionTest, SharedPrefixMultikeyNonMinMaxBoundsDoesNotProvideAnySorts) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    IndexScanNode node{mainNss, buildSimpleIndexEntry(BSON("c.x" << 1 << "c.z" << 1))};

    node.index.multikey = true;
    node.index.multikeyPaths = MultikeyPaths{{1U}, {1U}};

    {
        OrderedIntervalList oil{};
        oil.name = "c.x";
        oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
        node.bounds.fields.push_back(oil);
    }
    {
        OrderedIntervalList oil{};
        oil.name = "c.z";
        oil.intervals.push_back(IndexBoundsBuilder::allValues());
        node.bounds.fields.push_back(oil);
    }

    node.computeProperties();
    ASSERT_EQ(node.providedSorts(), kEmptySet);
}

TEST(QuerySolutionTest, NodeIdsAssignedInPostOrderFashionStartingFromOne) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");

    // Construct a QuerySolution consisting of a root node with two children.
    std::vector<std::unique_ptr<QuerySolutionNode>> children;
    children.push_back(
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1))));
    children.push_back(
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("b" << 1))));
    auto orNode = std::make_unique<OrNode>();
    orNode->addChildren(std::move(children));

    // Before being added to the QuerySolution, all the nodes should have a nodeId of zero, which
    // means that an id has not yet been assigned.
    ASSERT_EQ(orNode->nodeId(), 0u);
    ASSERT_EQ(orNode->children[0]->nodeId(), 0u);
    ASSERT_EQ(orNode->children[1]->nodeId(), 0u);

    auto querySolution = std::make_unique<QuerySolution>();
    querySolution->setRoot(std::move(orNode));
    auto root = querySolution->root();

    // Since ids are assigned according to a post-order traversal, the root node should have id 3,
    // the left child should have id 1, and the right child should have id 2.
    ASSERT_EQ(root->nodeId(), 3);
    ASSERT_EQ(root->children[0]->nodeId(), 1);
    ASSERT_EQ(root->children[1]->nodeId(), 2);
}

TEST(QuerySolutionTest, GroupNodeWithIndexScan) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto scanNode = std::make_unique<IndexScanNode>(
        expCtx->getNamespaceString(), buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));
    scanNode->bounds.isSimpleRange = true;
    scanNode->bounds.startKey = BSON("a" << 1 << "b" << 1);
    scanNode->bounds.endKey = BSON("a" << 1 << "b" << 1);
    GroupNode node(
        std::move(scanNode),
        boost::intrusive_ptr<ExpressionConstant>(new ExpressionConstant(expCtx.get(), Value(0))),
        {},
        false,
        false,
        false);
    node.computeProperties();

    ASSERT_EQ(node.fetched(), true);
    ASSERT_EQ(node.sortedByDiskLoc(), false);
    ASSERT_EQ(node.providedSorts(), kEmptySet);

    ASSERT_EQ(node.getFieldAvailability("any_field"), FieldAvailability::kNotProvided);

    ASSERT_STRING_CONTAINS(node.toString(), "GROUP");
}

std::unique_ptr<GroupNode> makeGroupNodeForToStringTest(
    ExpressionContext* expCtx, boost::intrusive_ptr<Expression> groupByExpression) {
    auto scanNode = std::make_unique<IndexScanNode>(
        expCtx->getNamespaceString(), buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));
    scanNode->bounds.isSimpleRange = true;
    scanNode->bounds.startKey = BSON("a" << 1 << "b" << 1);
    scanNode->bounds.endKey = BSON("a" << 1 << "b" << 1);
    auto sumAcc = AccumulationStatement::parseAccumulationStatement(
        expCtx, BSON("sum" << BSON("$sum" << "$a")).firstElement(), expCtx->variablesParseState);
    auto cntAcc = AccumulationStatement::parseAccumulationStatement(
        expCtx, BSON("cnt" << BSON("$sum" << 1)).firstElement(), expCtx->variablesParseState);
    std::vector<AccumulationStatement> accs;
    accs.push_back(std::move(sumAcc));
    accs.push_back(std::move(cntAcc));
    auto node = std::make_unique<GroupNode>(
        std::move(scanNode), groupByExpression, std::move(accs), false, false, false);
    node->computeProperties();
    return node;
}

TEST(QuerySolutionTest, GroupNodeToString) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto groupByExpression = Expression::parseObject(
        expCtx.get(), BSON("a" << "$a" << "b" << "$b"), expCtx->variablesParseState);
    auto node = makeGroupNodeForToStringTest(expCtx.get(), groupByExpression);

    ASSERT_EQ(node->toString(),
              R"gold(GROUP
---key = {a: "$a", b: "$b"}
---accs = [{sum: {$sum: "$a"}}, {cnt: {$sum: {$const: 1}}}]
---doingMerge = 0
---willBeMerged = 0
---shouldProduceBson = 0
---nodeId = 0
---fetched = 1
---sortedByDiskLoc = 0
---providedSorts = {baseSortPattern: {}, ignoredFields: []}
---Child:
------IXSCAN
---------ns = test.dummy
---------indexName = test_foo
---------keyPattern = { a: 1, b: 1 }
---------direction = 1
---------bounds = [{ a: 1, b: 1 }, { a: 1, b: 1 })
---------nodeId = 0
---------fetched = 0
---------sortedByDiskLoc = 1
---------providedSorts = {baseSortPattern: {}, ignoredFields: [a, b]}
)gold");
}

TEST(QuerySolutionTest, GroupNodeToStringWithSingleFieldKey) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto groupByExpression =
        Expression::parseObject(expCtx.get(), BSON("a" << "$a"), expCtx->variablesParseState);
    auto node = makeGroupNodeForToStringTest(expCtx.get(), groupByExpression);

    ASSERT_EQ(node->toString(),
              R"gold(GROUP
---key = {a: "$a"}
---accs = [{sum: {$sum: "$a"}}, {cnt: {$sum: {$const: 1}}}]
---doingMerge = 0
---willBeMerged = 0
---shouldProduceBson = 0
---nodeId = 0
---fetched = 1
---sortedByDiskLoc = 0
---providedSorts = {baseSortPattern: {}, ignoredFields: []}
---Child:
------IXSCAN
---------ns = test.dummy
---------indexName = test_foo
---------keyPattern = { a: 1, b: 1 }
---------direction = 1
---------bounds = [{ a: 1, b: 1 }, { a: 1, b: 1 })
---------nodeId = 0
---------fetched = 0
---------sortedByDiskLoc = 1
---------providedSorts = {baseSortPattern: {}, ignoredFields: [a, b]}
)gold");
}

TEST(QuerySolutionTest, GroupNodeToStringWithNestedDocumentKey) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto groupByExpression = Expression::parseObject(
        expCtx.get(), BSON("x" << BSON("y" << "$a")), expCtx->variablesParseState);
    auto node = makeGroupNodeForToStringTest(expCtx.get(), groupByExpression);

    ASSERT_EQ(node->toString(),
              R"gold(GROUP
---key = {x: {y: "$a"}}
---accs = [{sum: {$sum: "$a"}}, {cnt: {$sum: {$const: 1}}}]
---doingMerge = 0
---willBeMerged = 0
---shouldProduceBson = 0
---nodeId = 0
---fetched = 1
---sortedByDiskLoc = 0
---providedSorts = {baseSortPattern: {}, ignoredFields: []}
---Child:
------IXSCAN
---------ns = test.dummy
---------indexName = test_foo
---------keyPattern = { a: 1, b: 1 }
---------direction = 1
---------bounds = [{ a: 1, b: 1 }, { a: 1, b: 1 })
---------nodeId = 0
---------fetched = 0
---------sortedByDiskLoc = 1
---------providedSorts = {baseSortPattern: {}, ignoredFields: [a, b]}
)gold");
}

TEST(QuerySolutionTest, GroupNodeToStringWithArrayKey) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto groupByExpression =
        Expression::parseOperand(expCtx.get(),
                                 BSON("" << BSON_ARRAY("$a" << "$b")).firstElement(),
                                 expCtx->variablesParseState);
    auto node = makeGroupNodeForToStringTest(expCtx.get(), groupByExpression);

    ASSERT_EQ(node->toString(),
              R"gold(GROUP
---key = {_id: ["$a", "$b"]}
---accs = [{sum: {$sum: "$a"}}, {cnt: {$sum: {$const: 1}}}]
---doingMerge = 0
---willBeMerged = 0
---shouldProduceBson = 0
---nodeId = 0
---fetched = 1
---sortedByDiskLoc = 0
---providedSorts = {baseSortPattern: {}, ignoredFields: []}
---Child:
------IXSCAN
---------ns = test.dummy
---------indexName = test_foo
---------keyPattern = { a: 1, b: 1 }
---------direction = 1
---------bounds = [{ a: 1, b: 1 }, { a: 1, b: 1 })
---------nodeId = 0
---------fetched = 0
---------sortedByDiskLoc = 1
---------providedSorts = {baseSortPattern: {}, ignoredFields: [a, b]}
)gold");
}

TEST(QuerySolutionTest, GroupNodeToStringWithNonArrayIdFields) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto groupByExpression = Expression::parseObject(
        expCtx.get(), BSON("a" << "$a" << "b" << "$b"), expCtx->variablesParseState);
    auto node = makeGroupNodeForToStringTest(expCtx.get(), groupByExpression);
    node->nonArrayIdFields = {"_id.a", "_id.b"};

    ASSERT_EQ(node->toString(),
              R"gold(GROUP
---key = {a: "$a", b: "$b"}
---accs = [{sum: {$sum: "$a"}}, {cnt: {$sum: {$const: 1}}}]
---nonArrayIdFields = [_id.a, _id.b]
---doingMerge = 0
---willBeMerged = 0
---shouldProduceBson = 0
---nodeId = 0
---fetched = 1
---sortedByDiskLoc = 0
---providedSorts = {baseSortPattern: {}, ignoredFields: []}
---Child:
------IXSCAN
---------ns = test.dummy
---------indexName = test_foo
---------keyPattern = { a: 1, b: 1 }
---------direction = 1
---------bounds = [{ a: 1, b: 1 }, { a: 1, b: 1 })
---------nodeId = 0
---------fetched = 0
---------sortedByDiskLoc = 1
---------providedSorts = {baseSortPattern: {}, ignoredFields: [a, b]}
)gold");
    ASSERT_EQ(checked_cast<const GroupNode&>(*node->clone()).nonArrayIdFields,
              node->nonArrayIdFields);
}

TEST(QuerySolutionTest, GroupNodeCloneKeepsEligibleForStreamingGroup) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto groupByExpression =
        ExpressionFieldPath::parse(expCtx.get(), "$a", expCtx->variablesParseState);
    auto node = std::make_unique<GroupNode>(std::make_unique<CollectionScanNode>(),
                                            groupByExpression,
                                            std::vector<AccumulationStatement>{},
                                            /*merging=*/false,
                                            /*willBeMerged=*/false,
                                            /*shouldProduceBson=*/false,
                                            OrderedPathSet{"_id"},
                                            /*eligibleForStreamingGroup=*/true);

    ASSERT_TRUE(checked_cast<const GroupNode&>(*node->clone()).eligibleForStreamingGroup);
}

TEST(QuerySolutionTest, StreamingGroupNodeWithIndexScan) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto scanNode = std::make_unique<IndexScanNode>(
        expCtx->getNamespaceString(), buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));
    scanNode->bounds.isSimpleRange = true;
    scanNode->bounds.startKey = BSON("a" << 1 << "b" << 1);
    scanNode->bounds.endKey = BSON("a" << 1 << "b" << 1);
    auto groupByExpression =
        ExpressionFieldPath::parse(expCtx.get(), "$b", expCtx->variablesParseState);
    StreamingGroupNode node(std::move(scanNode),
                            groupByExpression,
                            {},
                            /*willBeMerged=*/false,
                            /*shouldProduceBson=*/false,
                            {});
    node.computeProperties();

    ASSERT_EQ(node.getType(), StageType::STAGE_STREAMING_GROUP);
    ASSERT_EQ(nodeStageTypeToString(&node), "STREAMING_GROUP"sv);
    ASSERT_EQ(node.fetched(), true);
    ASSERT_EQ(node.sortedByDiskLoc(), false);
    ASSERT_EQ(node.providedSorts(), kEmptySet);
    ASSERT_EQ(node.getFieldAvailability("any_field"), FieldAvailability::kNotProvided);
    ASSERT_EQ(node.doingMerge, false);
    ASSERT_EQ(node.willBeMerged, false);

    auto asString = node.toString();
    ASSERT_STRING_CONTAINS(asString, "STREAMING_GROUP");
}

TEST(QuerySolutionTest, StreamingGroupNodeToString) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto scanNode = std::make_unique<IndexScanNode>(
        expCtx->getNamespaceString(), buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));
    scanNode->bounds.isSimpleRange = true;
    scanNode->bounds.startKey = BSON("a" << 1 << "b" << 1);
    scanNode->bounds.endKey = BSON("a" << 1 << "b" << 1);
    auto groupByExpression = Expression::parseObject(
        expCtx.get(), BSON("a" << "$a" << "b" << "$b"), expCtx->variablesParseState);
    auto sumAcc = AccumulationStatement::parseAccumulationStatement(
        expCtx.get(),
        BSON("sum" << BSON("$sum" << "$a")).firstElement(),
        expCtx->variablesParseState);
    auto cntAcc = AccumulationStatement::parseAccumulationStatement(
        expCtx.get(), BSON("cnt" << BSON("$sum" << 1)).firstElement(), expCtx->variablesParseState);
    StreamingGroupNode node(std::move(scanNode),
                            groupByExpression,
                            {std::move(sumAcc), std::move(cntAcc)},
                            /*willBeMerged=*/false,
                            /*shouldProduceBson=*/false,
                            {});
    node.computeProperties();

    ASSERT_EQ(node.toString(),
              R"gold(STREAMING_GROUP
---key = {a: "$a", b: "$b"}
---accs = [{sum: {$sum: "$a"}}, {cnt: {$sum: {$const: 1}}}]
---doingMerge = 0
---willBeMerged = 0
---shouldProduceBson = 0
---nodeId = 0
---fetched = 1
---sortedByDiskLoc = 0
---providedSorts = {baseSortPattern: {}, ignoredFields: []}
---Child:
------IXSCAN
---------ns = test.dummy
---------indexName = test_foo
---------keyPattern = { a: 1, b: 1 }
---------direction = 1
---------bounds = [{ a: 1, b: 1 }, { a: 1, b: 1 })
---------nodeId = 0
---------fetched = 0
---------sortedByDiskLoc = 1
---------providedSorts = {baseSortPattern: {}, ignoredFields: [a, b]}
)gold");
}

TEST(QuerySolutionTest, EqLookupNodeWithIndexScan) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    const NamespaceString foreignColl =
        NamespaceString::createNamespaceString_forTest("db.foreign");

    // Simple EqLookupNode with IndexScan subtree.
    auto scanNode =
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));
    scanNode->bounds.isSimpleRange = true;
    scanNode->bounds.startKey = BSON("a" << 1 << "b" << 1);
    scanNode->bounds.endKey = BSON("a" << 1 << "b" << 1);

    std::vector<std::unique_ptr<QuerySolutionNode>> children;
    children.emplace_back(std::move(scanNode));
    children.emplace_back(std::make_unique<CollectionScanNode>(foreignColl));
    EqLookupNode node(std::move(children),
                      foreignColl,
                      "local",
                      "foreign",
                      "as",
                      EqLookupNode::LookupStrategy::kNestedLoopJoin,
                      /*shouldProduceBson=*/false);

    node.computeProperties();

    auto child = node.children[0].get();
    ASSERT_EQ(node.fetched(), child->fetched());
    ASSERT_EQ(node.sortedByDiskLoc(), child->sortedByDiskLoc());

    // Expected empty sort order, as the EqLookupNode order inferrence is not supported yet.
    ASSERT_EQ(node.providedSorts(), kEmptySet);

    ASSERT_EQ(node.getFieldAvailability("as"), FieldAvailability::kNotProvided);
    ASSERT_EQ(node.getFieldAvailability("a"), child->getFieldAvailability("a"));
    ASSERT_EQ(node.getFieldAvailability("b"), child->getFieldAvailability("b"));
}

TEST(QuerySolutionTest, EqLookupNodeWithIndexScanFieldOverwrite) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    const NamespaceString foreignColl =
        NamespaceString::createNamespaceString_forTest("db.foreign");

    // A EqLookupNode with IndexScan subtree, where local field "b" is overwritten.
    // This affects the field availability and sort order.
    auto scanNode =
        std::make_unique<IndexScanNode>(mainNss,
                                        buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1 << "c"
                                                                       << "1")));
    scanNode->bounds.isSimpleRange = true;
    scanNode->bounds.startKey = BSON("a" << 1 << "b" << 1 << "c"
                                         << "1");
    scanNode->bounds.endKey = BSON("a" << 1 << "b" << 1 << "c"
                                       << "1");

    std::vector<std::unique_ptr<QuerySolutionNode>> children;
    children.emplace_back(std::move(scanNode));
    children.emplace_back(std::make_unique<CollectionScanNode>(foreignColl));
    EqLookupNode node(std::move(children),
                      foreignColl,
                      "local",
                      "foreign",
                      "b",
                      EqLookupNode::LookupStrategy::kNestedLoopJoin,
                      /*shouldProduceBson=*/false);

    node.computeProperties();

    auto child = node.children[0].get();
    // Expected empty sort order, as the EqLookupNode order inferrence is not supported yet.
    ASSERT_EQ(node.providedSorts(), kEmptySet);

    ASSERT_EQ(node.getFieldAvailability("a"), child->getFieldAvailability("a"));
    ASSERT_EQ(node.getFieldAvailability("b"), FieldAvailability::kNotProvided);
    ASSERT_EQ(node.getFieldAvailability("c"), child->getFieldAvailability("c"));
    ASSERT_EQ(node.getFieldAvailability("other"), child->getFieldAvailability("other"));
}

TEST(QuerySolutionTest, ProvidedSortSetOutputStreamOperator) {
    ProvidedSortSet ex1;
    std::stringstream ex1_stream;
    ex1_stream << ex1;
    ASSERT_EQ(ex1_stream.str(), "baseSortPattern: {}, ignoredFields: []");

    ProvidedSortSet ex2(BSONObj(), {"b", "a"});
    std::stringstream ex2_stream;
    ex2_stream << ex2;
    ASSERT_EQ(ex2_stream.str(), "baseSortPattern: {}, ignoredFields: [a, b]");

    ProvidedSortSet ex3(BSON("b" << 1 << "a" << 1), {});
    std::stringstream ex3_stream;
    ex3_stream << ex3;
    ASSERT_EQ(ex3_stream.str(), "baseSortPattern: { b: 1, a: 1 }, ignoredFields: []");

    ProvidedSortSet ex4(BSON("a" << 1 << "b" << 1), {"c", "d"});
    std::stringstream ex4_stream;
    ex4_stream << ex4;
    ASSERT_EQ(ex4_stream.str(), "baseSortPattern: { a: 1, b: 1 }, ignoredFields: [c, d]");
}

TEST(QuerySolutionTest, ProvidedSortSetEqualityOperators) {
    ProvidedSortSet ex1(BSON("a" << 1 << "b" << 1), {"c", "d"});
    ProvidedSortSet ex2(BSON("b" << 1 << "a" << 1), {"c", "d"});
    ProvidedSortSet ex3(BSON("a" << 1 << "b" << 1), {"d", "c"});
    ProvidedSortSet ex4(BSON("a" << 1 << "b" << 1), {"c", "d", "e"});
    ProvidedSortSet ex5(BSON("a" << 1 << "b" << 1 << "c" << 1), {"d", "c"});

    ASSERT_EQ(ex1, ex1);
    ASSERT_NE(ex1, ex2);
    ASSERT_EQ(ex1, ex3);
    ASSERT_NE(ex1, ex4);
    ASSERT_NE(ex1, ex5);
}

TEST(QuerySolutionTest, FieldAvailabilityOutputStreamOperator) {
    std::stringstream ex1;
    ex1 << FieldAvailability::kNotProvided;
    ASSERT_EQ(ex1.str(), "NotProvided");

    std::stringstream ex2;
    ex2 << FieldAvailability::kFullyProvided;
    ASSERT_EQ(ex2.str(), "FullyProvided");

    std::stringstream ex3;
    ex3 << FieldAvailability::kHashedValueProvided;
    ASSERT_EQ(ex3.str(), "HashedValueProvided");
}

TEST(QuerySolutionTest, GetSecondaryNamespaceVectorOverSingleEqLookupNode) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    const NamespaceString foreignColl =
        NamespaceString::createNamespaceString_forTest("db.foreign");
    std::vector<std::unique_ptr<QuerySolutionNode>> children;
    children.emplace_back(
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1))));
    children.emplace_back(std::make_unique<CollectionScanNode>(foreignColl));
    auto root = std::make_unique<EqLookupNode>(std::move(children),
                                               foreignColl,
                                               "local",
                                               "remote",
                                               "b",
                                               EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                               /*shouldProduceBson=*/false);


    QuerySolution qs;
    qs.setRoot(std::move(root));

    // The output vector should only contain 'foreignColl'.
    std::vector<NamespaceStringOrUUID> expectedNssVector{foreignColl};
    assertNamespaceVectorsAreEqual(qs.getAllSecondaryNamespaces(mainNss), expectedNssVector);
}

TEST(QuerySolutionTest, AssertSameHashes) {
    auto makeQs = []() {
        const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
        const NamespaceString foreignColl =
            NamespaceString::createNamespaceString_forTest("db.foreign");
        std::vector<std::unique_ptr<QuerySolutionNode>> children;
        children.emplace_back(
            std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1))));
        children.emplace_back(std::make_unique<CollectionScanNode>(foreignColl));
        auto root = std::make_unique<EqLookupNode>(std::move(children),
                                                   foreignColl,
                                                   "local",
                                                   "remote",
                                                   "b",
                                                   EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                                   /*shouldProduceBson=*/false);


        auto qs = std::make_unique<QuerySolution>();
        qs->setRoot(std::move(root));
        return qs;
    };
    ASSERT(makeQs()->hash() == makeQs()->hash());

    auto solution = makeQs();
}

TEST(QuerySolutionTest, AssertSameHashesForIdenticalBinaryJoins) {
    auto makeHJ = []() {
        auto root = std::make_unique<HashJoinEmbeddingNode>(
            std::make_unique<CollectionScanNode>(),
            std::make_unique<CollectionScanNode>(),
            std::vector<QSNJoinPredicate>{
                {QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}},
            boost::none,
            FieldPath("customer"));
        auto qs = std::make_unique<QuerySolution>();
        qs->setRoot(std::move(root));
        return qs;
    };

    ASSERT_EQ(makeHJ()->hash(), makeHJ()->hash());

    auto solution = makeHJ();
}

TEST(QuerySolutionTest, AssertDifferentHashesForMirroredBinaryJoins) {
    auto makeHJ = [](boost::optional<FieldPath> leftEmbed, boost::optional<FieldPath> rightEmbed) {
        auto root = std::make_unique<HashJoinEmbeddingNode>(
            std::make_unique<CollectionScanNode>(),
            std::make_unique<CollectionScanNode>(),
            std::vector<QSNJoinPredicate>{
                {QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}},
            std::move(leftEmbed),
            std::move(rightEmbed));
        auto qs = std::make_unique<QuerySolution>();
        qs->setRoot(std::move(root));
        return qs;
    };

    ASSERT_NE(makeHJ(FieldPath("a"), boost::none)->hash(),
              makeHJ(boost::none, FieldPath("a"))->hash());
}

TEST(QuerySolutionTest, AssertDifferentHashesForDifferentJoinPredicates) {
    auto makeHJ = [](FieldPath leftKey, FieldPath rightKey) {
        auto root = std::make_unique<HashJoinEmbeddingNode>(
            std::make_unique<CollectionScanNode>(),
            std::make_unique<CollectionScanNode>(),
            std::vector<QSNJoinPredicate>{
                {QSNJoinPredicate::ComparisonOp::Eq, std::move(leftKey), std::move(rightKey)}},
            boost::none,
            FieldPath("customer"));
        auto qs = std::make_unique<QuerySolution>();
        qs->setRoot(std::move(root));
        return qs;
    };

    ASSERT_NE(makeHJ(FieldPath("a"), FieldPath("b"))->hash(),
              makeHJ(FieldPath("c"), FieldPath("d"))->hash());
}

TEST(QuerySolutionTest, AssertDifferentHashesForDifferentJoinTypes) {
    std::vector<QSNJoinPredicate> preds{
        {QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}};
    FieldPath path = FieldPath("customer");

    auto hjQs = std::make_unique<QuerySolution>();
    hjQs->setRoot(std::make_unique<HashJoinEmbeddingNode>(std::make_unique<CollectionScanNode>(),
                                                          std::make_unique<CollectionScanNode>(),
                                                          preds,
                                                          boost::none,
                                                          path));

    auto nljQs = std::make_unique<QuerySolution>();
    nljQs->setRoot(
        std::make_unique<NestedLoopJoinEmbeddingNode>(std::make_unique<CollectionScanNode>(),
                                                      std::make_unique<CollectionScanNode>(),
                                                      preds,
                                                      boost::none,
                                                      path));

    ASSERT_NE(hjQs->hash(), nljQs->hash());
}

TEST(QuerySolutionTest, AssertDifferentHashesForProbesOnDifferentIndexes) {
    const NamespaceString foreignNss = NamespaceString::createNamespaceString_forTest("db.foreign");

    auto makeInlj = [&](const BSONObj& indexKey, std::string indexName) {
        auto root = std::make_unique<IndexedNestedLoopJoinEmbeddingNode>(
            std::make_unique<CollectionScanNode>(),
            std::make_unique<FetchNode>(std::make_unique<IndexProbeNode>(
                                            foreignNss, buildSimpleIndexEntry(indexKey, indexName)),
                                        foreignNss),
            std::vector<QSNJoinPredicate>{
                {QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}},
            std::vector<QSNJoinPredicate>{},
            boost::none,
            FieldPath("customer"));
        auto qs = std::make_unique<QuerySolution>();
        qs->setRoot(std::move(root));
        return qs;
    };

    ASSERT_NE(makeInlj(BSON("a" << 1), "index_a")->hash(),
              makeInlj(BSON("b" << 1), "index_b")->hash());
}

TEST(QuerySolutionTest, AssertDifferentHashesForDifferentProbePredicates) {
    const NamespaceString foreignNss = NamespaceString::createNamespaceString_forTest("db.foreign");

    auto makeInlj = [&](std::vector<QSNJoinPredicate> probePreds) {
        auto root = std::make_unique<IndexedNestedLoopJoinEmbeddingNode>(
            std::make_unique<CollectionScanNode>(),
            std::make_unique<FetchNode>(
                std::make_unique<IndexProbeNode>(foreignNss,
                                                 buildSimpleIndexEntry(BSON("a" << 1), "a_1")),
                foreignNss),
            std::vector<QSNJoinPredicate>{
                {QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}},
            std::move(probePreds),
            boost::none,
            FieldPath("customer"));
        auto qs = std::make_unique<QuerySolution>();
        qs->setRoot(std::move(root));
        return qs;
    };

    ASSERT_EQ(
        makeInlj({{QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}})->hash(),
        makeInlj({{QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}})->hash());
    ASSERT_NE(
        makeInlj({{QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}})->hash(),
        makeInlj({{QSNJoinPredicate::ComparisonOp::Eq, FieldPath("c"), FieldPath("d")}})->hash());
}

TEST(QuerySolutionTest, GetSecondaryNamespaceVectorDeduplicatesMainNss) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    std::vector<std::unique_ptr<QuerySolutionNode>> children;
    children.emplace_back(
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1))));
    children.emplace_back(std::make_unique<CollectionScanNode>(mainNss));
    auto root = std::make_unique<EqLookupNode>(std::move(children),
                                               mainNss,
                                               "local",
                                               "remote",
                                               "b",
                                               EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                               /*shouldProduceBson=*/false);


    QuerySolution qs;
    qs.setRoot(std::move(root));

    // There should be no secondary namespaces as 'mainNss' is ignored in
    // 'getAllSecondaryNamespaces'.
    std::vector<NamespaceStringOrUUID> expectedNssVector{};
    assertNamespaceVectorsAreEqual(qs.getAllSecondaryNamespaces(mainNss), expectedNssVector);
}

TEST(QuerySolutionTest, GetSecondaryNamespaceVectorOverNestedEqLookupNodes) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    const NamespaceString foreignCollOne =
        NamespaceString::createNamespaceString_forTest("db.foreign");
    const NamespaceString foreignCollTwo =
        NamespaceString::createNamespaceString_forTest("db.foreign2");
    std::vector<std::unique_ptr<QuerySolutionNode>> children1;
    children1.emplace_back(
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1))));
    children1.emplace_back(std::make_unique<CollectionScanNode>(foreignCollOne));
    auto childEqLookupNode =
        std::make_unique<EqLookupNode>(std::move(children1),
                                       foreignCollOne,
                                       "local",
                                       "remote",
                                       "b",
                                       EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                       /*shouldProduceBson=*/false);

    std::vector<std::unique_ptr<QuerySolutionNode>> children2;
    children2.emplace_back(std::move(childEqLookupNode));
    children2.emplace_back(std::make_unique<CollectionScanNode>(foreignCollTwo));
    auto parentEqLookupNode =
        std::make_unique<EqLookupNode>(std::move(children2),
                                       foreignCollTwo,
                                       "local",
                                       "remote",
                                       "b",
                                       EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                       /*shouldProduceBson=*/false);

    QuerySolution qs;
    qs.setRoot(std::move(parentEqLookupNode));

    // The foreign collections are unique, so our output vector should contain both of them. Note
    // that because 'getAllSecondaryNamespaces' uses a set internally, these namespaces are
    // expected to be in sorted order in the output vector.
    std::vector<NamespaceStringOrUUID> expectedNssVector{foreignCollOne, foreignCollTwo};
    assertNamespaceVectorsAreEqual(qs.getAllSecondaryNamespaces(mainNss), expectedNssVector);
}

TEST(QuerySolutionTest, GetSecondaryNamespaceVectorDeduplicatesNestedEqLookupNodes) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    const NamespaceString foreignColl =
        NamespaceString::createNamespaceString_forTest("db.foreign");
    std::vector<std::unique_ptr<QuerySolutionNode>> children1;
    children1.emplace_back(
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1))));
    children1.emplace_back(std::make_unique<CollectionScanNode>(foreignColl));
    auto childEqLookupNode =
        std::make_unique<EqLookupNode>(std::move(children1),
                                       foreignColl,
                                       "local",
                                       "remote",
                                       "b",
                                       EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                       /*shouldProduceBson=*/false);

    std::vector<std::unique_ptr<QuerySolutionNode>> children2;
    children2.emplace_back(std::move(childEqLookupNode));
    children2.emplace_back(std::make_unique<CollectionScanNode>(foreignColl));
    auto parentEqLookupNode =
        std::make_unique<EqLookupNode>(std::move(children2),
                                       foreignColl,
                                       "local",
                                       "remote",
                                       "b",
                                       EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                       /*shouldProduceBson=*/false);

    QuerySolution qs;
    qs.setRoot(std::move(parentEqLookupNode));

    // Both nodes reference the same foreign collection. Therefore, our output vector should contain
    // a single copy of that namespace.
    std::vector<NamespaceStringOrUUID> expectedNssVector{foreignColl};
    assertNamespaceVectorsAreEqual(qs.getAllSecondaryNamespaces(mainNss), expectedNssVector);
}

TEST(QuerySolutionTest, GetFirstNodeByTypeFindsFirstNodeWhenNested) {
    auto collScanNode = std::make_unique<CollectionScanNode>();
    auto limitNode = std::make_unique<LimitNode>(
        std::move(collScanNode), 10ll, LimitSkipParameterization::Disabled);

    QuerySolution qs;
    qs.setRoot(std::move(limitNode));

    auto [foundNode, foundCount] = qs.getFirstNodeByType(StageType::STAGE_COLLSCAN);
    ASSERT_EQ(qs.root()->children.at(0).get(), foundNode);
    ASSERT_EQ(1, foundCount);
}

TEST(QuerySolutionTest, GetFirstNodeByTypeFindsFirstNodeWhenInRoot) {
    auto collScanNode = std::make_unique<CollectionScanNode>();

    QuerySolution qs;
    qs.setRoot(std::move(collScanNode));

    auto [foundNode, foundCount] = qs.getFirstNodeByType(StageType::STAGE_COLLSCAN);
    ASSERT_EQ(qs.root(), foundNode);
    ASSERT_EQ(1, foundCount);
}

TEST(QuerySolutionTest, GetFirstNodeByTypeReturnsNullIfNotFound) {
    auto collScanNode = std::make_unique<CollectionScanNode>();

    QuerySolution qs;
    qs.setRoot(std::move(collScanNode));

    auto [foundNode, foundCount] = qs.getFirstNodeByType(StageType::STAGE_IXSCAN);
    ASSERT_EQ(nullptr, foundNode);
    ASSERT_EQ(0, foundCount);
}

TEST(QuerySolutionTest, GetFirstNodeByTypeFindsFirstAndCountsWhenSeveral) {
    auto collScanNode = std::make_unique<CollectionScanNode>();
    auto firstLimitNode = std::make_unique<LimitNode>(
        std::move(collScanNode), 10ll, LimitSkipParameterization::Disabled);
    auto firstLimitNodeLimitValue = firstLimitNode->limit;
    auto secondLimitNode = std::make_unique<LimitNode>(
        std::move(firstLimitNode), 8ll, LimitSkipParameterization::Disabled);
    // We use its 'limit' value to assert the first one was retrieved below hence cannot be equals
    ASSERT(firstLimitNodeLimitValue != secondLimitNode->limit);
    auto skipNode = std::make_unique<SkipNode>(
        std::move(secondLimitNode), 9ll, LimitSkipParameterization::Disabled);

    QuerySolution qs;
    qs.setRoot(std::move(skipNode));

    auto [foundNode, foundCount] = qs.getFirstNodeByType(StageType::STAGE_LIMIT);
    const LimitNode* foundLimitNode = dynamic_cast<const LimitNode*>(foundNode);
    ASSERT(foundLimitNode);
    ASSERT_EQ(foundLimitNode->limit, 8ll);  // 8 is the value we assign to the first limit node
    ASSERT_EQ(2, foundCount);
}

TEST(QuerySolutionTest, ShouldCacheEofPlanTree) {
    // QuerySolutions with EOF nodes are eligible for the plan cache.

    // QuerySolution with root EOF node is eligible for the plan cache.
    auto solution1 = std::make_unique<QuerySolution>();
    solution1->setRoot(std::make_unique<EofNode>(eof_node::EOFType::PredicateEvalsToFalse));
    ASSERT_TRUE(solution1->isEligibleForPlanCache());

    // QuerySolution with child EOF node is eligible for the plan cache.
    std::vector<std::unique_ptr<QuerySolutionNode>> indexScanList;
    indexScanList.push_back(std::make_unique<EofNode>(eof_node::EOFType::NonExistentNamespace));
    auto orNode = std::make_unique<OrNode>();
    orNode->addChildren(std::move(indexScanList));

    auto solution2 = std::make_unique<QuerySolution>();
    solution2->setRoot(std::move(orNode));

    ASSERT_TRUE(solution2->isEligibleForPlanCache());
}

namespace {
const NamespaceString kNssA = NamespaceString::createNamespaceString_forTest("db.a");
const NamespaceString kNssB = NamespaceString::createNamespaceString_forTest("db.b");
const NamespaceString kNssC = NamespaceString::createNamespaceString_forTest("db.c");

std::vector<QSNJoinPredicate> makeJoinPredicates(std::string leftField, std::string rightField) {
    return {QSNJoinPredicate{QSNJoinPredicate::ComparisonOp::Eq,
                             FieldPath{std::move(leftField)},
                             FieldPath{std::move(rightField)}}};
}
}  // namespace

TEST(QuerySolutionTest, SummaryStringForNonJoinPlan) {
    auto ixscan =
        std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1)));
    auto fetch = std::make_unique<FetchNode>(kNssA);
    fetch->children.push_back(std::move(ixscan));

    QuerySolution solution;
    solution.setRoot(std::move(fetch));
    ASSERT_STR_EQ_AUTO(  // NOLINT
        "IXSCAN { a: 1, b: 1 }",
        solution.summaryString());
}

TEST(QuerySolutionTest, SummaryStringWrapsInputsOfIndexUnionsAndIntersections) {
    auto ixscan = [](BSONObj keyPattern) {
        return std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(keyPattern));
    };
    auto andSorted = std::make_unique<AndSortedNode>();
    andSorted->children.push_back(ixscan(BSON("b" << 1)));
    andSorted->children.push_back(ixscan(BSON("c" << 1)));
    std::vector<std::unique_ptr<QuerySolutionNode>> orChildren;
    orChildren.push_back(ixscan(BSON("a" << 1)));
    orChildren.push_back(std::move(andSorted));
    auto orNode = std::make_unique<OrNode>();
    orNode->addChildren(std::move(orChildren));
    auto fetch = std::make_unique<FetchNode>(kNssA);
    fetch->children.push_back(std::move(orNode));

    QuerySolution solution;
    solution.setRoot(std::move(fetch));
    ASSERT_STR_EQ_AUTO(  // NOLINT
        "IXSCAN { a: 1 }, IXSCAN { b: 1 }, IXSCAN { c: 1 }",
        solution.summaryString());
    ASSERT_STR_EQ_AUTO(  // NOLINT
        "OR(IXSCAN { a: 1 }, AND_SORTED(IXSCAN { b: 1 }, IXSCAN { c: 1 }))",
        solution.summaryString(/*wrapInputs=*/true));
    ASSERT_EQ(std::vector<std::string>{solution.summaryString(/*wrapInputs=*/true)},
              solution.explainPlanSummary());
}

TEST(QuerySolutionTest, SummaryStringDoesNotWrapInputsOfLookups) {
    // A $lookup pushed down to SBE has two inputs too, but it joins two collections rather than
    // combining index scans of one, so only its leaves are listed like in the slow query log.
    std::vector<std::unique_ptr<QuerySolutionNode>> children;
    children.push_back(
        std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("a" << 1))));
    children.push_back(std::make_unique<CollectionScanNode>(kNssB));
    auto lookup = std::make_unique<EqLookupNode>(std::move(children),
                                                 kNssB,
                                                 "a",
                                                 "b",
                                                 "out",
                                                 EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                                 /*shouldProduceBson=*/false);

    QuerySolution solution;
    solution.setRoot(std::move(lookup));
    ASSERT_STR_EQ_AUTO(  // NOLINT
        "IXSCAN { a: 1 }, COLLSCAN",
        solution.summaryString(/*wrapInputs=*/true));
}

TEST(QuerySolutionTest, SummaryStringForHashJoinPlan) {
    auto ixscan = std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("a" << 1)));
    auto collscan = std::make_unique<CollectionScanNode>(kNssB);
    auto hashJoin = std::make_unique<HashJoinEmbeddingNode>(std::move(ixscan),
                                                            std::move(collscan),
                                                            makeJoinPredicates("a", "b"),
                                                            /*leftEmbeddingField=*/boost::none,
                                                            FieldPath{"out"});

    QuerySolution solution;
    solution.setRoot(std::move(hashJoin));
    ASSERT_STR_EQ_AUTO(  // NOLINT
        "HJ( _ = ( IXSCAN [db.a] { a: 1 } ), out = ( COLLSCAN [db.b] ) )",
        solution.summaryString());
}

TEST(QuerySolutionTest, SummaryStringForNestedJoinPlan) {
    auto ixscan = std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("a" << 1)));
    auto collscan = std::make_unique<CollectionScanNode>(kNssB);
    auto probe =
        std::make_unique<IndexProbeNode>(kNssC, buildSimpleIndexEntry(BSON("c" << 1 << "d" << -1)));
    auto inlj =
        std::make_unique<IndexedNestedLoopJoinEmbeddingNode>(std::move(collscan),
                                                             std::move(probe),
                                                             makeJoinPredicates("b", "c"),
                                                             std::vector<QSNJoinPredicate>{},
                                                             /*leftEmbeddingField=*/boost::none,
                                                             FieldPath{"cOut"});
    auto hashJoin = std::make_unique<HashJoinEmbeddingNode>(std::move(ixscan),
                                                            std::move(inlj),
                                                            makeJoinPredicates("a", "b"),
                                                            /*leftEmbeddingField=*/boost::none,
                                                            FieldPath{"bOut"});

    QuerySolution solution;
    solution.setRoot(std::move(hashJoin));
    ASSERT_STR_EQ_AUTO(
        "HJ( _ = ( IXSCAN [db.a] { a: 1 } ), bOut = ( INLJ( _ = ( COLLSCAN [db.b] ), cOut = ( "
        "IXPROBE [db.c] { c: 1, d: -1 } ) ) ) )",
        solution.summaryString());
}

TEST(QuerySolutionTest, SummaryStringSkipsNonJoinNodesAboveJoin) {
    auto collscanA = std::make_unique<CollectionScanNode>(kNssA);
    auto collscanB = std::make_unique<CollectionScanNode>(kNssB);
    auto nlj = std::make_unique<NestedLoopJoinEmbeddingNode>(std::move(collscanA),
                                                             std::move(collscanB),
                                                             makeJoinPredicates("a", "b"),
                                                             /*leftEmbeddingField=*/boost::none,
                                                             FieldPath{"out"});
    auto skip = std::make_unique<SkipNode>(
        std::move(nlj), /*skip=*/10, LimitSkipParameterization::Disabled);

    QuerySolution solution;
    solution.setRoot(std::move(skip));
    ASSERT_STR_EQ_AUTO(  // NOLINT
        "NLJ( _ = ( COLLSCAN [db.a] ), out = ( COLLSCAN [db.b] ) )",
        solution.summaryString());
}

TEST(QuerySolutionTest, SummaryStringForNonJoinSubtreeAboveLeaves) {
    // The subtree on the left of the join contains no join stage, so it is summarized using the
    // short form, which lists each of its leaves. The whole operand is then wrapped in parentheses
    // so that it remains a single element of the join's argument list.
    std::vector<std::unique_ptr<QuerySolutionNode>> orChildren;
    orChildren.push_back(
        std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("a" << 1))));
    orChildren.push_back(
        std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("b" << 1))));
    auto orNode = std::make_unique<OrNode>();
    orNode->addChildren(std::move(orChildren));

    auto collscan = std::make_unique<CollectionScanNode>(kNssB);
    auto hashJoin = std::make_unique<HashJoinEmbeddingNode>(std::move(orNode),
                                                            std::move(collscan),
                                                            makeJoinPredicates("a", "b"),
                                                            /*leftEmbeddingField=*/boost::none,
                                                            FieldPath{"out"});

    QuerySolution solution;
    solution.setRoot(std::move(hashJoin));
    ASSERT_STR_EQ_AUTO(  // NOLINT
        "HJ( _ = ( IXSCAN [db.a] { a: 1 }, IXSCAN [db.a] { b: 1 } ), out = ( COLLSCAN [db.b] ) )",
        solution.summaryString());
}

TEST(QuerySolutionTest, SummaryStringForMultipleJoinSubtreesUnderNonJoinNode) {
    // A non-join node with more than one child which each contain a join contributes nothing to the
    // summary itself; the summary of each of its children is listed instead.
    auto makeJoin = [](const NamespaceString& leftNss, const NamespaceString& rightNss) {
        return std::make_unique<NestedLoopJoinEmbeddingNode>(
            std::make_unique<CollectionScanNode>(leftNss),
            std::make_unique<CollectionScanNode>(rightNss),
            makeJoinPredicates("a", "b"),
            /*leftEmbeddingField=*/boost::none,
            FieldPath{"out"});
    };

    std::vector<std::unique_ptr<QuerySolutionNode>> orChildren;
    orChildren.push_back(makeJoin(kNssA, kNssB));
    orChildren.push_back(makeJoin(kNssA, kNssC));
    auto orNode = std::make_unique<OrNode>();
    orNode->addChildren(std::move(orChildren));

    QuerySolution solution;
    solution.setRoot(std::move(orNode));
    ASSERT_STR_EQ_AUTO(
        "NLJ( _ = ( COLLSCAN [db.a] ), out = ( COLLSCAN [db.b] ) ), NLJ( _ = ( COLLSCAN [db.a] ), "
        "out = ( COLLSCAN [db.c] ) )",
        solution.summaryString());
}

TEST(QuerySolutionTest, SummaryStringBracketsMultipleJoinSubtreesUnderAJoinInput) {
    // Same as above, but with the multi-child non-join node as the input of another join, so that
    // its two elements are wrapped in parentheses to remain a single element of that join's
    // argument list.
    auto makeJoin = [](const NamespaceString& leftNss, const NamespaceString& rightNss) {
        return std::make_unique<NestedLoopJoinEmbeddingNode>(
            std::make_unique<CollectionScanNode>(leftNss),
            std::make_unique<CollectionScanNode>(rightNss),
            makeJoinPredicates("a", "b"),
            /*leftEmbeddingField=*/boost::none,
            FieldPath{"out"});
    };

    std::vector<std::unique_ptr<QuerySolutionNode>> orChildren;
    orChildren.push_back(makeJoin(kNssA, kNssB));
    orChildren.push_back(makeJoin(kNssA, kNssC));
    auto orNode = std::make_unique<OrNode>();
    orNode->addChildren(std::move(orChildren));

    auto hashJoin = std::make_unique<HashJoinEmbeddingNode>(
        std::move(orNode),
        std::make_unique<IndexScanNode>(kNssC, buildSimpleIndexEntry(BSON("c" << 1))),
        makeJoinPredicates("a", "c"),
        /*leftEmbeddingField=*/boost::none,
        FieldPath{"cOut"});

    QuerySolution solution;
    solution.setRoot(std::move(hashJoin));
    ASSERT_STR_EQ_AUTO(
        "HJ( _ = ( NLJ( _ = ( COLLSCAN [db.a] ), out = ( COLLSCAN [db.b] ) ), NLJ( _ = ( "
        "COLLSCAN [db.a] ), out = ( COLLSCAN [db.c] ) ) ), cOut = ( IXSCAN [db.c] { c: 1 } ) )",
        solution.summaryString());
}

TEST(QuerySolutionTest, ExplainPlanSummaryDrawsJoinPrefixAsTree) {
    const auto orders = NamespaceString::createNamespaceString_forTest("shop.orders");
    const auto customers = NamespaceString::createNamespaceString_forTest("shop.customers");
    const auto products = NamespaceString::createNamespaceString_forTest("shop.products");
    const auto suppliers = NamespaceString::createNamespaceString_forTest("shop.suppliers");
    const auto reviews = NamespaceString::createNamespaceString_forTest("shop.reviews");
    auto inlj = std::make_unique<IndexedNestedLoopJoinEmbeddingNode>(
        std::make_unique<IndexScanNode>(customers, buildSimpleIndexEntry(BSON("tier" << 1))),
        std::make_unique<FetchNode>(std::make_unique<IndexProbeNode>(
                                        orders, buildSimpleIndexEntry(BSON("customerId" << 1))),
                                    orders),
        makeJoinPredicates("_id", "customerId"),
        /*probePredicates=*/std::vector<QSNJoinPredicate>{},
        FieldPath{"cust"},
        /*rightEmbeddingField=*/boost::none);
    auto hashJoin =
        std::make_unique<HashJoinEmbeddingNode>(std::make_unique<CollectionScanNode>(products),
                                                std::move(inlj),
                                                makeJoinPredicates("_id", "productId"),
                                                FieldPath{"prod"},
                                                /*rightEmbeddingField=*/boost::none);
    auto nlj = std::make_unique<NestedLoopJoinEmbeddingNode>(
        std::move(hashJoin),
        std::make_unique<CollectionScanNode>(suppliers),
        makeJoinPredicates("prod.supplierCode", "code"),
        /*leftEmbeddingField=*/boost::none,
        FieldPath{"supp"});
    // An unoptimized $lookup after the join prefix, which the summary leaves out.
    std::vector<std::unique_ptr<QuerySolutionNode>> lookupChildren;
    lookupChildren.push_back(std::move(nlj));
    lookupChildren.push_back(std::make_unique<CollectionScanNode>(reviews));
    auto lookup = std::make_unique<EqLookupNode>(std::move(lookupChildren),
                                                 reviews,
                                                 "prod._id",
                                                 "productId",
                                                 "reviews",
                                                 EqLookupNode::LookupStrategy::kNestedLoopJoin,
                                                 /*shouldProduceBson=*/false);

    QuerySolution solution;
    solution.setRoot(std::move(lookup));
    ASSERT_EQ((std::vector<std::string>{
                  "NESTED_LOOP_JOIN [prod.supplierCode = supp.code]",
                  "+-- HASH_JOIN [prod._id = productId]",
                  "|   +-- BUILD: COLLSCAN prod",
                  "|   +-- PROBE: INDEXED_NESTED_LOOP_JOIN [cust._id = customerId]",
                  "|       +-- IXSCAN cust { tier: 1 }",
                  "|       +-- IXPROBE orders { customerId: 1 }",
                  "+-- COLLSCAN supp",
              }),
              solution.explainPlanSummary());
}

TEST(QuerySolutionTest, ExplainPlanSummaryNamesEachScanOfAnIndexUnionJoinInput) {
    std::vector<std::unique_ptr<QuerySolutionNode>> orChildren;
    orChildren.push_back(
        std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("a" << 1))));
    orChildren.push_back(
        std::make_unique<IndexScanNode>(kNssA, buildSimpleIndexEntry(BSON("b" << 1))));
    auto orNode = std::make_unique<OrNode>();
    orNode->addChildren(std::move(orChildren));
    // The fetch above the union is left out, but the union and each of its scans are shown.
    auto hashJoin = std::make_unique<HashJoinEmbeddingNode>(
        std::make_unique<FetchNode>(std::move(orNode), kNssA),
        std::make_unique<CollectionScanNode>(kNssB),
        makeJoinPredicates("a", "b"),
        /*leftEmbeddingField=*/boost::none,
        FieldPath{"out"});

    QuerySolution solution;
    solution.setRoot(std::move(hashJoin));
    ASSERT_EQ((std::vector<std::string>{
                  "HASH_JOIN [a = out.b]",
                  "+-- BUILD: OR(IXSCAN a { a: 1 }, IXSCAN a { b: 1 })",
                  "+-- PROBE: COLLSCAN out",
              }),
              solution.explainPlanSummary());
}

TEST(QuerySolutionTest, ExplainPlanSummaryListsEveryJoinCondition) {
    auto nlj = std::make_unique<NestedLoopJoinEmbeddingNode>(
        std::make_unique<CollectionScanNode>(kNssA),
        std::make_unique<CollectionScanNode>(kNssB),
        std::vector<QSNJoinPredicate>{
            {QSNJoinPredicate::ComparisonOp::Eq, FieldPath{"a"}, FieldPath{"b"}},
            {QSNJoinPredicate::ComparisonOp::ExprEq, FieldPath{"c"}, FieldPath{"d"}}},
        /*leftEmbeddingField=*/boost::none,
        FieldPath{"out"});

    QuerySolution solution;
    solution.setRoot(std::move(nlj));
    ASSERT_EQ((std::vector<std::string>{
                  "NESTED_LOOP_JOIN [a = out.b, c $= out.d]",
                  "+-- COLLSCAN a",
                  "+-- COLLSCAN out",
              }),
              solution.explainPlanSummary());
}

void assertCloneKeepsPhysicalProps(std::unique_ptr<QuerySolutionNode> node) {
    const auto distribution = DistributionDesc::hashOn({FieldPath("x")});
    node->setDistribution(distribution);
    ASSERT_EQ(node->clone()->distribution(), distribution)
        << "clone() of " << nodeStageTypeToString(node.get()) << " lost its physicalProps";
}

TEST(QuerySolutionTest, CloneKeepsPhysicalPropsOfExistingNodeTypes) {
    // physicalProps lives on the base node, so every node type has to preserve it, not just the
    // parallelism planner's own. Node types build their clones in different ways -- through
    // cloneBaseData(), through a copy constructor, or through a plain constructor -- so each way
    // needs coverage.
    const auto nss = NamespaceString::createNamespaceString_forTest("test.dummy");
    auto scan = [] {
        return std::make_unique<CollectionScanNode>();
    };
    auto indexEntry = buildSimpleIndexEntry(BSON("a" << 1));
    auto predicates = [] {
        return std::vector<QSNJoinPredicate>{
            QSNJoinPredicate{QSNJoinPredicate::ComparisonOp::Eq, FieldPath("a"), FieldPath("b")}};
    };

    // Through cloneBaseData(), including the QuerySolutionNodeWithSortSet overload.
    assertCloneKeepsPhysicalProps(scan());
    assertCloneKeepsPhysicalProps(std::make_unique<IndexScanNode>(nss, indexEntry));

    // Through a copy constructor.
    assertCloneKeepsPhysicalProps(
        std::make_unique<LimitNode>(scan(), 1, LimitSkipParameterization::Disabled));
    assertCloneKeepsPhysicalProps(
        std::make_unique<SkipNode>(scan(), 1, LimitSkipParameterization::Disabled));
    assertCloneKeepsPhysicalProps(std::make_unique<SortNodeDefault>(
        scan(), BSON("a" << 1), 0, LimitSkipParameterization::Disabled, 1024));

    // Through a plain constructor.
    assertCloneKeepsPhysicalProps(std::make_unique<SentinelNode>());
    assertCloneKeepsPhysicalProps(std::make_unique<IndexProbeNode>(nss, indexEntry));
    assertCloneKeepsPhysicalProps(std::make_unique<UnwindNode>(
        scan(), UnwindNode::UnwindSpec{FieldPath("a"), true, boost::none}));
    assertCloneKeepsPhysicalProps(std::make_unique<HashJoinEmbeddingNode>(
        scan(), scan(), predicates(), boost::none, boost::none));
    assertCloneKeepsPhysicalProps(std::make_unique<NestedLoopJoinEmbeddingNode>(
        scan(), scan(), predicates(), boost::none, boost::none));
    assertCloneKeepsPhysicalProps(std::make_unique<IndexedNestedLoopJoinEmbeddingNode>(
        scan(),
        std::make_unique<IndexProbeNode>(nss, indexEntry),
        predicates(),
        std::vector<QSNJoinPredicate>{},
        boost::none,
        boost::none));

    // Nodes that hold a match expression or projection.
    auto [filter, projection] = createMatchExprAndProjection(BSONObj(), BSON("a" << 1));
    assertCloneKeepsPhysicalProps(
        std::make_unique<ProjectionNodeDefault>(scan(), filter.get(), projection));
    assertCloneKeepsPhysicalProps(
        std::make_unique<ProjectionNodeSimple>(scan(), filter.get(), projection));
    assertCloneKeepsPhysicalProps(
        std::make_unique<ProjectionNodeCovered>(scan(), filter.get(), projection, BSON("a" << 1)));
    assertCloneKeepsPhysicalProps(std::make_unique<MatchNode>(scan(), std::move(filter)));
    assertCloneKeepsPhysicalProps(std::make_unique<ShardingFilterNode>());
}

TEST(QuerySolutionTest, HasNoParallelRootByDefault) {
    QuerySolution solution;
    solution.setRoot(std::make_unique<CollectionScanNode>());
    ASSERT_FALSE(solution.hasParallelRoot());
    ASSERT_EQ(solution.parallelRoot(), nullptr);
}

TEST(QuerySolutionTest, ParallelRootLeavesTheSerialPlanAlone) {
    QuerySolution solution;
    solution.setRoot(std::make_unique<CollectionScanNode>());
    const auto serialRoot = solution.root();
    const auto serialHash = solution.hash();

    solution.setParallelRoot(
        std::make_unique<ExchangeNode>(solution.root()->clone(), ExchangeRouting::gather(false)));

    ASSERT_TRUE(solution.hasParallelRoot());
    ASSERT_EQ(solution.parallelRoot()->getType(), STAGE_EXCHANGE);
    ASSERT_EQ(solution.parallelRoot()->children[0]->getType(), STAGE_COLLSCAN);

    // The serial plan is still the plan of record.
    ASSERT_EQ(solution.root(), serialRoot);
    ASSERT_EQ(solution.root()->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(solution.hash(), serialHash);
    ASSERT_FALSE(solution.hasNode(STAGE_EXCHANGE));
}

TEST(QuerySolutionTest, ParallelRootIsNumberedBottomUpOnItsOwn) {
    QuerySolution solution;
    solution.setRoot(std::make_unique<CollectionScanNode>());
    ASSERT_EQ(solution.root()->nodeId(), 1u);

    solution.setParallelRoot(
        std::make_unique<ExchangeNode>(solution.root()->clone(), ExchangeRouting::gather(false)));

    // Ids are unique within a tree but not across the two, and parents outrank their children.
    const auto* exchange = solution.parallelRoot();
    ASSERT_EQ(exchange->children[0]->nodeId(), 1u);
    ASSERT_EQ(exchange->nodeId(), 2u);
    ASSERT_EQ(solution.root()->nodeId(), 1u);
}

TEST(QuerySolutionTest, SettingTheSerialRootDiscardsTheParallelRoot) {
    QuerySolution solution;
    solution.setRoot(std::make_unique<CollectionScanNode>());
    solution.setParallelRoot(
        std::make_unique<ExchangeNode>(solution.root()->clone(), ExchangeRouting::gather(false)));
    ASSERT_TRUE(solution.hasParallelRoot());

    solution.setRoot(std::make_unique<CollectionScanNode>());
    ASSERT_FALSE(solution.hasParallelRoot());
}

DEATH_TEST_REGEX(QuerySolutionDeathTest, ParallelRootRequiresASerialRoot, "13623411") {
    QuerySolution solution;
    solution.setParallelRoot(std::make_unique<CollectionScanNode>());
}

DEATH_TEST_REGEX(QuerySolutionDeathTest, ParallelRootIsNotSupportedOverAnExtension, "13623413") {
    QuerySolution solution;
    solution.setRoot(std::make_unique<CollectionScanNode>());
    solution.extendWith(std::make_unique<LimitNode>(
        std::make_unique<SentinelNode>(), 10, LimitSkipParameterization::Disabled));
    ASSERT_TRUE(solution.hasExtension());
    solution.setParallelRoot(std::make_unique<CollectionScanNode>());
}

DEATH_TEST_REGEX(QuerySolutionDeathTest, ParallelRootMustBeNonNull, "13623412") {
    QuerySolution solution;
    solution.setRoot(std::make_unique<CollectionScanNode>());
    solution.setParallelRoot(nullptr);
}

TEST(QuerySolutionTest, ParallelEligibilityOfNodes) {
    const NamespaceString mainNss = NamespaceString::createNamespaceString_forTest("db.main");
    auto scan = [] {
        return std::make_unique<CollectionScanNode>();
    };

    ASSERT_EQ(scan()->parallelEligibility(), ParallelEligibility::kParallelizable);
    ASSERT_EQ(ShardingFilterNode().parallelEligibility(), ParallelEligibility::kParallelizable);
    ASSERT_EQ(ExchangeNode(scan(), ExchangeRouting::gather(false)).parallelEligibility(),
              ParallelEligibility::kParallelizable);

    const std::vector<std::pair<std::string, std::function<void(CollectionScanNode&)>>> variants{
        {"clusteredIndex",
         [](auto& n) {
             n.clusteredIndex = ClusteredIndexSpec{};
         }},
        {"isClustered",
         [](auto& n) {
             n.isClustered = true;
         }},
        {"isOplog",
         [](auto& n) {
             n.isOplog = true;
         }},
        {"reverse",
         [](auto& n) {
             n.direction = -1;
         }},
        {"shouldTrackLatestOplogTimestamp",
         [](auto& n) {
             n.shouldTrackLatestOplogTimestamp = true;
         }},
        {"assertTsHasNotFallenOff",
         [](auto& n) {
             n.assertTsHasNotFallenOff = Timestamp(1, 1);
         }},
        {"shouldWaitForOplogVisibility",
         [](auto& n) {
             n.shouldWaitForOplogVisibility = true;
         }},
        {"stopApplyingFilterAfterFirstMatch",
         [](auto& n) {
             n.stopApplyingFilterAfterFirstMatch = true;
         }},
        {"tailable",
         [](auto& n) {
             n.tailable = true;
         }},
        {"requestResumeToken",
         [](auto& n) {
             n.requestResumeToken = true;
         }},
        // Built in place: assigning a temporary ResumeScanPoint trips a GCC -Warray-bounds false
        // positive in RecordId's destructor.
        {"resumeScanPoint",
         [](auto& n) {
             n.resumeScanPoint.emplace();
         }},
        // An empty range list is bounded: it matches no records at all.
        {"boundedRangeList",
         [](auto& n) {
             n.rangeList = RecordIdRangeList::makeUnion({});
         }},
    };
    for (const auto& [name, mutate] : variants) {
        CollectionScanNode node;
        mutate(node);
        ASSERT_EQ(node.parallelEligibility(), ParallelEligibility::kSerialOnly) << name;
    }

    auto [filter, projection] = createMatchExprAndProjection(BSONObj(), BSON("a" << 1));
    ASSERT_EQ(MatchNode(scan(), filter->clone()).parallelEligibility(),
              ParallelEligibility::kParallelizable);

    ASSERT_EQ(ProjectionNodeDefault(scan(), filter.get(), projection).parallelEligibility(),
              ParallelEligibility::kParallelizable);
    ASSERT_EQ(ProjectionNodeSimple(scan(), filter.get(), projection).parallelEligibility(),
              ParallelEligibility::kParallelizable);

    // Nodes that are correct above the gather but are not run on the workers. A covered projection
    // reads index keys, so it needs an index scan, which is not supported yet.
    ASSERT_EQ(ProjectionNodeCovered(scan(), filter.get(), projection, BSON("a" << 1))
                  .parallelEligibility(),
              ParallelEligibility::kSerialOnly);
    ASSERT_EQ(SortKeyGeneratorNode().parallelEligibility(), ParallelEligibility::kSerialOnly);
    ASSERT_EQ(ReturnKeyNode(scan(), {}).parallelEligibility(), ParallelEligibility::kSerialOnly);
    ASSERT_EQ(FetchNode(scan(), mainNss).parallelEligibility(), ParallelEligibility::kSerialOnly);

    // A limit or a skip is disallowed everywhere, even if absorbed into a sort node.
    ASSERT_EQ(LimitNode(scan(), 1, LimitSkipParameterization::Disabled).parallelEligibility(),
              ParallelEligibility::kDisallowed);
    ASSERT_EQ(SkipNode(scan(), 1, LimitSkipParameterization::Disabled).parallelEligibility(),
              ParallelEligibility::kDisallowed);
    auto sortWithLimit = [&](size_t limit) {
        return SortNodeDefault(scan(),
                               BSON("a" << 1),
                               limit,
                               LimitSkipParameterization::Disabled,
                               /*maxMemoryUsageBytes=*/1024 * 1024)
            .parallelEligibility();
    };
    ASSERT_EQ(sortWithLimit(0), ParallelEligibility::kSerialOnly);
    ASSERT_EQ(sortWithLimit(10), ParallelEligibility::kDisallowed);

    // Everything else declines by default.
    auto indexScan =
        std::make_unique<IndexScanNode>(mainNss, buildSimpleIndexEntry(BSON("a" << 1)));
    ASSERT_EQ(indexScan->parallelEligibility(), ParallelEligibility::kDisallowed);
    ASSERT_EQ(SentinelNode().parallelEligibility(), ParallelEligibility::kDisallowed);
}

TEST(QuerySolutionTest, GroupNodeCloneKeepsPhysicalProps) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    assertCloneKeepsPhysicalProps(makeGroupNodeForToStringTest(
        expCtx.get(),
        Expression::parseObject(expCtx.get(), BSON("a" << "$a"), expCtx->variablesParseState)));
}

TEST(QuerySolutionTest, StreamingGroupNodeCloneKeepsPhysicalProps) {
    QueryTestServiceContext serviceCtx;
    auto opCtx = serviceCtx.makeOperationContext();
    const auto expCtx = ExpressionContextBuilder{}
                            .opCtx(opCtx.get())
                            .ns(NamespaceString::createNamespaceString_forTest("test.dummy"))
                            .build();
    auto groupByExpression =
        Expression::parseObject(expCtx.get(), BSON("a" << "$a"), expCtx->variablesParseState);
    assertCloneKeepsPhysicalProps(
        std::make_unique<StreamingGroupNode>(std::make_unique<CollectionScanNode>(),
                                             groupByExpression,
                                             std::vector<AccumulationStatement>{},
                                             /*willBeMerged=*/false,
                                             /*shouldProduceBson=*/false,
                                             OrderedPathSet{}));
}

}  // namespace
