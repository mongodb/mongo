// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/replicated_fast_count_streaming_oplog_delta_accumulator.h"

#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/storage/ident.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <limits>
#include <list>
#include <string>
#include <utility>
#include <vector>

namespace mongo::replicated_fast_count {
namespace {
using namespace std::literals::string_view_literals;
using test_helpers::makeContainerOplogEntry;

class StreamingOplogDeltaAccumulatorTest : public CatalogTestFixture {
protected:
    static constexpr int64_t kTestTerm = 1;

    repl::OpTime opTimeAt(Timestamp ts) const {
        return repl::OpTime(ts, kTestTerm);
    }

    /**
     * Builds a partial applyOps oplog entry (partialTxn: true) at 'ts' whose single inner
     * op is an insert of 'sizeDelta' bytes into 'coll'. 'prevOpTime' links this entry into
     * a chained-transaction sequence: pass repl::OpTime{} for the first entry in a chain,
     * or the opTime of the preceding partial entry for continuations.
     */
    repl::OplogEntry makePartialApplyOpsEntry(Timestamp ts,
                                              const test_helpers::NsAndUUID& coll,
                                              int32_t sizeDelta,
                                              repl::OpTime prevOpTime) {
        BSONObj innerOp = BSON("op" << "i"
                                    << "ns" << coll.nss.ns_forTest() << "ui" << coll.uuid << "o"
                                    << BSONObj() << "m" << BSON("sz" << sizeDelta));
        BSONObj oField = BSON("applyOps" << BSON_ARRAY(innerOp) << "partialTxn" << true);
        return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
            .opTime = opTimeAt(ts),
            .opType = repl::OpTypeEnum::kCommand,
            .nss = NamespaceString::kAdminCommandNamespace,
            .oField = oField,
            .wallClockTime = Date_t::now(),
            .prevWriteOpTimeInTransaction = prevOpTime,
        }};
    }

    OplogScanResult runAccumulator(StreamingOplogDeltaAccumulator::Options opts,
                                   std::list<repl::OplogEntry> entries) {
        test_helpers::OplogCursorMock cursor(std::move(entries));
        StreamingOplogDeltaAccumulator acc(std::move(opts));
        while (auto rec = cursor.next()) {
            acc.consumeRecord(*rec);
        }
        return acc.finish();
    }

    // Feeds an arbitrary BSON record straight to consumeRecord, bypassing the cursor + OplogEntry
    // round-trip. Used by the fast-lane tests that need to construct deliberately malformed or
    // hand-shaped raw entries (e.g. non-string `op`, custom `tid` field).
    OplogScanResult runAccumulatorRaw(StreamingOplogDeltaAccumulator::Options opts,
                                      const std::vector<BSONObj>& rawRecords) {
        StreamingOplogDeltaAccumulator acc(std::move(opts));
        int64_t rid = 1;
        for (const auto& raw : rawRecords) {
            Record rec{RecordId(rid++), RecordData(raw.objdata(), raw.objsize())};
            acc.consumeRecord(rec);
        }
        return acc.finish();
    }

    // Convenience overloads for tests that only assert on per-collection deltas. Strips the oplog's
    // own self-delta from the result.
    OplogScanResult runAccumulator(std::list<repl::OplogEntry> entries) {
        auto result = runAccumulator({.oplogUuid = oplogUuid}, std::move(entries));
        result.deltas.erase(oplogUuid);
        return result;
    }

    OplogScanResult runAccumulatorRaw(const std::vector<BSONObj>& rawRecords) {
        auto result = runAccumulatorRaw({.oplogUuid = oplogUuid}, rawRecords);
        result.deltas.erase(oplogUuid);
        return result;
    }

    // Builds a noop (`n`) oplog BSON without `m` or `ui` — Layer 1 returns kCountedNoDelta and
    // advances lastTimestamp without recording any delta.
    BSONObj makeNoopBson(Timestamp ts) {
        return repl::DurableOplogEntry{
            repl::DurableOplogEntryParams{
                .opTime = opTimeAt(ts),
                .opType = repl::OpTypeEnum::kNoop,
                .nss = NamespaceString::createNamespaceString_forTest("test", "$cmd"),
                .oField = BSON("msg" << "noop"),
                .wallClockTime = Date_t::now(),
            }}
            .toBSON()
            .getOwned();
    }

    // Builds the o2 of a repairReplicatedMetadata no-op entry.
    BSONObj makeRepairO2(const test_helpers::NsAndUUID& coll,
                         int64_t sz,
                         int64_t ct,
                         boost::optional<CollectionHash> hDiff = boost::none) {
        BSONObjBuilder m;
        m.append("sz", sz);
        m.append("ct", ct);
        if (hDiff) {
            m << "hDiff" << *hDiff;
        }
        return BSON("type" << "repairReplicatedMetadata"
                           << "uuid" << coll.uuid << "m" << m.obj());
    }

    // Builds a noop (`n`) oplog BSON carrying the supplied `o2`, mirroring the
    // repairReplicatedMetadata entry shape: {op: "n", o: {msg: ...}, o2: {...}}.
    BSONObj makeNoopWithO2Bson(Timestamp ts, BSONObj o2) {
        return repl::DurableOplogEntry{
            repl::DurableOplogEntryParams{
                .opTime = opTimeAt(ts),
                .opType = repl::OpTypeEnum::kNoop,
                .nss = NamespaceString(),
                .oField = BSON("msg" << "Repairing collection's replicated metadata with diffs"),
                .o2Field = std::move(o2),
                .wallClockTime = Date_t::now(),
            }}
            .toBSON()
            .getOwned();
    }

    // Builds a `c` (command) oplog BSON whose first o-field is a known no-delta command
    // (createIndexes). Layer 1 returns kCountedNoDelta.
    BSONObj makeUnrelatedCommandBson(Timestamp ts) {
        return repl::DurableOplogEntry{
            repl::DurableOplogEntryParams{
                .opTime = opTimeAt(ts),
                .opType = repl::OpTypeEnum::kCommand,
                .nss = collA.nss.getCommandNS(),
                .uuid = collA.uuid,
                .oField = BSON("createIndexes" << collA.nss.coll() << "v" << 2 << "key"
                                               << BSON("a" << 1) << "name" << "a_1"),
                .wallClockTime = Date_t::now(),
            }}
            .toBSON()
            .getOwned();
    }

