// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/basic_types.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_gen.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_test_util.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mongo::ce {
namespace {

constexpr std::string_view kSimpleCollationHash = "94ccf3da4ab28693fd5244ec9eb8f66d";

TEST(FieldStatsIdTest, PinsIdFormat) {
    // $merge and _id lookups compare the id byte for byte, so the format must never change.
    const UUID uuid = UUID::gen();
    ASSERT_EQ(makeFieldStatsId(uuid, {"a.b"}, nullptr),
              std::string(str::stream() << kFieldStatsSchemaVersion << "|" << uuid.toString()
                                        << "|a.b|" << kSimpleCollationHash));
}

TEST(FieldStatsIdTest, CanonicalizesFieldPathOrder) {
    const UUID uuid = UUID::gen();
    ASSERT_EQ(makeFieldStatsId(uuid, {"b", "a"}, nullptr),
              makeFieldStatsId(uuid, {"a", "b"}, nullptr));
}

TEST(FieldStatsIdTest, EscapesSeparatorsInFieldPaths) {
    // '|' and '\' are legal in field names; escaping keeps the id injective.
    const UUID uuid = UUID::gen();
    ASSERT_NE(makeFieldStatsId(uuid, {"a|b"}, nullptr),
              makeFieldStatsId(uuid, {"a", "b"}, nullptr));
    ASSERT_NE(makeFieldStatsId(uuid, {"a\\|b"}, nullptr), makeFieldStatsId(uuid, {"a|b"}, nullptr));
}

TEST(FieldStatsIdTest, PinsCompositeIdFormat) {
    // Composite ids join the sorted paths with the same separator.
    const UUID uuid = UUID::gen();
    ASSERT_EQ(makeFieldStatsId(uuid, {"c", "a.b"}, nullptr),
              std::string(str::stream() << kFieldStatsSchemaVersion << "|" << uuid.toString()
                                        << "|a.b|c|" << kSimpleCollationHash));
}

TEST(FieldStatsIdTest, CompositeIdsStayInjectiveUnderEscaping) {
    // A '|' inside one path of a composite tuple must not collide with a differently split
    // tuple of the same characters.
    const UUID uuid = UUID::gen();
    ASSERT_NE(makeFieldStatsId(uuid, {"a", "b|c"}, nullptr),
              makeFieldStatsId(uuid, {"a", "b", "c"}, nullptr));
    ASSERT_NE(makeFieldStatsId(uuid, {"a|b", "c"}, nullptr),
              makeFieldStatsId(uuid, {"a", "b|c"}, nullptr));
}

TEST(FieldStatsIdTest, DistinguishesCollations) {
    const UUID uuid = UUID::gen();
    const CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);
    const CollatorInterfaceMock other(CollatorInterfaceMock::MockType::kAlwaysEqual);
    const auto clone = collator.clone();

    const auto id = makeFieldStatsId(uuid, {"a"}, &collator);
    ASSERT_EQ(id, makeFieldStatsId(uuid, {"a"}, clone.get()));
    ASSERT_NE(id, makeFieldStatsId(uuid, {"a"}, nullptr));
    ASSERT_NE(id, makeFieldStatsId(uuid, {"a"}, &other));
}

