// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_builder.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace mongo::ce {
namespace {

using sbe::value::TypeTags;

constexpr size_t kMaxMcvCountersPerField = 1000;

// Returns the recorded count of 'tag' in the type counts, or 0 if the type was never seen.
std::int64_t typeCountOf(const SingleFieldStatsDoc& doc, TypeTags tag) {
    const auto name = stats::serialize(tag);
    for (const auto& frequency : doc.getBasicStatistics().getTypeCount()) {
        if (frequency.getTypeName() == name) {
            return frequency.getCount();
        }
    }
    return 0;
}

std::int64_t ndvOf(const SingleFieldStatsDoc& doc) {
    ASSERT_TRUE(doc.getNdvSketch().has_value());
    return doc.getNdvSketch()->getNdv();
}

TEST(SingleFieldStatsBuilderTest, EmptyFieldPathListProducesNoStats) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << 1));
    ASSERT_TRUE(builder.getStats().empty());
}

TEST(SingleFieldStatsBuilderTest, ZeroMcvLimitPreservesBasicStatistics) {
    SingleFieldStatsBuilder builder({"a"}, UUID::gen(), nullptr, 0);
    builder.accumulate(BSON("a" << 1));
    ASSERT_EQ(builder.getStats().at(0).getBasicStatistics().getDocumentCount(), 1);
}

TEST(SingleFieldStatsBuilderTest, ZeroMcvLimitPreservesNdvStatistics) {
    SingleFieldStatsBuilder builder({"a"}, UUID::gen(), nullptr, 0);
    builder.accumulate(BSON("a" << 1));
    builder.accumulate(BSON("a" << 2));
    ASSERT_EQ(ndvOf(builder.getStats().at(0)), 2);
}

TEST(SingleFieldStatsBuilderTest, DiscoveredPathsUseConfiguredMcvLimit) {
    SingleFieldStatsBuilder builder({}, UUID::gen(), nullptr, 1, 1);
    builder.accumulate(BSON("a" << 1));
    builder.accumulate(BSON("a" << 2));
    builder.accumulate(BSON("a" << 2));
    ASSERT_EQ(builder.getStats().at(0).getMcvSketch()->getEntries().size(), 1u);
}

TEST(SingleFieldStatsBuilderTest, LimitsTheNumberOfAdditionalPaths) {
    SingleFieldStatsBuilder builder({}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 1);
    builder.accumulate(fromjson("{a: 1, b: 2}"));
    ASSERT_EQ(builder.getStats().size(), 1u);
}

TEST(SingleFieldStatsBuilderTest, RequiredPathTreeCanExhaustThePathBudget) {
    const auto uuid = UUID::gen();
    SingleFieldStatsBuilder builder({"a.b"}, uuid, nullptr, kMaxMcvCountersPerField, 2);
    builder.accumulate(fromjson("{a: {b: 1}, c: 2}"));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs.size(), 1u);
    ASSERT_EQ(docs[0].get_id(), makeFieldStatsId(uuid, {"a.b"}, nullptr));
    ASSERT_EQ(ndvOf(docs[0]), 1);
}

TEST(SingleFieldStatsBuilderTest, CountsSharedRequiredPrefixesOnce) {
    SingleFieldStatsBuilder builder(
        {"a.b", "a.c"}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 4);
    builder.accumulate(fromjson("{a: {b: 1, c: 2, d: 3, e: 4}}"));
    ASSERT_EQ(builder.getStats().size(), 4u);
}

TEST(SingleFieldStatsBuilderTest, KeepsAllRequiredPathsWhenTheyExceedTheBudget) {
    SingleFieldStatsBuilder builder({"a", "b"}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 1);
    builder.accumulate(fromjson("{a: 1, b: 2, c: 3}"));
    ASSERT_EQ(builder.getStats().size(), 2u);
}

TEST(SingleFieldStatsBuilderTest, SkipsAnAdditionalPathFirstSeenAsAnArray) {
    SingleFieldStatsBuilder builder({}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 1);
    builder.accumulate(fromjson("{a: []}"));
    builder.accumulate(fromjson("{a: 1}"));
    ASSERT_TRUE(builder.getStats().empty());
}