    // Builds a renameCollection oplog BSON of collA onto collB, dropping collB if `dropTarget`.
    BSONObj makeRenameBson(Timestamp ts, bool dropTarget) {
        BSONObjBuilder o;
        o.append("renameCollection", collA.nss.ns_forTest());
        o.append("to", collB.nss.ns_forTest());
        o.append("stayTemp", false);
        if (dropTarget) {
            collB.uuid.appendToBuilder(&o, "dropTarget");
        }
        return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
                                           .opTime = opTimeAt(ts),
                                           .opType = repl::OpTypeEnum::kCommand,
                                           .nss = collA.nss.getCommandNS(),
                                           .uuid = collA.uuid,
                                           .oField = o.obj(),
                                           .wallClockTime = Date_t::now(),
                                       }}
            .toBSON()
            .getOwned();
    }

    // Builds a container op (ci/cu/cd) oplog BSON. `containerIdent` is written to the top-level
    // `container` field that Layer 1 reads to decide whether to skip the entry.
    BSONObj makeContainerOpBson(Timestamp ts,
                                std::string_view opStr,
                                std::string_view containerIdent) {
        BSONObjBuilder b;
        b.append("op", opStr);
        b.append("ns", collA.nss.ns_forTest());
        collA.uuid.appendToBuilder(&b, "ui");
        b.append("ts", ts);
        b.append("t", kTestTerm);
        b.append("v", repl::DurableOplogEntry::kOplogVersion);
        b.append("wall", Date_t::now());
        b.append("o", BSONObj());
        b.append("container", containerIdent);
        return b.obj();
    }

    // Builds a raw CRUD oplog BSON with explicit control over which fields are present and what
    // shape `m` and `sz` take. Used to exercise the Layer 2 fall-through branches.
    BSONObj makeRawCrudBson(Timestamp ts,
                            std::string_view opStr,
                            const NamespaceString& nss,
                            boost::optional<UUID> uuid,
                            boost::optional<BSONObj> mField) {
        BSONObjBuilder b;
        b.append("op", opStr);
        b.append("ns", nss.ns_forTest());
        if (uuid) {
            uuid->appendToBuilder(&b, "ui");
        }
        b.append("ts", ts);
        b.append("t", kTestTerm);
        b.append("v", repl::DurableOplogEntry::kOplogVersion);
        b.append("wall", Date_t::now());
        b.append("o", BSON("_id" << 1));
        b.append("o2", BSON("_id" << 1));
        if (mField) {
            b.append("m", *mField);
        }
        return b.obj();
    }

    // Builds a non-partial applyOps oplog BSON with the supplied inner ops. Set `prepare=true`
    // to mark it as a prepare entry (Layer 2.5 short-circuits to kProcessed{0}).
    BSONObj makeApplyOpsBson(Timestamp ts, BSONArray innerOps, bool prepare = false) {
        BSONObjBuilder oBuilder;
        oBuilder.append("applyOps", innerOps);
        if (prepare) {
            oBuilder.append("prepare", true);
        }
        return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
                                           .opTime = opTimeAt(ts),
                                           .opType = repl::OpTypeEnum::kCommand,
                                           .nss = NamespaceString::kAdminCommandNamespace,
                                           .oField = oBuilder.obj(),
                                           .wallClockTime = Date_t::now(),
                                       }}
            .toBSON()
            .getOwned();
    }

    // Builds a commitTransaction oplog BSON. If `mArray` is provided, it is written as the
    // top-level `m` field (array variant of OplogEntrySizeMetadata).
    BSONObj makeCommitTxnBson(Timestamp ts, boost::optional<BSONArray> mArray) {
        BSONObjBuilder b;
        b.append("op", "c");
        b.append("ns", NamespaceString::kAdminCommandNamespace.ns_forTest());
        b.append("ts", ts);
        b.append("t", kTestTerm);
        b.append("v", repl::DurableOplogEntry::kOplogVersion);
        b.append("wall", Date_t::now());
        b.append("o", BSON("commitTransaction" << 1));
        if (mArray) {
            b.append("m", *mArray);
        }
        return b.obj();
    }

    // Builds a raw insert inner-op BSON for use inside an applyOps array.
    BSONObj makeInnerInsertBson(const test_helpers::NsAndUUID& coll,
                                int32_t sizeDelta,
                                boost::optional<CollectionHash> hash = boost::none) {
        BSONObjBuilder m;
        m.append("sz", sizeDelta);
        if (hash) {
            m << "h" << *hash;
        }
        return BSON("op" << "i"
                         << "ns" << coll.nss.ns_forTest() << "ui" << coll.uuid << "o"
                         << BSON("_id" << 1) << "m" << m.obj());
    }

    // Builds a raw container op (ci/cu/cd) inner-op BSON for use inside an applyOps array.
    BSONObj makeInnerContainerOpBson(std::string_view opStr, std::string_view containerIdent) {
        BSONObjBuilder b;
        b.append("op", opStr);
        b.append("container", containerIdent);
        b.append("o", BSON("k" << 1));
        return b.obj();
    }

    test_helpers::NsAndUUID collA = {.nss = NamespaceString::createNamespaceString_forTest(
                                         "streaming_accumulator_test", "collA"),
                                     .uuid = UUID::gen()};
    test_helpers::NsAndUUID collB = {.nss = NamespaceString::createNamespaceString_forTest(
                                         "streaming_accumulator_test", "collB"),
                                     .uuid = UUID::gen()};
    const UUID oplogUuid = UUID::gen();
};