SingleFieldStatsDoc makeStatsDoc() {
    const UUID uuid = uassertStatusOK(UUID::parse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"));

    NdvSketch sketch;
    sketch.setNdv(3);
    sketch.setRegisters(std::vector<std::uint8_t>{0, 1, 2});
    sketch.setPrecision(14);

    TypeFrequency doubles;
    doubles.setTypeName("NumberDouble");
    doubles.setCount(4);
    BasicStatistics basic;
    basic.setDocumentCount(10);
    basic.setTrueCount(1);
    basic.setFalseCount(2);
    basic.setNanCount(0);
    basic.setEmptyArrayCount(1);
    basic.setMissingCount(3);
    basic.setNonScalarCount(2);
    basic.setTypeCount({std::move(doubles)});

    McvEntry entry;
    entry.setValue(IDLAnyTypeOwned(BSON("value" << 1.5).firstElement()));
    entry.setEstFreq(5);
    entry.setErr(2);
    McvSketch mcvSketch;
    mcvSketch.setEntries({std::move(entry)});

    SingleFieldStatsDoc doc;
    doc.set_id(makeFieldStatsId(uuid, {"a.b"}, nullptr));
    doc.setSchemaVersion(kFieldStatsSchemaVersion);
    doc.setCollectedAt(Date_t::fromMillisSinceEpoch(1000));
    doc.setCollation(CollationSpec::kSimpleCollation);
    doc.setBasicStatistics(std::move(basic));
    doc.setNdvSketch(std::move(sketch));
    doc.setMcvSketch(std::move(mcvSketch));
    return doc;
}

CompoundFieldStatsDoc makeCompoundStatsDoc() {
    const UUID uuid = uassertStatusOK(UUID::parse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"));

    std::vector<NdvSketch> sketches;
    for (int i = 0; i < 4; ++i) {
        NdvSketch sketch;
        sketch.setNdv(3 + i);
        sketch.setRegisters(std::vector<std::uint8_t>{0, 1, 2});
        sketch.setPrecision(14);
        sketches.push_back(std::move(sketch));
    }

    CompoundFieldStatsDoc doc;
    doc.set_id(makeFieldStatsId(uuid, {"a", "b"}, nullptr));
    doc.setSchemaVersion(kFieldStatsSchemaVersion);
    doc.setCollectedAt(Date_t::fromMillisSinceEpoch(1000));
    doc.setCollation(CollationSpec::kSimpleCollation);
    doc.setDocumentCount(10);
    doc.setNdvSketches(std::move(sketches));
    return doc;
}

TEST(SingleFieldStatsDocTest, SerializationGolden) {
    const auto doc = makeStatsDoc();

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "_id": "1|aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee|a.b|94ccf3da4ab28693fd5244ec9eb8f66d",
            "schemaVersion": 1,
            "collectedAt": {"$date":"1970-01-01T00:00:01.000Z"},
            "collation": {
                "locale": "simple",
                "caseLevel": false,
                "caseFirst": "off",
                "strength": 3,
                "numericOrdering": false,
                "alternate": "non-ignorable",
                "maxVariable": "punct",
                "normalization": false
            },
            "basicStatistics": {
                "documentCount": 10,
                "trueCount": 1,
                "falseCount": 2,
                "nanCount": 0,
                "emptyArrayCount": 1,
                "missingCount": 3,
                "nonScalarCount": 2,
                "typeCount": [
                    {
                        "typeName": "NumberDouble",
                        "count": 4
                    }
                ]
            },
            "ndvSketch": {
                "ndv": 3,
                "registers": {"$binary":{"base64":"AAEC","subType":"0"}},
                "precision": 14
            },
            "mcvSketch": {
                "entries": [
                    {
                        "value": 1.5,
                        "estFreq": 5,
                        "err": 2
                    }
                ]
            }
        })",
        doc.toBSON());
}

TEST(CompoundFieldStatsDocTest, SerializationGolden) {
    const auto doc = makeCompoundStatsDoc();

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "_id": "1|aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee|a|b|94ccf3da4ab28693fd5244ec9eb8f66d",
            "schemaVersion": 1,
            "collectedAt": {"$date":"1970-01-01T00:00:01.000Z"},
            "collation": {
                "locale": "simple",
                "caseLevel": false,
                "caseFirst": "off",
                "strength": 3,
                "numericOrdering": false,
                "alternate": "non-ignorable",
                "maxVariable": "punct",
                "normalization": false
            },
            "documentCount": 10,
            "ndvSketches": [
                {"ndv": 3, "registers": {"$binary":{"base64":"AAEC","subType":"0"}}, "precision": 14},
                {"ndv": 4, "registers": {"$binary":{"base64":"AAEC","subType":"0"}}, "precision": 14},
                {"ndv": 5, "registers": {"$binary":{"base64":"AAEC","subType":"0"}}, "precision": 14},
                {"ndv": 6, "registers": {"$binary":{"base64":"AAEC","subType":"0"}}, "precision": 14}
            ]
        })",
        doc.toBSON());
}

TEST(SingleFieldStatsDocTest, McvEntriesRejectInvalidCounts) {
    for (const auto& entry : {BSON("value" << BSONObj() << "estFreq" << 0LL << "err" << 0LL),
                              BSON("value" << BSONObj() << "estFreq" << 1LL << "err" << -1LL)}) {
        ASSERT_THROWS_CODE(McvEntry::parse(entry, IDLParserContext("McvEntry")),
                           DBException,
                           ErrorCodes::BadValue);
    }
}