TEST(SingleFieldStatsBuilderTest, SkippedPathsDoNotConsumeTheAdditionalPathBudget) {
    SingleFieldStatsBuilder builder({}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 1);
    builder.accumulate(fromjson("{a: [], b: 1}"));
    ASSERT_EQ(builder.getStats().size(), 1u);
}

TEST(SingleFieldStatsBuilderTest, DoesNotDiscoverPathsUnderASkippedPath) {
    SingleFieldStatsBuilder builder({}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 1);
    builder.accumulate(fromjson("{a: []}"));
    builder.accumulate(fromjson("{a: {b: 1}}"));
    ASSERT_TRUE(builder.getStats().empty());
}

TEST(SingleFieldStatsBuilderTest, TracksAPrefixOfARequiredPathFirstSeenAsAnArray) {
    SingleFieldStatsBuilder builder({"a.b"}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 3);
    builder.accumulate(fromjson("{a: []}"));
    ASSERT_EQ(builder.getStats().size(), 2u);
}

TEST(SingleFieldStatsBuilderTest, TreatsALaterArrayAtAnAdditionalPathAsNonScalar) {
    SingleFieldStatsBuilder builder({}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 2);
    builder.accumulate(fromjson("{a: 1}"));
    builder.accumulate(fromjson("{a: [{b: 2}]}"));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs.size(), 1u);
    ASSERT_EQ(docs[0].getBasicStatistics().getNonScalarCount(), 1);
}

TEST(SingleFieldStatsBuilderTest, CountsEarlierMissingValuesForADiscoveredPath) {
    SingleFieldStatsBuilder builder({}, UUID::gen(), nullptr, kMaxMcvCountersPerField, 1);
    builder.accumulate(BSONObj{});
    builder.accumulate(BSON("a" << 1));
    ASSERT_EQ(builder.getStats().at(0).getBasicStatistics().getMissingCount(), 1);
}

TEST(SingleFieldStatsBuilderTest, CountsEarlierArrayAncestorsForADiscoveredPath) {
    const auto uuid = UUID::gen();
    SingleFieldStatsBuilder builder({}, uuid, nullptr, kMaxMcvCountersPerField, 2);
    builder.accumulate(fromjson("{a: {}}"));
    builder.accumulate(fromjson("{a: []}"));
    builder.accumulate(fromjson("{a: {b: 1}}"));

    const auto docs = builder.getStats();
    const auto ab = std::ranges::find(
        docs, makeFieldStatsId(uuid, {"a.b"}, nullptr), &SingleFieldStatsDoc::get_id);
    ASSERT_TRUE(ab != docs.end());
    ASSERT_EQ(ab->getBasicStatistics().getNonScalarCount(), 1);
}

TEST(SingleFieldStatsBuilderTest, DiscoversOnlyValidFieldStatsPathSegments) {
    const auto uuid = UUID::gen();
    SingleFieldStatsBuilder builder({}, uuid, nullptr, kMaxMcvCountersPerField, 1);
    builder.accumulate(fromjson("{'a.b': 1, '': 2, '1': 3, '$bad': 4, valid: 5}"));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs.size(), 1u);
    ASSERT_EQ(docs[0].get_id(), makeFieldStatsId(uuid, {"valid"}, nullptr));
}

TEST(SingleFieldStatsBuilderTest, ObservesOnlyTheFirstOfDuplicateFieldNames) {
    SingleFieldStatsBuilder builder({"a"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << 1 << "a" << "x"));
    ASSERT_EQ(builder.getStats()[0].getBasicStatistics().getMissingCount(), 0);
}

TEST(SingleFieldStatsBuilderTest, AcceptsMoreThanMaxCompoundFieldPaths) {
    SingleFieldStatsBuilder builder(
        {"d", "c", "b", "a"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << 1 << "b" << 2 << "c" << 3 << "d" << 4));
    ASSERT_EQ(builder.getStats().size(), 4U);
}

TEST(SingleFieldStatsBuilderTest, RejectsDuplicateFieldPaths) {
    const std::vector<FieldPath> paths{"a", "a"};
    ASSERT_THROWS_CODE(
        SingleFieldStatsBuilder(paths, UUID::gen(), nullptr, kMaxMcvCountersPerField),
        DBException,
        14001804);
}