TEST_F(StreamingOplogDeltaAccumulatorTest, EmptyStream_NoLastTimestampNoDeltas) {
    const auto result = runAccumulator({});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, SingleEntry_AccumulatesAndAdvancesTimestamp) {
    const Timestamp ts{1, 5};
    const auto result = runAccumulator(
        {test_helpers::makeOplogEntry(ts, collA, repl::OpTypeEnum::kInsert, /*sizeDelta=*/10)});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.size, 10);
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.count, 1);
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, MultipleEntries_LastTimestampIsLatestNonInternalEntry) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const Timestamp ts3{1, 3};
    const auto result =
        runAccumulator({test_helpers::makeOplogEntry(ts1, collA, repl::OpTypeEnum::kInsert, 10),
                        test_helpers::makeOplogEntry(ts2, collA, repl::OpTypeEnum::kInsert, 20),
                        test_helpers::makeOplogEntry(ts3, collB, repl::OpTypeEnum::kInsert, 30)});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.size, 30);
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.count, 2);
    ASSERT_TRUE(result.deltas.contains(collB.uuid));
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.size, 30);
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.count, 1);
    EXPECT_EQ(result.lastTimestamp, ts3);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, OplogUuid_TracksRawBytesAcrossAllRecords) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    auto entry1 = test_helpers::makeOplogEntry(ts1, collA, repl::OpTypeEnum::kInsert, 10);
    auto entry2 = test_helpers::makeOplogEntry(ts2, collA, repl::OpTypeEnum::kInsert, 20);
    const int64_t expectedBytes =
        entry1.getEntry().toBSON().objsize() + entry2.getEntry().toBSON().objsize();
    const auto result =
        runAccumulator({.oplogUuid = oplogUuid}, {std::move(entry1), std::move(entry2)});
    ASSERT_TRUE(result.deltas.contains(oplogUuid));
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.size, expectedBytes);
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.count, 2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, OplogUuid_TrackedEvenForInternalEntries) {
    const Timestamp ts1{1, 1};
    auto entry = makeContainerOplogEntry(
        ts1, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert);
    const int64_t expectedBytes = entry.getEntry().toBSON().objsize();
    const auto result = runAccumulator({.oplogUuid = oplogUuid}, {std::move(entry)});
    ASSERT_TRUE(result.deltas.contains(oplogUuid));
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.size, expectedBytes);
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.count, 1);
    EXPECT_FALSE(result.lastTimestamp);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, InternalOnly_NoLastTimestamp) {
    const Timestamp ts1{1, 1};
    const auto result = runAccumulator({makeContainerOplogEntry(
        ts1, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert)});
    EXPECT_FALSE(result.lastTimestamp);
    EXPECT_TRUE(result.deltas.empty());
}

TEST_F(StreamingOplogDeltaAccumulatorTest, InternalThenUser_LastTimestampIsUserEntry) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const auto result = runAccumulator(
        {makeContainerOplogEntry(
             ts1, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert),
         test_helpers::makeOplogEntry(ts2, collA, repl::OpTypeEnum::kInsert, 50)});
    EXPECT_EQ(result.lastTimestamp, ts2);
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.size, 50);
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.count, 1);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, UserThenInternal_LastTimestampDoesNotRegress) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const auto result = runAccumulator(
        {test_helpers::makeOplogEntry(ts1, collA, repl::OpTypeEnum::kInsert, 50),
         makeContainerOplogEntry(
             ts2, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert)});
    // Internal entry must not advance lastTimestamp past the latest non-internal entry.
    EXPECT_EQ(result.lastTimestamp, ts1);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, Checkpoint_ErasesOplogUuidWhenOnlyInternalEntries) {
    const Timestamp ts1{1, 1};
    const auto result = runAccumulator(
        {.isCheckpoint = true, .oplogUuid = oplogUuid},
        {makeContainerOplogEntry(
            ts1, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, Checkpoint_KeepsOplogUuidWhenUserEntriesPresent) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    auto fastCountEntry = makeContainerOplogEntry(
        ts1, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert);
    auto userEntry = test_helpers::makeOplogEntry(ts2, collA, repl::OpTypeEnum::kInsert, 50);
    const int64_t expectedOplogBytes =
        fastCountEntry.getEntry().toBSON().objsize() + userEntry.getEntry().toBSON().objsize();
    const auto result = runAccumulator({.isCheckpoint = true, .oplogUuid = oplogUuid},
                                       {std::move(fastCountEntry), std::move(userEntry)});
    ASSERT_TRUE(result.deltas.contains(oplogUuid));
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.size, expectedOplogBytes);
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.count, 2);
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, NonCheckpoint_KeepsOplogUuidEvenWithNoUserEntries) {
    const Timestamp ts1{1, 1};
    auto entry = makeContainerOplogEntry(
        ts1, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert);
    const int64_t expectedBytes = entry.getEntry().toBSON().objsize();
    const auto result =
        runAccumulator({.isCheckpoint = false, .oplogUuid = oplogUuid}, {std::move(entry)});
    ASSERT_TRUE(result.deltas.contains(oplogUuid));
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.size, expectedBytes);
    EXPECT_EQ(result.deltas.at(oplogUuid).metadata.sizeCount.count, 1);
    EXPECT_FALSE(result.lastTimestamp);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, PartialTxn_FollowedByNonApplyOps_ChainDiscarded) {
    // Verifies that a partial applyOps entry (partialTxn=true) that is interrupted by a
    // non-applyOps entry is implicitly aborted: the partial chain's accumulated deltas are
    // discarded and only the non-applyOps entry's delta appears in the result.
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const auto result = runAccumulator(
        {makePartialApplyOpsEntry(ts1, collA, /*sizeDelta=*/100, repl::OpTime{}),
         test_helpers::makeOplogEntry(ts2, collB, repl::OpTypeEnum::kInsert, /*sizeDelta=*/70)});
    // collA's partial chain is discarded when the non-applyOps entry interrupts it.
    EXPECT_FALSE(result.deltas.contains(collA.uuid));
    // The regular insert for collB is counted normally.
    ASSERT_TRUE(result.deltas.contains(collB.uuid));
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.size, 70);
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.count, 1);
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, PartialTxn_AtEndOfStream_Discarded) {
    // Verifies that a partial chain that reaches end-of-stream without a terminal applyOps
    // contributes no deltas (the transaction never committed within the scanned range).
    // lastTimestamp is still advanced because the partial entries were physically scanned.
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const auto result =
        runAccumulator({makePartialApplyOpsEntry(ts1, collA, /*sizeDelta=*/100, repl::OpTime{}),
                        makePartialApplyOpsEntry(ts2, collA, /*sizeDelta=*/200, opTimeAt(ts1))});
    EXPECT_FALSE(result.deltas.contains(collA.uuid));
    // lastTimestamp advances to the last scanned entry even though its delta is not yet visible.
    EXPECT_EQ(result.lastTimestamp, ts2);
}

// ---------- Fast-lane focused tests ----------
//
// The tests below exercise the Layer 1 / Layer 2 / Layer 2.5 fast lanes in
// `consumeRecord`. Each test targets a specific branch in `classifyForFastLane`,
// `tryRecordFastCrud`, `tryFastApplyOps`, or `tryFastCommitTxn` that the higher-level scan tests
// cover only incidentally.