TEST(SingleFieldStatsDocTest, RoundTripsThroughIdl) {
    const auto doc = makeStatsDoc();

    const BSONObj serialized = doc.toBSON();
    const auto parsed =
        SingleFieldStatsDoc::parse(serialized, IDLParserContext("SingleFieldStatsDoc"));
    // Serialize -> parse -> serialize must be the identity.
    ASSERT_BSONOBJ_EQ(parsed.toBSON(), serialized);
    ASSERT_EQ(parsed.get_id(), doc.get_id());
    ASSERT_EQ(parsed.getSchemaVersion(), kFieldStatsSchemaVersion);
    ASSERT_EQ(parsed.getBasicStatistics().getDocumentCount(), 10);
    ASSERT_EQ(parsed.getNdvSketch()->getNdv(), 3);
}

TEST(SingleFieldStatsDocTest, SketchesAreOptional) {
    const auto bson = makeStatsDoc().toBSON().removeFields(StringDataSet{"ndvSketch", "mcvSketch"});
    const auto parsed = SingleFieldStatsDoc::parse(bson, IDLParserContext("SingleFieldStatsDoc"));
    ASSERT_FALSE(parsed.getNdvSketch().has_value());
    ASSERT_FALSE(parsed.getMcvSketch().has_value());
}

TEST(CompoundFieldStatsDocTest, RoundTripsThroughIdl) {
    const auto doc = makeCompoundStatsDoc();

    const BSONObj serialized = doc.toBSON();
    const auto parsed =
        CompoundFieldStatsDoc::parse(serialized, IDLParserContext("CompoundFieldStatsDoc"));
    ASSERT_BSONOBJ_EQ(parsed.toBSON(), serialized);
    ASSERT_EQ(parsed.getDocumentCount(), 10);
    ASSERT_EQ(parsed.getNdvSketches().size(), 4u);
}

TEST(SingleFieldStatsValidateTest, ApproximateEstimatesAreNotBounded) {
    // The NDV and the MCV entries come from approximate sketches, so the statistics are not
    // rejected when they disagree with each other or with the document counts.
    ASSERT_OK(SingleFieldStats{}.validate());
    // An NDV above totalDocsNum; the conversion from a document caps it.
    ASSERT_OK(SingleFieldStats({.ndv = 110, .totalDocsNum = 100}).validate());
    // More MCV entries than the NDV estimate.
    ASSERT_OK(SingleFieldStats(
                  {.mcv = mcvWithIntKeys(3, 1), .ndv = 2, .totalDocsNum = 100, .headDocsNum = 3})
                  .validate());
    // 10 - 2 = 8 remaining distinct values, but only 100 - 94 = 6 residual documents.
    ASSERT_OK(SingleFieldStats(
                  {.mcv = mcvWithIntKeys(2, 47), .ndv = 10, .totalDocsNum = 100, .headDocsNum = 94})
                  .validate());
    // A negative NDV is rejected.
    ASSERT_NOT_OK(SingleFieldStats({.ndv = -1, .totalDocsNum = 100}).validate());
}

TEST(SingleFieldStatsValidateTest, CountersExceedingTotalDocsIsInvalid) {
    // 10 + 20 + 25 + 5 + 40 = 100 documents fit exactly; one more non-scalar or undefined
    // document does not.
    SingleFieldStats stats{.mcv = mcvWithIntKeys(2, 20),
                           .ndv = 5,
                           .nonScalarDocsNum = 10,
                           .nullDocsNum = 20,
                           .missingDocsNum = 25,
                           .undefinedDocsNum = 5,
                           .totalDocsNum = 100,
                           .headDocsNum = 40};
    ASSERT_OK(stats.validate());
    stats.nonScalarDocsNum = 11;
    ASSERT_EQ(stats.validate().code(), ErrorCodes::BadValue);
    stats.nonScalarDocsNum = 10;
    stats.undefinedDocsNum = 6;
    ASSERT_EQ(stats.validate().code(), ErrorCodes::BadValue);
}