TEST(SingleFieldStatsBuilderTest, AcceptsOverlappingFieldPaths) {
    const std::vector<FieldPath> paths{"a.b", "a"};
    SingleFieldStatsBuilder builder(paths, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << BSON("b" << 1)));
    ASSERT_EQ(2, builder.getStats().size());
}

TEST(SingleFieldStatsBuilderTest, OwnsFieldPaths) {
    std::vector<FieldPath> paths{"a.b"};
    const auto uuid = UUID::gen();
    SingleFieldStatsBuilder builder(paths, uuid, nullptr, kMaxMcvCountersPerField);
    paths[0] = "other";

    const auto docs = builder.getStats();
    ASSERT_EQ(docs.size(), 1u);
    ASSERT_EQ(docs[0].get_id(), makeFieldStatsId(uuid, {"a.b"}, nullptr));
}

TEST(SingleFieldStatsBuilderTest, ProducesOneDocumentPerCanonicallyOrderedPath) {
    const auto uuid = UUID::gen();
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"b", "a"}, uuid, nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << 1 << "b" << 2));
    builder.accumulate(BSON("a" << 1 << "b" << 3));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs.size(), 2u);
    ASSERT_EQ(docs[0].get_id(), makeFieldStatsId(uuid, {"a"}, nullptr));
    ASSERT_EQ(docs[1].get_id(), makeFieldStatsId(uuid, {"b"}, nullptr));
    for (const auto& doc : docs) {
        ASSERT_EQ(doc.getSchemaVersion(), kFieldStatsSchemaVersion);
        ASSERT_EQ(doc.getBasicStatistics().getDocumentCount(), 2);
    }

    // Each field has its own NDV and MCV, independent of the other fields.
    ASSERT_EQ(ndvOf(docs[0]), 1);
    ASSERT_EQ(ndvOf(docs[1]), 2);

    ASSERT_TRUE(docs[0].getMcvSketch().has_value());
    const auto& aEntries = docs[0].getMcvSketch()->getEntries();
    ASSERT_EQ(aEntries.size(), 1u);
    ASSERT_BSONELT_EQ(aEntries[0].getValue().getElement(), BSON("value" << 1).firstElement());
    ASSERT_EQ(aEntries[0].getEstFreq(), 2);

    ASSERT_TRUE(docs[1].getMcvSketch().has_value());
    const auto& bEntries = docs[1].getMcvSketch()->getEntries();
    ASSERT_EQ(bEntries.size(), 2u);
    ASSERT_BSONELT_EQ(bEntries[0].getValue().getElement(), BSON("value" << 2).firstElement());
    ASSERT_BSONELT_EQ(bEntries[1].getValue().getElement(), BSON("value" << 3).firstElement());
    ASSERT_EQ(bEntries[0].getEstFreq(), 1);
    ASSERT_EQ(bEntries[1].getEstFreq(), 1);
}

TEST(SingleFieldStatsBuilderTest, StartsWithNoDocumentObservations) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    const auto docs = builder.getStats();
    ASSERT_EQ(docs.size(), 1u);
    const auto& basic = docs[0].getBasicStatistics();
    ASSERT_EQ(basic.getDocumentCount(), 0);
    ASSERT_EQ(basic.getTrueCount(), 0);
    ASSERT_EQ(basic.getFalseCount(), 0);
    ASSERT_EQ(basic.getNanCount(), 0);
    ASSERT_EQ(basic.getEmptyArrayCount(), 0);
    ASSERT_EQ(basic.getMissingCount(), 0);
    ASSERT_EQ(basic.getNonScalarCount(), 0);
    ASSERT_TRUE(basic.getTypeCount().empty());
    ASSERT_EQ(ndvOf(docs[0]), 0);
}

TEST(SingleFieldStatsBuilderTest, CountsDuplicateDocumentObservations) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << 1));
    builder.accumulate(BSON("a" << 1));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs[0].getBasicStatistics().getDocumentCount(), 2);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::NumberInt32), 2);
    ASSERT_EQ(ndvOf(docs[0]), 1);
}