// ----- Layer 1: classifyForFastLane / kCountedNoDelta -----

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_Noop_AdvancesTimestampNoDeltas) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw({makeNoopBson(ts)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_UnrelatedCommand_AdvancesTimestampNoDeltas) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw({makeUnrelatedCommandBson(ts)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_ContainerOpOnUserIdent_AdvancesTimestamp) {
    // ci/cu/cd targeting a non-fast-count ident are still counted-no-delta (ts advances).
    const Timestamp ts{1, 1};
    const auto result =
        runAccumulatorRaw({makeContainerOpBson(ts, "ci"sv, "collection-user-ident"sv)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_ContainerOpOnFastCountIdent_NoTimestampAdvance) {
    // ci/cu/cd targeting a replicated-fast-count ident are internal writes; Layer 1 returns
    // kFastCountStoreSkip so lastTimestamp must NOT advance (avoids feedback loop on the
    // checkpoint store itself). The container field stores the ident string, not the namespace.
    const Timestamp ts{1, 1};
    const auto result =
        runAccumulatorRaw({makeContainerOpBson(ts, "ci"sv, ident::kFastCountMetadataStore)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp);
}

// ----- Layer 1: classifyForFastLane / kFastCountStoreSkip via ns -----

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_DirectCrudOnFastCountStore_NoTimestampAdvance) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulator({test_helpers::makeContainerOplogEntry(
        ts, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp);
}

// ----- Layer 1: classifyForFastLane / ts validation -----

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_MalformedTsCrud_FallsThroughToLayer3) {
    // SERVER-131366: an entry whose `ts` is not a timestamp must never be processed by a fast
    // lane. Layer 1 routes it to Layer 3, whose IDL parser rejects the malformed `ts` instead of
    // silently counting the entry as processed.
    BSONObjBuilder b;
    b.append("op", "i");
    b.append("ns", collA.nss.ns_forTest());
    collA.uuid.appendToBuilder(&b, "ui");
    b.append("ts", "notatimestamp");
    b.append("t", kTestTerm);
    b.append("v", repl::DurableOplogEntry::kOplogVersion);
    b.append("wall", Date_t::now());
    b.append("o", BSON("_id" << 1));
    b.append("m", BSON("sz" << 10));
    ASSERT_THROWS(runAccumulatorRaw({b.obj()}), DBException);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_MissingTsNoop_FallsThroughToLayer3) {
    // Same contract for the kCountedNoDelta lane: a noop entry with no `ts` at all falls to
    // Layer 3, which surfaces the missing required field.
    BSONObjBuilder b;
    b.append("op", "n");
    b.append("ns", NamespaceString::createNamespaceString_forTest("test", "$cmd").ns_forTest());
    b.append("t", kTestTerm);
    b.append("v", repl::DurableOplogEntry::kOplogVersion);
    b.append("wall", Date_t::now());
    b.append("o", BSON("msg" << "noop"));
    ASSERT_THROWS(runAccumulatorRaw({b.obj()}), DBException);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_FastCountStoreSkipWithMalformedTs_FallsThroughToLayer3) {
    // Even kFastCountStoreSkip is guarded: a container op on the fast-count ident with a
    // malformed `ts` is no longer silently skipped, it is routed to Layer 3.
    BSONObjBuilder b;
    b.append("op", "ci");
    b.append("ns", collA.nss.ns_forTest());
    collA.uuid.appendToBuilder(&b, "ui");
    b.append("ts", 12345);
    b.append("t", kTestTerm);
    b.append("v", repl::DurableOplogEntry::kOplogVersion);
    b.append("wall", Date_t::now());
    b.append("o", BSONObj());
    b.append("container", ident::kFastCountMetadataStore);
    ASSERT_THROWS(runAccumulatorRaw({b.obj()}), DBException);
}

// ----- Layer 2: tryRecordFastCrud shape handling -----

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudMissingM_NoDeltas) {
    // CRUD entry without `m` size metadata is treated as no-delta. ts still advances.
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts, "i"sv, collA.nss, collA.uuid, /*mField=*/boost::none)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudWithHash_FoldsHashIntoDelta) {
    // The fast lane reads `h` off the size metadata with no feature-flag check, matching Layer 3.
    const Timestamp ts{1, 1};
    constexpr CollectionHash hash{0x0123456789abcdef};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10 << "h" << hash))});

    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 10, .count = 1}));
    EXPECT_EQ(hash, result.deltas.at(collA.uuid).metadata.hash);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_TwoCrudEntries_XorsHashesForOneCollection) {
    // Two operations on one collection fold together with XOR.
    constexpr CollectionHash hash1{0x0123456789abcdef};
    constexpr CollectionHash hash2{0x1122334455667788};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(
             Timestamp{1, 1}, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10 << "h" << hash1)),
         makeRawCrudBson(
             Timestamp{1, 2}, "i"sv, collA.nss, collA.uuid, BSON("sz" << 20 << "h" << hash2))});

    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 30, .count = 2}));
    EXPECT_EQ(hash1 ^ hash2, result.deltas.at(collA.uuid).metadata.hash);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_ApplyOpsInnerOpWithHash_FoldsHashIntoDelta) {
    // Layer 2.5 routes each inner op through the same fast CRUD path, so inner hashes fold too.
    const Timestamp ts{1, 1};
    constexpr CollectionHash hash1{0x0123456789abcdef};
    constexpr CollectionHash hash2{0x1122334455667788};
    const auto result =
        runAccumulatorRaw({makeApplyOpsBson(ts,
                                            BSON_ARRAY(makeInnerInsertBson(collA, 10, hash1)
                                                       << makeInnerInsertBson(collA, 20, hash2)))});

    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 30, .count = 2}));
    EXPECT_EQ(hash1 ^ hash2, result.deltas.at(collA.uuid).metadata.hash);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudIneligibleNamespace_NoDeltas) {
    // local.* is ineligible for replicated fast count. Layer 2's `isFastCountEligibleNonStore`
    // check skips the delta but still counts the entry as processed (ts advances).
    const auto localNss =
        NamespaceString::createNamespaceString_forTest("local", "rs.oplog.rs.archive");
    const Timestamp ts{1, 1};
    const auto result =
        runAccumulatorRaw({makeRawCrudBson(ts, "i"sv, localNss, UUID::gen(), BSON("sz" << 10))});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudPresentMAbsentSz_NoDeltasOnInsert) {
    // On insert, SingleOpSizeMetadata without `sz` is treated as no-delta. ts still advances.
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts, "i"sv, collA.nss, collA.uuid, /*mField=*/BSONObj())});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudPresentMAbsentSz_NoDeltasOnUpdate) {
    // On update, SingleOpSizeMetadata without `sz` is treated as no-delta. ts still advances.
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts, "u"sv, collA.nss, collA.uuid, /*mField=*/BSONObj())});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudPresentMAbsentSz_NoDeltasOnDelete) {
    // On delete, SingleOpSizeMetadata without `sz` is treated as no-delta. ts still advances.
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts, "d"sv, collA.nss, collA.uuid, /*mField=*/BSONObj())});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudNonNumericSz_FallsThroughToLayer3) {
    // A non-numeric `sz` is malformed, so the fast lane falls back to Layer 3. Layer 3's IDL parser
    // surfaces the error.
    const Timestamp ts{1, 1};
    ASSERT_THROWS(runAccumulatorRaw({makeRawCrudBson(
                      ts, "i"sv, collA.nss, collA.uuid, BSON("sz" << "notanumber"))}),
                  DBException);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudDoubleHash_FallsThroughToLayer3) {
    // A `h` that is not a BSON long is malformed, so the fast lane falls back to Layer 3. Layer 3's
    // IDL parser surfaces the type error.
    const Timestamp ts{1, 1};
    ASSERT_THROWS(runAccumulatorRaw({makeRawCrudBson(
                      ts, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10 << "h" << 1.5))}),
                  DBException);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairDoubleHashDiff_SkipsRepair) {
    // A `hDiff` that is not a BSON long is malformed, so the fast lane records no repair. The
    // command does not throw, though.
    const Timestamp ts{1, 1};
    const auto o2 =
        BSON("type" << "repairReplicatedMetadata"
                    << "uuid" << collA.uuid << "m" << BSON("sz" << 0 << "hDiff" << 1.5));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairDoubleHashSet_SkipsRepair) {
    // A `hSet` that is not a BSON long is malformed, so the fast lane records no repair. The
    // command does not throw, though.
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata"
                                << "uuid" << collA.uuid << "m" << BSON("sz" << 0 << "hSet" << 1.5));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