TEST(SingleFieldStatsTest, FindMcv) {
    // A lookup compares numbers across type tags, like an equality predicate: the double 1.0
    // is found by the int32 1.
    std::vector<std::pair<stats::SBEValue, McvEntryStats>> entries;
    entries.emplace_back(stats::SBEValue{stats::makeDoubleValue(1.0)}, McvEntryStats{5, 1});
    const SingleFieldStats stats{.mcv = mcvMap(std::move(entries)), .ndv = 3, .totalDocsNum = 10};
    const auto [oneTag, oneVal] = stats::makeInt32Value(1);
    const auto* entry = stats.findMcv(oneTag, oneVal);
    ASSERT(entry);
    ASSERT_EQ(entry->estFreq, 5U);
    ASSERT_EQ(entry->err, 1U);
    // A value that is not monitored is not found.
    const auto [twoTag, twoVal] = stats::makeInt32Value(2);
    ASSERT_FALSE(stats.findMcv(twoTag, twoVal));
}

TEST(SingleFieldStatsTest, ResidualDocsNum) {
    const SingleFieldStats stats{.nonScalarDocsNum = 10,
                                 .nullDocsNum = 20,
                                 .missingDocsNum = 30,
                                 .undefinedDocsNum = 5,
                                 .totalDocsNum = 100,
                                 .headDocsNum = 15};
    ASSERT_EQ(stats.residualDocsNum(), 20.0);
    // Counters exceeding totalDocsNum give a residual of 0, not a negative value.
    const SingleFieldStats inconsistent{.totalDocsNum = 10, .headDocsNum = 20};
    ASSERT_EQ(inconsistent.residualDocsNum(), 0.0);
}

TEST(SingleFieldStatsTest, ResidualNdv) {
    SingleFieldStats stats{.mcv = mcvWithIntKeys(3, 10), .ndv = 10, .totalDocsNum = 100};
    ASSERT_EQ(stats.residualNdv(), 7.0);
    // Null and missing each take one distinct value, regardless of their document counts.
    stats.nullDocsNum = 5;
    ASSERT_EQ(stats.residualNdv(), 6.0);
    stats.missingDocsNum = 8;
    ASSERT_EQ(stats.residualNdv(), 5.0);
    // Missing and undefined hash equally in the NDV sketch, so together they take one value.
    stats.undefinedDocsNum = 3;
    ASSERT_EQ(stats.residualNdv(), 5.0);
    // Undefined alone takes one distinct value.
    stats.missingDocsNum = 0;
    ASSERT_EQ(stats.residualNdv(), 5.0);
    // More MCV entries than the NDV estimate gives 0, not a negative value.
    const SingleFieldStats moreMcvThanNdv{
        .mcv = mcvWithIntKeys(3, 1), .ndv = 2, .totalDocsNum = 100};
    ASSERT_EQ(moreMcvThanNdv.residualNdv(), 0.0);
}

TEST(CompoundFieldStatsValidateTest, Shape) {
    // n >= 2 fields have n + 2 NDVs, for n up to kMaxFieldStatsFields.
    ASSERT_OK(CompoundFieldStats({.ndvs = {10, 9, 8, 7}}).validate());
    ASSERT_OK(CompoundFieldStats({.ndvs = {10, 9, 8, 7, 6}}).validate());
    ASSERT_NOT_OK(CompoundFieldStats{}.validate());
    ASSERT_NOT_OK(CompoundFieldStats({.ndvs = {10}}).validate());
    ASSERT_NOT_OK(CompoundFieldStats({.ndvs = {10, 9, 8}}).validate());
    ASSERT_NOT_OK(CompoundFieldStats({.ndvs = {10, 9, 8, 7, 6, 5}}).validate());
    ASSERT_NOT_OK(CompoundFieldStats({.ndvs = {10, 9, -1, 7}}).validate());
}

TEST(CompoundFieldStatsCapTest, CapsEachNdvAtTotalDocs) {
    CompoundFieldStats stats{.ndvs = {110, 105, 80, 95}, .totalDocsNum = 100};
    stats.capNdvs();
    ASSERT_EQ(stats.ndvs[0], 100.0);
    ASSERT_EQ(stats.ndvs[1], 100.0);
    ASSERT_EQ(stats.ndvs[2], 80.0);
    ASSERT_EQ(stats.ndvs[3], 95.0);
}