TEST(SingleFieldStatsBuilderTest, CountsTypesBooleansAndNaNs) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << 1));
    builder.accumulate(BSON("a" << 2));
    builder.accumulate(BSON("a" << true));
    builder.accumulate(BSON("a" << true));
    builder.accumulate(BSON("a" << false));
    builder.accumulate(BSON("a" << std::numeric_limits<double>::quiet_NaN()));
    builder.accumulate(BSON("a" << BSONNULL));
    builder.accumulate(BSON("a" << BSONUndefined));

    const auto docs = builder.getStats();
    const auto& basic = docs[0].getBasicStatistics();
    ASSERT_EQ(basic.getDocumentCount(), 8);
    ASSERT_EQ(basic.getTrueCount(), 2);
    ASSERT_EQ(basic.getFalseCount(), 1);
    ASSERT_EQ(basic.getNanCount(), 1);
    ASSERT_EQ(basic.getMissingCount(), 0);

    // Booleans and NaNs are counted in the type counts as well as in their own counters.
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::NumberInt32), 2);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::Boolean), 3);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::NumberDouble), 1);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::Null), 1);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::bsonUndefined), 1);
}

TEST(SingleFieldStatsBuilderTest, CountsMissingValuesSeparatelyFromTypes) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a.b"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSONObj{});
    builder.accumulate(BSON("a" << 1));  // 'a.b' does not resolve through a scalar
    builder.accumulate(fromjson("{a: {b: null}}"));
    builder.accumulate(fromjson("{a: {b: 5}}"));

    const auto docs = builder.getStats();
    const auto& basic = docs[0].getBasicStatistics();
    ASSERT_EQ(basic.getDocumentCount(), 4);
    ASSERT_EQ(basic.getMissingCount(), 2);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::Nothing), 0);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::Null), 1);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::NumberInt32), 1);

    // Missing is a distinct NDV value from null: {missing, null, 5}.
    ASSERT_EQ(ndvOf(docs[0]), 3);
    // Null and missing are excluded from the MCV; only the value 5 is retained.
    ASSERT_EQ(docs[0].getMcvSketch()->getEntries().size(), 1u);
}

TEST(SingleFieldStatsBuilderTest, ExcludesNonScalarObservationsFromTypesAndSketches) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << 7));
    const auto before = builder.getStats();

    builder.accumulate(fromjson("{a: [1, 2]}"));
    builder.accumulate(fromjson("{a: []}"));
    builder.accumulate(fromjson("{a: {x: 1}}"));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs[0].getBasicStatistics().getDocumentCount(), 4);
    ASSERT_EQ(docs[0].getBasicStatistics().getNonScalarCount(), 3);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::NumberInt32), 1);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::Array), 0);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::Object), 0);
    ASSERT_BSONOBJ_BINARY_EQ(docs[0].getNdvSketch()->toBSON(), before[0].getNdvSketch()->toBSON());
    ASSERT_BSONOBJ_BINARY_EQ(docs[0].getMcvSketch()->toBSON(), before[0].getMcvSketch()->toBSON());
}

TEST(SingleFieldStatsBuilderTest, CountsEmptyArraysAtThePath) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a", "x.y"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(fromjson("{a: [], x: {y: []}}"));
    builder.accumulate(fromjson("{a: [1], x: {y: [1]}}"));
    builder.accumulate(fromjson("{a: {}, x: {y: {}}}"));
    // An array along the path is not an empty array at the path.
    builder.accumulate(fromjson("{a: 1, x: [{y: []}]}"));
    builder.accumulate(fromjson("{a: [[]], x: 5}"));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs[0].getBasicStatistics().getEmptyArrayCount(), 1);
    ASSERT_EQ(docs[0].getBasicStatistics().getNonScalarCount(), 4);
    ASSERT_EQ(docs[1].getBasicStatistics().getEmptyArrayCount(), 1);
    // {y: []}, {y: [1]}, {y: {}} and the array along the path 'x'.
    ASSERT_EQ(docs[1].getBasicStatistics().getNonScalarCount(), 4);
}