// ----- Layer 2.5: tryFastApplyOps applyOps shapes -----

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_PreparedApplyOps_AdvancesTimestampNoDeltas) {
    // A prepare entry holds its deltas until the matching commitTransaction. Layer 2.5 returns
    // kProcessed{0}: ts advances, but no per-uuid deltas are recorded.
    const Timestamp ts{1, 1};
    const auto applyOpsBson =
        makeApplyOpsBson(ts, BSON_ARRAY(makeInnerInsertBson(collA, 100)), /*prepare=*/true);
    const auto result = runAccumulatorRaw({applyOpsBson});
    EXPECT_FALSE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_NonPartialApplyOps_CrudInnerOps_AccumulatesDeltas) {
    const Timestamp ts{1, 1};
    const auto applyOpsBson = makeApplyOpsBson(
        ts, BSON_ARRAY(makeInnerInsertBson(collA, 100) << makeInnerInsertBson(collB, 200)));
    const auto result = runAccumulatorRaw({applyOpsBson});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.size, 100);
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.count, 1);
    ASSERT_TRUE(result.deltas.contains(collB.uuid));
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.size, 200);
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.count, 1);
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_ApplyOpsAllInternalInnerOps_NoTimestampAdvance) {
    // applyOps where every inner op targets the fast-count store maps to kAllInternal: the
    // entry is skipped entirely (no ts advance).
    const Timestamp ts{1, 1};
    const auto applyOpsBson = makeApplyOpsBson(
        ts, BSON_ARRAY(makeInnerContainerOpBson("ci"sv, ident::kFastCountMetadataStore)));
    const auto result = runAccumulatorRaw({applyOpsBson});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_ApplyOpsMixedUserAndInternal_OnlyUserDeltasRecorded) {
    // Mixed inner ops: internal-store inner ops are silently dropped, user-collection inner ops
    // contribute deltas. ts advances because at least one user op was observed.
    const Timestamp ts{1, 1};
    const auto applyOpsBson =
        makeApplyOpsBson(ts,
                         BSON_ARRAY(makeInnerContainerOpBson("ci"sv, ident::kFastCountMetadataStore)
                                    << makeInnerInsertBson(collA, 100)));
    const auto result = runAccumulatorRaw({applyOpsBson});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.size, 100);
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_ApplyOpsInnerNonCrud_FallsThroughToLayer3) {
    // An inner op whose `op` is not in {i,u,d} forces Layer 2.5 to fall through. Layer 3 then
    // parses the entry and processes inner ops via the typed dispatch. For this synthetic
    // applyOps containing a noop inner op, the typed dispatch still produces no deltas because
    // the noop has no size metadata. ts advances.
    const Timestamp ts{1, 1};
    BSONObj innerNoop =
        BSON("op" << "n"
                  << "ns" << collA.nss.ns_forTest() << "o" << BSON("msg" << "noop"));
    const auto applyOpsBson = makeApplyOpsBson(ts, BSON_ARRAY(innerNoop));
    const auto result = runAccumulatorRaw({applyOpsBson});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_ApplyOpsContainerInnerOps_AdvancesTimestampNoDeltas) {
    const Timestamp ts{1, 1};
    const auto applyOpsBson =
        makeApplyOpsBson(ts, BSON_ARRAY(makeInnerContainerOpBson("ci"sv, "internal-sorter-0"sv)));
    const auto result = runAccumulatorRaw({applyOpsBson});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_ApplyOpsAllFastCountIdentContainerOps_NoTimestampAdvance) {
    const Timestamp ts{1, 1};
    const auto applyOpsBson = makeApplyOpsBson(
        ts,
        BSON_ARRAY(makeInnerContainerOpBson("ci"sv, ident::kFastCountMetadataStore)
                   << makeInnerContainerOpBson("cu"sv, ident::kFastCountMetadataStore)));
    const auto result = runAccumulatorRaw({applyOpsBson});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_ApplyOpsMixedFastCountIdentContainerAndUserOp_OnlyUserDeltaRecorded) {
    const Timestamp ts{1, 1};
    const auto applyOpsBson =
        makeApplyOpsBson(ts,
                         BSON_ARRAY(makeInnerContainerOpBson("ci"sv, ident::kFastCountMetadataStore)
                                    << makeInnerInsertBson(collA, 100)));
    const auto result = runAccumulatorRaw({applyOpsBson});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.size, 100);
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.count, 1);
    EXPECT_EQ(result.deltas.size(), 1u);
    EXPECT_EQ(result.lastTimestamp, ts);
}