TEST(CompoundFieldStatsCapTest, PerFieldNdvMayExceedStrictNdv) {
    // The documents {b: 1} and {a: undefined, b: 1}: in the strict sketch missing and undefined
    // hash equally, so (missing, 1) and (undefined, 1) are one tuple. Counting the missing 'a' as
    // null gives (null, 1) and (undefined, 1), two tuples. Capping keeps these NDVs.
    CompoundFieldStats stats{.ndvs = {1, 2, 1, 2}, .totalDocsNum = 2};
    stats.capNdvs();
    ASSERT_EQ(stats.ndvs[0], 1.0);
    ASSERT_EQ(stats.ndvs[1], 2.0);
    ASSERT_EQ(stats.ndvs[2], 1.0);
    ASSERT_EQ(stats.ndvs[3], 2.0);
}

// The document counters of a statistics document.
struct DocCounters {
    std::int64_t totalDocs = 1000;
    std::int64_t nonScalarDocs = 0;
    std::int64_t nullDocs = 0;
    std::int64_t missingDocs = 0;
    std::int64_t undefinedDocs = 0;
};

NdvSketch makeNdvSketch(std::int64_t ndv) {
    NdvSketch sketch;
    sketch.setNdv(ndv);
    sketch.setRegisters(std::vector<std::uint8_t>{});
    sketch.setPrecision(14);
    return sketch;
}

TypeFrequency makeTypeFrequency(sbe::value::TypeTags tag, std::int64_t count) {
    TypeFrequency frequency;
    frequency.setTypeName(stats::serialize(tag));
    frequency.setCount(count);
    return frequency;
}

// Null and undefined documents are recorded in the type counts.
BasicStatistics makeBasicStatistics(const DocCounters& counters) {
    BasicStatistics basic;
    basic.setDocumentCount(counters.totalDocs);
    basic.setTrueCount(0);
    basic.setFalseCount(0);
    basic.setNanCount(0);
    basic.setEmptyArrayCount(0);
    basic.setMissingCount(counters.missingDocs);
    basic.setNonScalarCount(counters.nonScalarDocs);
    basic.setTypeCount(
        {makeTypeFrequency(sbe::value::TypeTags::Null, counters.nullDocs),
         makeTypeFrequency(sbe::value::TypeTags::bsonUndefined, counters.undefinedDocs)});
    return basic;
}

SingleFieldStatsDoc makeSingleFieldDoc(std::vector<McvEntry> entries,
                                       std::int64_t ndv,
                                       const DocCounters& counters = {}) {
    SingleFieldStatsDoc doc;
    doc.set_id(makeFieldStatsId(UUID::gen(), {"a"}, nullptr));
    doc.setSchemaVersion(kFieldStatsSchemaVersion);
    doc.setCollectedAt(Date_t::now());
    doc.setCollation(CollationSpec::kSimpleCollation);
    doc.setBasicStatistics(makeBasicStatistics(counters));
    doc.setNdvSketch(makeNdvSketch(ndv));
    doc.setMcvSketch(McvSketch(std::move(entries)));
    return doc;
}

McvEntry makeMcvEntry(const BSONObj& holder, std::int64_t estFreq, std::int64_t err) {
    McvEntry entry;
    entry.setValue(IDLAnyTypeOwned(holder.firstElement(), holder));
    entry.setEstFreq(estFreq);
    entry.setErr(err);
    return entry;
}

TEST(MakeFieldStatsFromDocTest, ConvertsSingleFieldDoc) {
    const auto doc = makeSingleFieldDoc(
        {makeMcvEntry(BSON("" << 1), 100, 0), makeMcvEntry(BSON("" << "x"), 50, 10)},
        20,
        {.totalDocs = 1000,
         .nonScalarDocs = 5,
         .nullDocs = 7,
         .missingDocs = 3,
         .undefinedDocs = 2});
    auto stats = makeSingleFieldStatsFromDoc(doc, nullptr);
    ASSERT_OK(stats.getStatus());
    ASSERT_EQ(stats.getValue().ndv, 20.0);
    ASSERT_EQ(stats.getValue().mcv.size(), 2U);
    ASSERT_EQ(stats.getValue().headDocsNum, 140U);
    ASSERT_EQ(stats.getValue().totalDocsNum, 1000U);
    ASSERT_EQ(stats.getValue().nonScalarDocsNum, 5U);
    ASSERT_EQ(stats.getValue().nullDocsNum, 7U);
    ASSERT_EQ(stats.getValue().missingDocsNum, 3U);
    ASSERT_EQ(stats.getValue().undefinedDocsNum, 2U);

    const auto [tag, val] = stats::makeInt32Value(1);
    const auto* entry = stats.getValue().findMcv(tag, val);
    ASSERT(entry);
    ASSERT_EQ(entry->estFreq, 100U);
}