TEST(SingleFieldStatsBuilderTest, FieldsAreObservedIndependently) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a", "b"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    // 'a' is an array in this document, which must not affect the statistics of 'b'.
    builder.accumulate(fromjson("{a: [1, 2], b: 5}"));
    builder.accumulate(fromjson("{a: 3, b: 5}"));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs[0].getBasicStatistics().getDocumentCount(), 2);
    ASSERT_EQ(typeCountOf(docs[0], TypeTags::NumberInt32), 1);
    ASSERT_EQ(ndvOf(docs[0]), 1);

    ASSERT_EQ(docs[1].getBasicStatistics().getDocumentCount(), 2);
    ASSERT_EQ(typeCountOf(docs[1], TypeTags::NumberInt32), 2);
    ASSERT_EQ(ndvOf(docs[1]), 1);
    ASSERT_EQ(docs[1].getMcvSketch()->getEntries().front().getEstFreq(), 2);
}

TEST(SingleFieldStatsBuilderTest, IncludesOversizedScalarValuesInNdvButNotMcv) {
    SingleFieldStatsBuilder builder(
        std::vector<FieldPath>{"a"}, UUID::gen(), nullptr, kMaxMcvCountersPerField);
    builder.accumulate(BSON("a" << std::string(1024, 'x')));

    const auto docs = builder.getStats();
    ASSERT_EQ(ndvOf(docs[0]), 1);
    // Values with an estimated memory size above 1 KiB are skipped by the MCV sketch.
    ASSERT_TRUE(docs[0].getMcvSketch()->getEntries().empty());
    ASSERT_EQ(docs[0].getBasicStatistics().getDocumentCount(), 1);
}

TEST(CompoundFieldStatsBuilderTest, RejectsInvalidFieldPathLists) {
    const auto uuid = UUID::gen();
    ASSERT_THROWS_CODE(CompoundFieldStatsBuilder({}, uuid, nullptr), DBException, 13176201);
    ASSERT_THROWS_CODE(
        CompoundFieldStatsBuilder({"a", "b", "c", "d"}, uuid, nullptr), DBException, 13176201);
    ASSERT_THROWS_CODE(CompoundFieldStatsBuilder({"a", "a"}, uuid, nullptr), DBException, 13176202);
    ASSERT_THROWS_CODE(
        CompoundFieldStatsBuilder({"a", "a.b"}, uuid, nullptr), DBException, 13176203);
}

TEST(CompoundFieldStatsBuilderTest, RejectsASinglePath) {
    ASSERT_THROWS_CODE(
        CompoundFieldStatsBuilder({"a"}, UUID::gen(), nullptr), DBException, 13176201);
}

TEST(CompoundFieldStatsBuilderTest, ProducesCanonicallyIdentifiedDocument) {
    const auto uuid = UUID::gen();
    // Deliberately unsorted: the document is identified by the sorted paths.
    CompoundFieldStatsBuilder builder({"other", "a"}, uuid, nullptr);
    const auto doc = builder.getStats();
    ASSERT_EQ(doc.get_id(), makeFieldStatsId(uuid, {"a", "other"}, nullptr));
    ASSERT_EQ(doc.getSchemaVersion(), kFieldStatsSchemaVersion);
    ASSERT_EQ(doc.getDocumentCount(), 0);
    // n + 2 sketches for n = 2 fields, even without observations.
    ASSERT_EQ(doc.getNdvSketches().size(), 4u);
    for (const auto& sketch : doc.getNdvSketches()) {
        ASSERT_EQ(sketch.getNdv(), 0);
        ASSERT_EQ(sketch.getPrecision(), NdvSketchBuilder::kPrecision);
    }
}