// ----- Layer 2.5: tryFastCommitTxn shapes -----

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_CommitTxnWithoutSizeMetadata_AdvancesTimestampNoDeltas) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw({makeCommitTxnBson(ts, /*mArray=*/boost::none)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_CommitTxnWithSizeMetadataArray_AccumulatesPerUuidDeltas) {
    // commitTransaction's `m` field is an array of {uuid, sz, ct} (per-collection rollup of the
    // prepared transaction's writes). Layer 2.5 reads it directly and records each entry.
    const Timestamp ts{1, 1};
    BSONArrayBuilder mArr;
    mArr.append(BSON("uuid" << collA.uuid << "sz" << int64_t{300} << "ct" << int64_t{3}));
    mArr.append(BSON("uuid" << collB.uuid << "sz" << int64_t{500} << "ct" << int64_t{5}));
    const auto result = runAccumulatorRaw({makeCommitTxnBson(ts, mArr.arr())});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.size, 300);
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount.count, 3);
    ASSERT_TRUE(result.deltas.contains(collB.uuid));
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.size, 500);
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount.count, 5);
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CommitTxnWithHash_FoldsIntoRunningHash) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    constexpr CollectionHash kHashA{0x1111222233334444ULL};
    constexpr CollectionHash kHashB{0x0102030405060708ULL};

    BSONArrayBuilder mArr;
    mArr.append(
        BSON("uuid" << collA.uuid << "sz" << int64_t{300} << "ct" << int64_t{3} << "h" << kHashB));

    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 100 << "h" << kHashA)),
         makeCommitTxnBson(ts2, mArr.arr())});

    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 400, .count = 4}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, kHashA ^ kHashB);
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CommitTxnWithoutHash_InvalidatesRunningHash) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    constexpr CollectionHash kHashA{0x1111222233334444ULL};

    BSONArrayBuilder mArr;
    mArr.append(BSON("uuid" << collA.uuid << "sz" << int64_t{300} << "ct" << int64_t{3}));

    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 100 << "h" << kHashA)),
         makeCommitTxnBson(ts2, mArr.arr())});

    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 400, .count = 4}));
    EXPECT_FALSE(result.deltas.at(collA.uuid).metadata.hash.has_value());
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CommitTxnInvalidHashType_FallsThroughToLayer3) {
    // A non-numeric `h` is malformed, so Layer 2.5 falls back to Layer 3 and the IDL parser
    // surfaces the error.
    const Timestamp ts{1, 1};
    BSONArrayBuilder mArr;
    mArr.append(BSON("uuid" << collA.uuid << "sz" << int64_t{300} << "ct" << int64_t{3} << "h"
                            << "notanumber"));
    ASSERT_THROWS(runAccumulatorRaw({makeCommitTxnBson(ts, mArr.arr())}), DBException);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_CommitTxnMalformedSecondElement_DoesNotPartiallyMutateDeltas) {
    // m[0] is valid with `h`, while m[1] has a malformed `h`. tryFastCommitTxn must not
    // partially apply m[0] to the output deltas before falling through to Layer 3.
    const Timestamp ts{1, 1};
    constexpr CollectionHash kHashA{0x1111222233334444ULL};

    BSONArrayBuilder mArr;
    mArr.append(
        BSON("uuid" << collA.uuid << "sz" << int64_t{300} << "ct" << int64_t{3} << "h" << kHashA));
    mArr.append(
        BSON("uuid" << collB.uuid << "sz" << int64_t{500} << "ct" << int64_t{5} << "h" << "bad"));

    const BSONObj raw = makeCommitTxnBson(ts, mArr.arr());
    StreamingOplogDeltaAccumulator acc({.oplogUuid = oplogUuid});
    const Record rec{RecordId(1), RecordData(raw.objdata(), raw.objsize())};
    ASSERT_THROWS(acc.consumeRecord(rec), DBException);

    auto result = acc.finish();
    result.deltas.erase(oplogUuid);
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp.has_value());
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_CommitTxnMixedHashPresence_FoldsAndInvalidatesPerUuid) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const Timestamp ts3{1, 3};
    constexpr CollectionHash kHashA1{0x1111222233334444ULL};
    constexpr CollectionHash kHashA2{0x0102030405060708ULL};
    constexpr CollectionHash kHashB1{0x2222333344445555ULL};

    BSONArrayBuilder mArr;
    mArr.append(
        BSON("uuid" << collA.uuid << "sz" << int64_t{300} << "ct" << int64_t{3} << "h" << kHashA2));
    mArr.append(BSON("uuid" << collB.uuid << "sz" << int64_t{500} << "ct" << int64_t{5}));

    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 100 << "h" << kHashA1)),
         makeRawCrudBson(ts2, "i"sv, collB.nss, collB.uuid, BSON("sz" << 200 << "h" << kHashB1)),
         makeCommitTxnBson(ts3, mArr.arr())});

    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 400, .count = 4}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, kHashA1 ^ kHashA2);

    ASSERT_TRUE(result.deltas.contains(collB.uuid));
    EXPECT_EQ(result.deltas.at(collB.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 700, .count = 6}));
    EXPECT_FALSE(result.deltas.at(collB.uuid).metadata.hash.has_value());
    EXPECT_EQ(result.lastTimestamp, ts3);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_CrudHashWithoutSz_FallsThroughToLayer3) {
    // The fast lane requires `sz`, so it must not handle a hash-only entry itself; it falls through
    // so Layer 3 reports it and folds the hash in against a zero size and count delta.
    const Timestamp ts{1, 1};
    constexpr CollectionHash hash{0x0123456789abcdef};
    const auto result =
        runAccumulatorRaw({makeRawCrudBson(ts, "i"sv, collA.nss, collA.uuid, BSON("h" << hash))});

    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 0, .count = 0}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, hash);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepair_RecordsExplicitDiff) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, makeRepairO2(collA, 100, 5))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 100, .count = 5}));
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_NoopRepair_FoldsWithCrudDeltaForSameCollection) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const auto result =
        runAccumulatorRaw({makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10)),
                           makeNoopWithO2Bson(ts2, makeRepairO2(collA, -3, -1))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 7, .count = 0}));
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepair_PreservesExistingHashFromPriorCrud) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    constexpr CollectionHash hash{0x0123456789abcdef};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10 << "h" << hash)),
         makeNoopWithO2Bson(ts2, makeRepairO2(collA, -3, -1))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 7, .count = 0}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, hash);
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepair_RecordsHashDiff) {
    const Timestamp ts{1, 1};
    constexpr CollectionHash hash{0x0123456789abcdef};
    const auto result =
        runAccumulatorRaw({makeNoopWithO2Bson(ts, makeRepairO2(collA, 100, 5, hash))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 100, .count = 5}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, hash);
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairHashOnly_ZeroSizeCount) {
    const Timestamp ts{1, 1};
    constexpr CollectionHash hash{0x0123456789abcdef};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("hDiff" << hash));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 0, .count = 0}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, hash);
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepair_FoldsHashDiffWithPriorCrudHash) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    constexpr CollectionHash crudHash{0x0123456789abcdef};
    constexpr CollectionHash repairHash{0x0011223344556677};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10 << "h" << crudHash)),
         makeNoopWithO2Bson(ts2, makeRepairO2(collA, 0, 0, repairHash))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 10, .count = 1}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, crudHash ^ repairHash);
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepair_ZeroHashDiffIsIdentity) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    constexpr CollectionHash crudHash{0x0123456789abcdef};
    const auto result = runAccumulatorRaw(
        {makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10 << "h" << crudHash)),
         makeNoopWithO2Bson(ts2, makeRepairO2(collA, -3, -1, CollectionHash{0}))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 7, .count = 0}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, crudHash);
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_NoopRepairHashDiff_AbsentWindowHashStaysAbsent) {
    // A hash diff folds by XOR and absence absorbs: a collection whose window hash is absent
    // (here, a CRUD entry carrying `sz` but no `h`) stays absent, so the repair's `hDiff` cannot
    // seed a hash on its own.
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    constexpr CollectionHash repairHash{0x0011223344556677};
    const auto result =
        runAccumulatorRaw({makeRawCrudBson(ts1, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10)),
                           makeNoopWithO2Bson(ts2, makeRepairO2(collA, 0, 0, repairHash))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 10, .count = 1}));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.hash, boost::none);
    EXPECT_EQ(result.lastTimestamp, ts2);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairNonNumericHashDiff_Ignored) {
    // `hDiff` is present but malformed: the whole entry is ignored, even though `sz` is
    // well-formed.
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("sz" << 100 << "hDiff"
                                             << "notanumber"));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