TEST(MakeFieldStatsFromDocTest, RejectsCollationEquivalentMcvEntries) {
    const CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);
    auto doc = makeSingleFieldDoc(
        {makeMcvEntry(BSON("" << "alpha"), 1, 0), makeMcvEntry(BSON("" << "ALPHA"), 1, 0)},
        1,
        {.totalDocs = 2});
    doc.setCollation(collator.getSpec());
    ASSERT_EQ(makeSingleFieldStatsFromDoc(doc, &collator).getStatus().code(), ErrorCodes::BadValue);
}

TEST(MakeFieldStatsFromDocTest, TreatsAbsentTypeCountsAsZero) {
    auto doc = makeSingleFieldDoc({}, 5, {.totalDocs = 100});
    auto basic = doc.getBasicStatistics();
    basic.setTypeCount({});
    doc.setBasicStatistics(std::move(basic));
    auto stats = makeSingleFieldStatsFromDoc(doc, nullptr);
    ASSERT_OK(stats.getStatus());
    ASSERT_EQ(stats.getValue().nullDocsNum, 0U);
    ASSERT_EQ(stats.getValue().undefinedDocsNum, 0U);
}

TEST(MakeFieldStatsFromDocTest, TreatsAbsentMcvSketchAsEmpty) {
    auto doc = makeSingleFieldDoc({}, 5, {.totalDocs = 100});
    doc.setMcvSketch(boost::none);
    auto stats = makeSingleFieldStatsFromDoc(doc, nullptr);
    ASSERT_OK(stats.getStatus());
    ASSERT_TRUE(stats.getValue().mcv.empty());
    ASSERT_EQ(stats.getValue().headDocsNum, 0U);
    ASSERT_EQ(stats.getValue().ndv, 5.0);
    ASSERT_EQ(stats.getValue().residualNdv(), 5.0);
    ASSERT_EQ(stats.getValue().residualDocsNum(), 100.0);
}

// Returns a statistics document over 'fieldPaths' with one NDV sketch per value of 'ndvs'.
CompoundFieldStatsDoc makeCompositeDoc(std::vector<std::string> fieldPaths,
                                       std::vector<std::int64_t> ndvs,
                                       const DocCounters& counters = {}) {
    std::vector<NdvSketch> sketches;
    for (const auto ndv : ndvs) {
        sketches.push_back(makeNdvSketch(ndv));
    }
    CompoundFieldStatsDoc doc;
    doc.set_id(makeFieldStatsId(UUID::gen(), std::move(fieldPaths), nullptr));
    doc.setSchemaVersion(kFieldStatsSchemaVersion);
    doc.setCollectedAt(Date_t::now());
    doc.setCollation(CollationSpec::kSimpleCollation);
    doc.setDocumentCount(counters.totalDocs);
    doc.setNdvSketches(std::move(sketches));
    return doc;
}

TEST(MakeFieldStatsFromDocTest, ConvertsCompoundDoc) {
    // Three fields persist 5 NDV sketches, kept in sketch order. Only the document count is
    // carried over.
    auto stats = makeCompoundFieldStatsFromDoc(
        makeCompositeDoc({"a", "b", "c"}, {50, 48, 49, 47, 45}, {.totalDocs = 100}), 3);
    ASSERT_OK(stats.getStatus());
    ASSERT_EQ(stats.getValue().totalDocsNum, 100U);
    ASSERT_EQ(stats.getValue().ndvs.size(), 5U);
    ASSERT_EQ(stats.getValue().ndvs[0], 50.0);
    ASSERT_EQ(stats.getValue().ndvs[1], 48.0);
    ASSERT_EQ(stats.getValue().ndvs[2], 49.0);
    ASSERT_EQ(stats.getValue().ndvs[3], 47.0);
    ASSERT_EQ(stats.getValue().ndvs[4], 45.0);
}