TEST(CompoundFieldStatsBuilderTest, CountsTupleNdvsPerFoldingVariant) {
    CompoundFieldStatsBuilder builder({"other", "a"}, UUID::gen(), nullptr);
    // Tuples of (a, other): (7, missing) x2, (8, missing), (missing, true), (null, missing),
    // (missing, missing), (7, null) and (null, true); the object is a non-scalar.
    for (const auto& json : {"{a: 7}",
                             "{a: 7}",
                             "{a: 8}",
                             "{a: {b: 1}}",
                             "{other: true}",
                             "{a: null}",
                             "{x: 1}",
                             "{a: 7, other: null}",
                             "{a: null, other: true}"}) {
        builder.accumulate(fromjson(json));
    }

    const auto doc = builder.getStats();
    ASSERT_EQ(doc.getDocumentCount(), 9);
    const auto& sketches = doc.getNdvSketches();
    ASSERT_EQ(sketches.size(), 4u);
    ASSERT_EQ(sketches[0].getNdv(), 7);  // strict tuple
    ASSERT_EQ(sketches[1].getNdv(), 5);  // folding missing into null for 'a'
    ASSERT_EQ(sketches[2].getNdv(), 6);  // folding missing into null for 'other'
    ASSERT_EQ(sketches[3].getNdv(), 4);  // all-match
}

TEST(CompoundFieldStatsBuilderTest, ExcludesNonScalarObservationsFromSketches) {
    CompoundFieldStatsBuilder builder({"a", "b"}, UUID::gen(), nullptr);
    builder.accumulate(fromjson("{a: 1, b: 2}"));
    builder.accumulate(fromjson("{a: [1, 2], b: 3}"));
    builder.accumulate(fromjson("{a: {x: 1}, b: 4}"));
    builder.accumulate(fromjson("{a: 5, b: []}"));

    const auto doc = builder.getStats();
    ASSERT_EQ(doc.getDocumentCount(), 4);
    ASSERT_EQ(doc.getNdvSketches()[0].getNdv(), 1);
}

TEST(CompoundFieldStatsBuilderTest, SupportsThreePaths) {
    CompoundFieldStatsBuilder builder({"a", "b", "c"}, UUID::gen(), nullptr);
    builder.accumulate(fromjson("{a: 1, b: 1, c: 1}"));
    builder.accumulate(fromjson("{a: 1, b: 1, c: 2}"));
    const auto doc = builder.getStats();
    ASSERT_EQ(doc.getNdvSketches().size(), 5u);
    ASSERT_EQ(doc.getNdvSketches()[0].getNdv(), 2);
}

TEST(CompoundFieldStatsBatchBuilderTest, CollectsIndependentTuplesFromTheSameDocuments) {
    const auto uuid = UUID::gen();
    CompoundFieldStatsBatchBuilder builder({{"b", "a"}, {"c", "b", "a"}}, uuid, nullptr);
    builder.accumulate(fromjson("{a: 1, b: 1, c: 1}"));
    builder.accumulate(fromjson("{a: 1, b: 1, c: 2}"));

    const auto docs = builder.getStats();
    ASSERT_EQ(docs.size(), 2u);
    ASSERT_EQ(docs[0].get_id(), makeFieldStatsId(uuid, {"a", "b"}, nullptr));
    ASSERT_EQ(docs[1].get_id(), makeFieldStatsId(uuid, {"a", "b", "c"}, nullptr));
    ASSERT_EQ(docs[0].getDocumentCount(), 2);
    ASSERT_EQ(docs[1].getDocumentCount(), 2);
    ASSERT_EQ(docs[0].getNdvSketches()[0].getNdv(), 1);
    ASSERT_EQ(docs[1].getNdvSketches()[0].getNdv(), 2);
}

TEST(CompoundFieldStatsBuilderTest, DocumentRoundTripsThroughTheConverter) {
    CompoundFieldStatsBuilder builder({"a", "b"}, UUID::gen(), nullptr);
    builder.accumulate(fromjson("{a: 1, b: 1}"));
    builder.accumulate(fromjson("{a: 1, b: 2}"));
    builder.accumulate(fromjson("{a: 2, b: 2}"));

    const auto doc = CompoundFieldStatsDoc::parse(builder.getStats().toBSON(),
                                                  IDLParserContext("CompoundFieldStatsDoc"));
    const auto stats = uassertStatusOK(makeCompoundFieldStatsFromDoc(doc, 2));
    ASSERT_EQ(stats.totalDocsNum, 3u);
    ASSERT_EQ(stats.ndvs.size(), 4u);
    ASSERT_EQ(stats.ndvs[0], 3.0);
}

}  // namespace
}  // namespace mongo::ce