// A set records exactly its value, overriding a nonzero hash already in the window.
TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairHashSet_RecordsSetHash) {
    // Differs from every set value, so a set that folded instead would be caught.
    constexpr CollectionHash priorHash{0x0f0f0f0f0f0f0f0f};
    const std::vector<CollectionHash> setHashes{
        // The hash of an empty collection: XOR with it is the identity, so only the nonzero prior
        // distinguishes a set from a fold, and it must not be mistaken for an omitted field.
        kEmptyCollectionValidationHash,
        CollectionHash{0x0123456789abcdef},
    };
    for (const CollectionHash& setHash : setHashes) {
        const auto result = runAccumulatorRaw(
            {makeRawCrudBson(Timestamp(1, 1),
                             "i"sv,
                             collA.nss,
                             collA.uuid,
                             BSON("sz" << 10 << "h" << priorHash)),
             makeNoopWithO2Bson(Timestamp(1, 2),
                                BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid
                                            << "m" << BSON("hSet" << setHash)))});
        ASSERT_TRUE(result.deltas.contains(collA.uuid)) << setHash.toString();
        const auto& delta = result.deltas.at(collA.uuid);
        EXPECT_EQ(delta.metadata.sizeCount, (CollectionSizeCount{.size = 10, .count = 1}))
            << setHash.toString();
        EXPECT_EQ(delta.metadata.hash, setHash) << setHash.toString();
        EXPECT_EQ(delta.hashUpdateMode, HashUpdateMode::kSet) << setHash.toString();
        EXPECT_EQ(result.lastTimestamp, Timestamp(1, 2)) << setHash.toString();
    }
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_NoopRepairHashSet_OverridesPriorThenFoldsLater) {
    // Whatever the window accumulated before the set (nothing, an absent hash, or a present one)
    // is overridden, and both CRUD hashes and repair diffs after it fold into the set value. Size
    // and count add up across the whole window regardless.
    constexpr CollectionHash setHash{0x0011223344556677};
    constexpr CollectionHash laterCrudHash{0x7766554433221100};
    constexpr CollectionHash laterRepairHash{0x0f0f0f0f0f0f0f0f};
    struct PriorEntry {
        std::string name;
        boost::optional<BSONObj> m;
    };
    const std::vector<PriorEntry> priors{
        {"none", boost::none},
        {"absentHash", BSON("sz" << 10)},
        {"presentHash", BSON("sz" << 10 << "h" << int64_t{0x0123456789abcdef})},
    };
    for (const auto& prior : priors) {
        std::vector<BSONObj> records;
        if (prior.m) {
            records.push_back(
                makeRawCrudBson(Timestamp(1, 1), "i"sv, collA.nss, collA.uuid, *prior.m));
        }
        records.push_back(
            makeNoopWithO2Bson(Timestamp(1, 2),
                               BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid
                                           << "m" << BSON("sz" << 5 << "hSet" << setHash))));
        records.push_back(makeRawCrudBson(Timestamp(1, 3),
                                          "i"sv,
                                          collA.nss,
                                          collA.uuid,
                                          BSON("sz" << 20 << "h" << laterCrudHash)));
        records.push_back(
            makeNoopWithO2Bson(Timestamp(1, 4), makeRepairO2(collA, 0, 0, laterRepairHash)));

        const auto result = runAccumulatorRaw(records);
        ASSERT_TRUE(result.deltas.contains(collA.uuid)) << prior.name;
        const auto& delta = result.deltas.at(collA.uuid);
        const int64_t priorCount = prior.m ? 1 : 0;
        const int64_t priorSize = prior.m ? 10 : 0;
        EXPECT_EQ(delta.metadata.sizeCount,
                  (CollectionSizeCount{.size = priorSize + 5 + 20, .count = priorCount + 1}))
            << prior.name;
        EXPECT_EQ(delta.metadata.hash, setHash ^ laterCrudHash ^ laterRepairHash) << prior.name;
        EXPECT_EQ(delta.hashUpdateMode, HashUpdateMode::kSet) << prior.name;
        EXPECT_EQ(result.lastTimestamp, Timestamp(1, 4)) << prior.name;
    }
}