TEST(MakeFieldStatsFromDocTest, CapsNdvs) {
    // The single and compound conversions cap separately; CompoundFieldStatsCapTest covers the
    // capped compound values.
    auto single =
        makeSingleFieldStatsFromDoc(makeSingleFieldDoc({}, 200, {.totalDocs = 100}), nullptr);
    ASSERT_OK(single.getStatus());
    ASSERT_EQ(single.getValue().ndv, 100.0);
    auto compound = makeCompoundFieldStatsFromDoc(
        makeCompositeDoc({"a", "b"}, {200, 150, 39, 50}, {.totalDocs = 100}), 2);
    ASSERT_OK(compound.getStatus());
    ASSERT_EQ(compound.getValue().ndvs[0], 100.0);
}

TEST(MakeFieldStatsFromDocTest, RejectsInvalidDocs) {
    // A compound document covers 2 to kMaxFieldStatsFields fields.
    const auto twoFields = makeCompositeDoc({"a", "b"}, {40, 38, 39, 37});
    ASSERT_NOT_OK(makeCompoundFieldStatsFromDoc(twoFields, 1).getStatus());
    ASSERT_NOT_OK(makeCompoundFieldStatsFromDoc(
                      makeCompositeDoc({"a", "b", "c", "d"}, {50, 48, 49, 47, 46, 45}), 4)
                      .getStatus());

    // A compound document needs n + 2 NDV sketches for the requested n fields.
    ASSERT_NOT_OK(makeCompoundFieldStatsFromDoc(twoFields, 3).getStatus());

    // A single-field document needs an NDV sketch.
    auto noNdv = makeSingleFieldDoc({}, 1);
    noNdv.setNdvSketch(boost::none);
    ASSERT_NOT_OK(makeSingleFieldStatsFromDoc(noNdv, nullptr).getStatus());

    // An err above estFreq is not a valid MCV entry.
    ASSERT_NOT_OK(makeSingleFieldStatsFromDoc(
                      makeSingleFieldDoc({makeMcvEntry(BSON("" << 1), 5, 6)}, 1), nullptr)
                      .getStatus());
    // Each conversion checks its result with validate().
    ASSERT_NOT_OK(makeCompoundFieldStatsFromDoc(makeCompositeDoc({"a", "b"}, {40, -1, 39, 37}), 2)
                      .getStatus());
    ASSERT_NOT_OK(
        makeSingleFieldStatsFromDoc(
            makeSingleFieldDoc({}, 1, {.totalDocs = 100, .nullDocs = 60, .undefinedDocs = 50}),
            nullptr)
            .getStatus());
}

TEST(MakeFieldStatsFromDocTest, RejectsMcvCountsAboveTotalDocs) {
    // An estimate above the collection size is not a valid count.
    ASSERT_NOT_OK(
        makeSingleFieldStatsFromDoc(
            makeSingleFieldDoc({makeMcvEntry(BSON("" << 1), 101, 0)}, 1, {.totalDocs = 100}),
            nullptr)
            .getStatus());
    // Each estimate fits, but their lower bounds sum to more than the collection size.
    const auto aboveTotalDocs =
        makeSingleFieldDoc({makeMcvEntry(BSON("" << 1), 60, 0), makeMcvEntry(BSON("" << 2), 50, 0)},
                           2,
                           {.totalDocs = 100});
    ASSERT_NOT_OK(makeSingleFieldStatsFromDoc(aboveTotalDocs, nullptr).getStatus());
    // Three estimates near INT64_MAX would wrap a 64-bit sum back below 'totalDocs' if the sum
    // were only checked at the end.
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    const auto overflowingCounts = makeSingleFieldDoc({makeMcvEntry(BSON("" << 1), kMax, 0),
                                                       makeMcvEntry(BSON("" << 2), kMax, 0),
                                                       makeMcvEntry(BSON("" << 3), kMax, 0)},
                                                      3,
                                                      {.totalDocs = kMax});
    ASSERT_NOT_OK(makeSingleFieldStatsFromDoc(overflowingCounts, nullptr).getStatus());
}

// The counters of BasicStatistics, which must not be negative.
const char* const kBasicCounters[] = {"documentCount",
                                      "trueCount",
                                      "falseCount",
                                      "nanCount",
                                      "emptyArrayCount",
                                      "missingCount",
                                      "nonScalarCount"};

// Returns a serialized document with 'basicStatistics' replaced by the given sub-document.
BSONObj withBasicStatistics(const BSONObj& basic) {
    return makeStatsDoc()
        .toBSON()
        .removeField("basicStatistics")
        .addField(BSON("basicStatistics" << basic).firstElement());
}

class BasicStatisticsCounterTest : public ::testing::TestWithParam<const char*> {};

TEST_P(BasicStatisticsCounterTest, RejectsNegativeCount) {
    const auto basic = makeStatsDoc()
                           .getBasicStatistics()
                           .toBSON()
                           .removeField(GetParam())
                           .addField(BSON(GetParam() << -1LL).firstElement());
    ASSERT_THROWS_CODE(SingleFieldStatsDoc::parse(withBasicStatistics(basic),
                                                  IDLParserContext("SingleFieldStatsDoc")),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST_P(BasicStatisticsCounterTest, RejectsMissingCount) {
    const auto basic = makeStatsDoc().getBasicStatistics().toBSON().removeField(GetParam());
    ASSERT_THROWS_CODE(SingleFieldStatsDoc::parse(withBasicStatistics(basic),
                                                  IDLParserContext("SingleFieldStatsDoc")),
                       DBException,
                       ErrorCodes::IDLFailedToParse);
}

INSTANTIATE_TEST_SUITE_P(BasicCounters,
                         BasicStatisticsCounterTest,
                         ::testing::ValuesIn(kBasicCounters));

TEST(SingleFieldStatsDocTest, RejectsNegativeTypeCount) {
    const auto frequency = BSON("typeName" << "Null" << "count" << -1LL);
    const auto basic = makeStatsDoc()
                           .getBasicStatistics()
                           .toBSON()
                           .removeField("typeCount")
                           .addField(BSON("typeCount" << BSON_ARRAY(frequency)).firstElement());
    ASSERT_THROWS_CODE(SingleFieldStatsDoc::parse(withBasicStatistics(basic),
                                                  IDLParserContext("SingleFieldStatsDoc")),
                       DBException,
                       ErrorCodes::BadValue);
}

class SingleFieldRequiredFieldTest : public ::testing::TestWithParam<const char*> {};

TEST_P(SingleFieldRequiredFieldTest, RejectsMissingField) {
    ASSERT_THROWS_CODE(SingleFieldStatsDoc::parse(makeStatsDoc().toBSON().removeField(GetParam()),
                                                  IDLParserContext("SingleFieldStatsDoc")),
                       DBException,
                       ErrorCodes::IDLFailedToParse);
}

INSTANTIATE_TEST_SUITE_P(
    RequiredFields,
    SingleFieldRequiredFieldTest,
    ::testing::Values("_id", "schemaVersion", "collectedAt", "collation", "basicStatistics"));

class CompoundRequiredFieldTest : public ::testing::TestWithParam<const char*> {};

TEST_P(CompoundRequiredFieldTest, RejectsMissingField) {
    ASSERT_THROWS_CODE(
        CompoundFieldStatsDoc::parse(makeCompoundStatsDoc().toBSON().removeField(GetParam()),
                                     IDLParserContext("CompoundFieldStatsDoc")),
        DBException,
        ErrorCodes::IDLFailedToParse);
}

INSTANTIATE_TEST_SUITE_P(RequiredFields,
                         CompoundRequiredFieldTest,
                         ::testing::Values("_id",
                                           "schemaVersion",
                                           "collectedAt",
                                           "collation",
                                           "documentCount",
                                           "ndvSketches"));

TEST(CompoundFieldStatsDocTest, RejectsNegativeDocumentCount) {
    const auto bson = makeCompoundStatsDoc()
                          .toBSON()
                          .removeField("documentCount")
                          .addField(BSON("documentCount" << -1LL).firstElement());
    ASSERT_THROWS_CODE(
        CompoundFieldStatsDoc::parse(bson, IDLParserContext("CompoundFieldStatsDoc")),
        DBException,
        ErrorCodes::BadValue);
}

}  // namespace
}  // namespace mongo::ce