// A later set overrides an earlier one in the same window.
TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairHashSet_LastSetWins) {
    constexpr CollectionHash firstSet{0x0011223344556677};
    constexpr CollectionHash betweenHash{0x0123456789abcdef};
    constexpr CollectionHash secondSet{0x7766554433221100};
    const auto result = runAccumulatorRaw(
        {makeNoopWithO2Bson(Timestamp(1, 1),
                            BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                        << BSON("hSet" << firstSet))),
         makeRawCrudBson(
             Timestamp(1, 2), "i"sv, collA.nss, collA.uuid, BSON("sz" << 10 << "h" << betweenHash)),
         makeNoopWithO2Bson(Timestamp(1, 3),
                            BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                        << BSON("hSet" << secondSet)))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    const auto& delta = result.deltas.at(collA.uuid);
    EXPECT_EQ(delta.metadata.sizeCount, (CollectionSizeCount{.size = 10, .count = 1}));
    EXPECT_EQ(delta.metadata.hash, secondSet);
    EXPECT_EQ(delta.hashUpdateMode, HashUpdateMode::kSet);
}

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_NoopRepairHashSet_LaterAbsentContributionLeavesHashAbsent) {
    const Timestamp ts1{1, 1};
    const Timestamp ts2{1, 2};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("hSet" << int64_t{0x0011223344556677}));
    const auto result =
        runAccumulatorRaw({makeNoopWithO2Bson(ts1, o2),
                           makeRawCrudBson(ts2, "i"sv, collA.nss, collA.uuid, BSON("sz" << 10))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    const auto& delta = result.deltas.at(collA.uuid);
    EXPECT_EQ(delta.metadata.hash, boost::none);
    EXPECT_EQ(delta.hashUpdateMode, HashUpdateMode::kSet);
}

// A set on a collection created in the same window keeps the create, so the checkpoint still
// inserts a fresh entry, now carrying the set hash.
TEST_F(StreamingOplogDeltaAccumulatorTest, NoopRepairHashSet_AfterCreateKeepsCreatedState) {
    constexpr CollectionHash setHash{0x0011223344556677};
    const auto result = runAccumulatorRaw(
        {test_helpers::makeCreateOplogEntry(Timestamp(1, 1), collA).getEntry().toBSON(),
         makeNoopWithO2Bson(Timestamp(1, 2),
                            BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                        << BSON("hSet" << setHash)))});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    const auto& delta = result.deltas.at(collA.uuid);
    EXPECT_EQ(delta.state, DDLState::kCreated);
    EXPECT_EQ(delta.metadata.hash, setHash);
    EXPECT_EQ(delta.hashUpdateMode, HashUpdateMode::kSet);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairHashDiffAndHashSet_Ignored) {
    const Timestamp ts{1, 1};
    const auto o2 =
        BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                    << BSON("sz" << 100 << "hDiff" << int64_t{1} << "hSet" << int64_t{2}));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairNonNumericHashSet_Ignored) {
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("sz" << 100 << "hSet"
                                             << "notanumber"));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopWithUnrelatedO2Type_NoDeltas) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw(
        {makeNoopWithO2Bson(ts,
                            BSON("type" << "someOtherNoopKind" << "uuid" << collA.uuid << "m"
                                        << BSON("sz" << 1 << "ct" << 1)))});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairMissingUuid_Ignored) {
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata"
                                << "m" << BSON("sz" << 100 << "ct" << 5));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepair_MissingCtDefaultsToZero) {
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("sz" << 100));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 100, .count = 0}));
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepair_MissingSzDefaultsToZero) {
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("ct" << 5));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    ASSERT_TRUE(result.deltas.contains(collA.uuid));
    EXPECT_EQ(result.deltas.at(collA.uuid).metadata.sizeCount,
              (CollectionSizeCount{.size = 0, .count = 5}));
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairNonNumericSz_Ignored) {
    // `sz` is present but malformed: the whole entry is ignored, even though `ct` is well-formed.
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("sz" << "notanumber" << "ct" << 5));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairNonNumericCt_Ignored) {
    // `ct` is present but malformed: the whole entry is ignored, even though `sz` is well-formed.
    const Timestamp ts{1, 1};
    const auto o2 = BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m"
                                << BSON("sz" << 100 << "ct" << "notanumber"));
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, FastLane_NoopRepairEmptyM_NoDeltas) {
    const Timestamp ts{1, 1};
    const auto o2 =
        BSON("type" << "repairReplicatedMetadata" << "uuid" << collA.uuid << "m" << BSONObj());
    const auto result = runAccumulatorRaw({makeNoopWithO2Bson(ts, o2)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

// ----- Death tests for unsupported data shapes -----

class StreamingOplogDeltaAccumulatorDeathTest : public StreamingOplogDeltaAccumulatorTest {};

DEATH_TEST_F(StreamingOplogDeltaAccumulatorDeathTest, FastLane_TidFieldCrashes, "12565801") {
    // SERVER-125723: an oplog entry with a `tid` field must crash the fast-scan path. Layer 1's
    // `extractScanFields` reads the `tid` byte triple in its size-3 dispatch and aborts the
    // process with assert id 12565801. Multi-tenancy is no longer supported on this hot path.
    const Timestamp ts{1, 1};
    BSONObjBuilder b;
    b.append("op", "i");
    b.append("ns", collA.nss.ns_forTest());
    collA.uuid.appendToBuilder(&b, "ui");
    b.append("tid", "tenant1");
    b.append("ts", ts);
    b.append("t", kTestTerm);
    b.append("v", repl::DurableOplogEntry::kOplogVersion);
    b.append("wall", Date_t::now());
    b.append("o", BSON("_id" << 1));
    b.append("m", BSON("sz" << 10));
    runAccumulatorRaw({b.obj()});
}

// ----- Checkpoint metrics interaction -----

TEST_F(StreamingOplogDeltaAccumulatorTest,
       FastLane_CheckpointSkippedMetric_FiresOnFastCountStoreSkip) {
    // Records that hit kFastCountStoreSkip (direct CRUD on the store, or container ops on the
    // fast-count ident) must report a "skipped" metric in checkpoint mode and must not advance
    // lastTimestamp. This is the contract Layer 1 has with the checkpoint accountant.
    const Timestamp ts{1, 1};
    const auto result = runAccumulator(
        {.isCheckpoint = true, .oplogUuid = oplogUuid},
        {test_helpers::makeContainerOplogEntry(
            ts, ident::kFastCountMetadataStore, repl::OpTypeEnum::kContainerInsert)});
    // The only entry is an internal store write, so lastTimestamp never advances and finish()
    // erases the oplog self-delta, leaving no deltas.
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_FALSE(result.lastTimestamp);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, RenameWithDropTarget_RecordsTargetDropped) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw({makeRenameBson(ts, /*dropTarget=*/true)});
    ASSERT_TRUE(result.deltas.contains(collB.uuid));
    EXPECT_EQ(result.deltas.at(collB.uuid).state, DDLState::kDropped);
    EXPECT_EQ(result.deltas.size(), 1u);
    EXPECT_EQ(result.lastTimestamp, ts);
}

TEST_F(StreamingOplogDeltaAccumulatorTest, RenameWithoutDropTarget_AdvancesTimestampNoDeltas) {
    const Timestamp ts{1, 1};
    const auto result = runAccumulatorRaw({makeRenameBson(ts, /*dropTarget=*/false)});
    EXPECT_TRUE(result.deltas.empty());
    EXPECT_EQ(result.lastTimestamp, ts);
}

}  // namespace
}  // namespace mongo::replicated_fast_count
