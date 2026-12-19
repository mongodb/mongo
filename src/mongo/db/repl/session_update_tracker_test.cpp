// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/session_update_tracker.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/write_ops/write_ops_retryability.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/transaction/session_record_update.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo {
namespace repl {
namespace {


const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.coll");
const NamespaceString kOtherNss = NamespaceString::createNamespaceString_forTest("test.other");
const NamespaceString kConfigCmdNss = NamespaceString::makeCommandNamespace(DatabaseName::kConfig);
const UUID kCollUUID = uassertStatusOK(UUID::parse("11111111-1111-4111-8111-111111111111"));
const UUID kTxnUUID = uassertStatusOK(UUID::parse("22222222-2222-4222-8222-222222222222"));

LogicalSessionId makeLsid(int n) {
    return LogicalSessionId(
        uassertStatusOK(UUID::parse(fmt::format("00000000-0000-4000-8000-{:012}", n))),
        SHA256Block{});
}

// An internal session for a retryable write: it carries the parent's txnNumber.
LogicalSessionId makeRetryableChildLsid(const LogicalSessionId& parent, TxnNumber txnNumber) {
    LogicalSessionId lsid(parent.getId(), parent.getUid());
    lsid.setTxnNumber(txnNumber);
    lsid.setTxnUUID(kTxnUUID);
    return lsid;
}

LogicalSessionId makeNonRetryableChildLsid(const LogicalSessionId& parent) {
    LogicalSessionId lsid(parent.getId(), parent.getUid());
    lsid.setTxnUUID(kTxnUUID);
    return lsid;
}

OperationSessionInfo makeSessionInfo(
    const LogicalSessionId& lsid,
    boost::optional<TxnNumber> txnNumber,
    boost::optional<TxnRetryCounter> txnRetryCounter = boost::none) {
    OperationSessionInfo info;
    info.setSessionId(lsid);
    info.setTxnNumber(txnNumber);
    info.setTxnRetryCounter(txnRetryCounter);
    return info;
}

OpTime opTime(int i) {
    return OpTime(Timestamp(100, i), 1);
}

Date_t wallTime(int i) {
    return Date_t::fromMillisSinceEpoch(1'700'000'000'000LL + i);
}

struct CrudOptions {
    boost::optional<BSONObj> o2;
    OperationSessionInfo sessionInfo;
    boost::optional<bool> fromMigrate;
    boost::optional<RetryImageEnum> needsRetryImage;
};

OplogEntry makeEntry(
    int i, OpTypeEnum opType, const NamespaceString& nss, const BSONObj& o, CrudOptions opts) {
    return {DurableOplogEntry{DurableOplogEntryParams{
        .opTime = opTime(i),
        .opType = opType,
        .nss = nss,
        .uuid = kCollUUID,
        .fromMigrate = opts.fromMigrate,
        .version = OplogEntry::kOplogVersion,
        .oField = o,
        .o2Field = opts.o2,
        .sessionInfo = opts.sessionInfo,
        .wallClockTime = wallTime(i),
        .needsRetryImage = opts.needsRetryImage,
    }}};
}

OplogEntry makeApplyOps(int i,
                        OperationSessionInfo sessionInfo,
                        boost::optional<OpTime> prevOpTime,
                        boost::optional<MultiOplogEntryType> multiOpType,
                        ApplyOpsType applyOpsType,
                        boost::optional<int> count = boost::none) {
    auto entry =
        makeApplyOpsMutableOplogEntry({MutableOplogEntry::makeInsertOperation(
                                          kNss, kCollUUID, BSON("_id" << i), BSON("_id" << i))},
                                      std::move(sessionInfo),
                                      wallTime(i),
                                      {},
                                      prevOpTime,
                                      multiOpType,
                                      applyOpsType);
    entry.setOpTime(opTime(i));
    if (count) {
        BSONObjBuilder bob;
        bob.appendElements(entry.getObject());
        bob.append("count", *count);
        entry.setObject(bob.obj());
    }
    return uassertStatusOK(OplogEntry::parse(entry.toBSON()));
}

// A transaction's applyOps entry: 'prevOpTime' is null for its first entry.
OplogEntry makeTxnApplyOps(int i,
                           const OperationSessionInfo& sessionInfo,
                           OpTime prevOpTime,
                           ApplyOpsType applyOpsType) {
    return makeApplyOps(i, sessionInfo, prevOpTime, boost::none, applyOpsType);
}

struct Step {
    std::string label;
    OplogEntry entry;
    boost::optional<PreparedTxnDerivedFields> derivedFields;
};

using Scenario = std::vector<Step>;

PreparedTxnDerivedFields affectedNamespacesAndSizeMetadata() {
    PreparedTxnDerivedFields fields;
    fields.affectedNamespaces = NamespaceHashSet{kNss, kOtherNss};
    fields.sizeMetadata = std::make_shared<const std::vector<MultiOpSizeMetadata>>(
        std::vector<MultiOpSizeMetadata>{MultiOpSizeMetadata(kCollUUID, 10, 1)});
    return fields;
}

PreparedTxnDerivedFields sizeMetadataOnly() {
    PreparedTxnDerivedFields fields;
    fields.sizeMetadata = std::make_shared<const std::vector<MultiOpSizeMetadata>>(
        std::vector<MultiOpSizeMetadata>{MultiOpSizeMetadata(kCollUUID, 20, 2)});
    return fields;
}

Scenario retryableWrites() {
    const auto a = makeLsid(1), b = makeLsid(2), c = makeLsid(3), d = makeLsid(4), e = makeLsid(5),
               f = makeLsid(6);
    return {
        {"A txn 1 insert",
         makeEntry(1,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 1),
                   {.sessionInfo = makeSessionInfo(a, 1)})},
        {"A txn 1 update",
         makeEntry(2,
                   OpTypeEnum::kUpdate,
                   kNss,
                   BSON("$set" << BSON("x" << 1)),
                   {.o2 = BSON("_id" << 1), .sessionInfo = makeSessionInfo(a, 1)})},
        {"A txn 1 delete",
         makeEntry(3,
                   OpTypeEnum::kDelete,
                   kNss,
                   BSON("_id" << 1),
                   {.sessionInfo = makeSessionInfo(a, 1)})},
        {"A txn 2 insert",
         makeEntry(4,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 2),
                   {.sessionInfo = makeSessionInfo(a, 2)})},
        {"B txn 1 insert",
         makeEntry(5,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 3),
                   {.sessionInfo = makeSessionInfo(b, 1)})},
        {"A txn 2 findAndModify with needsRetryImage",
         makeEntry(6,
                   OpTypeEnum::kUpdate,
                   kNss,
                   BSON("$set" << BSON("x" << 2)),
                   {.o2 = BSON("_id" << 2),
                    .sessionInfo = makeSessionInfo(a, 2),
                    .needsRetryImage = RetryImageEnum::kPreImage})},
        {"C txn 1 image no-op",
         makeEntry(
             7, OpTypeEnum::kNoop, kNss, BSON("_id" << 2), {.sessionInfo = makeSessionInfo(c, 1)})},
        {"C txn 1 non-migrated no-op with o2",
         makeEntry(
             8,
             OpTypeEnum::kNoop,
             kNss,
             BSON("msg" << "noop"),
             {.o2 = BSON("_id" << 2), .sessionInfo = makeSessionInfo(c, 1), .fromMigrate = false})},
        {"C txn 1 migrated no-op without o2",
         makeEntry(9,
                   OpTypeEnum::kNoop,
                   kNss,
                   BSON("msg" << "noop"),
                   {.sessionInfo = makeSessionInfo(c, 1), .fromMigrate = true})},
        {"D txn 1 migrated no-op with o2",
         makeEntry(
             10,
             OpTypeEnum::kNoop,
             kNss,
             BSON("msg" << "migrated"),
             {.o2 = BSON("_id" << 4), .sessionInfo = makeSessionInfo(d, 1), .fromMigrate = true})},
        {"E txn 1 WouldChangeOwningShard sentinel",
         makeEntry(11,
                   OpTypeEnum::kNoop,
                   kNss,
                   kWouldChangeOwningShardSentinel,
                   {.o2 = BSONObj(), .sessionInfo = makeSessionInfo(e, 1), .fromMigrate = true})},
        {"F insert without txnNumber",
         makeEntry(12,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 5),
                   {.sessionInfo = makeSessionInfo(f, boost::none)})},
    };
}

Scenario batchedWrites() {
    const auto a = makeLsid(1), b = makeLsid(2), c = makeLsid(3);
    return {
        {"A txn 1 single-entry atomic batch",
         makeApplyOps(1,
                      makeSessionInfo(a, 1),
                      OpTime(),
                      MultiOplogEntryType::kApplyOpsAppliedAtomically,
                      ApplyOpsType::kTerminal)},
        {"B txn 1 atomic batch, partial entry",
         makeApplyOps(2,
                      makeSessionInfo(b, 1),
                      OpTime(),
                      MultiOplogEntryType::kApplyOpsAppliedAtomically,
                      ApplyOpsType::kPartial)},
        {"B txn 1 atomic batch, terminal entry",
         makeApplyOps(3,
                      makeSessionInfo(b, 1),
                      opTime(2),
                      MultiOplogEntryType::kApplyOpsAppliedAtomically,
                      ApplyOpsType::kTerminal,
                      2)},
        {"C txn 1 separately-applied entry 1",
         makeApplyOps(4,
                      makeSessionInfo(c, 1),
                      OpTime(),
                      MultiOplogEntryType::kApplyOpsAppliedSeparately,
                      ApplyOpsType::kTerminal)},
        {"C txn 1 separately-applied entry 2",
         makeApplyOps(5,
                      makeSessionInfo(c, 1),
                      opTime(4),
                      MultiOplogEntryType::kApplyOpsAppliedSeparately,
                      ApplyOpsType::kTerminal)},
        {"non-retryable applyOps",
         makeApplyOps(6, {}, boost::none, boost::none, ApplyOpsType::kTerminal)},
    };
}

Scenario unpreparedTransactions() {
    const auto a = makeLsid(1), b = makeLsid(2), c = makeLsid(3);
    return {
        {"A txn 1 single-entry transaction",
         makeTxnApplyOps(1, makeSessionInfo(a, 1), OpTime(), ApplyOpsType::kTerminal)},
        {"B txn 1 first partialTxn",
         makeTxnApplyOps(2, makeSessionInfo(b, 1), OpTime(), ApplyOpsType::kPartial)},
        {"B txn 1 middle partialTxn",
         makeTxnApplyOps(3, makeSessionInfo(b, 1), opTime(2), ApplyOpsType::kPartial)},
        {"B txn 1 terminal applyOps",
         makeTxnApplyOps(4, makeSessionInfo(b, 1), opTime(3), ApplyOpsType::kTerminal)},
        {"C txn 1 single-entry transaction with txnRetryCounter",
         makeTxnApplyOps(5, makeSessionInfo(c, 1, 1), OpTime(), ApplyOpsType::kTerminal)},
    };
}

Scenario preparedTransactions() {
    const auto a = makeLsid(1), b = makeLsid(2), c = makeLsid(3), d = makeLsid(4);
    return {
        {"A txn 1 single-entry prepare, affectedNamespaces and m",
         makeTxnApplyOps(1, makeSessionInfo(a, 1), OpTime(), ApplyOpsType::kPrepare),
         affectedNamespacesAndSizeMetadata()},
        {"B txn 1 single-entry prepare, m only",
         makeTxnApplyOps(2, makeSessionInfo(b, 1), OpTime(), ApplyOpsType::kPrepare),
         sizeMetadataOnly()},
        {"C txn 1 single-entry prepare, no derived fields",
         makeTxnApplyOps(3, makeSessionInfo(c, 1), OpTime(), ApplyOpsType::kPrepare)},
        {"D txn 1 first partialTxn",
         makeTxnApplyOps(4, makeSessionInfo(d, 1), OpTime(), ApplyOpsType::kPartial)},
        {"D txn 1 middle partialTxn",
         makeTxnApplyOps(5, makeSessionInfo(d, 1), opTime(4), ApplyOpsType::kPartial)},
        {"D txn 1 prepare, not the first entry",
         makeTxnApplyOps(6, makeSessionInfo(d, 1), opTime(5), ApplyOpsType::kPrepare),
         affectedNamespacesAndSizeMetadata()},
    };
}

Scenario commitAndAbortOfPrepare() {
    const auto a = makeLsid(1), b = makeLsid(2);
    return {
        {"A txn 1 single-entry prepare",
         makeTxnApplyOps(1, makeSessionInfo(a, 1), OpTime(), ApplyOpsType::kPrepare)},
        {"A txn 1 commit",
         makeCommitTransactionOplogEntry(
             opTime(2), makeSessionInfo(a, 1), Timestamp(100, 2), opTime(1))},
        {"B txn 1 first partialTxn",
         makeTxnApplyOps(3, makeSessionInfo(b, 1), OpTime(), ApplyOpsType::kPartial)},
        {"B txn 1 prepare, not the first entry",
         makeTxnApplyOps(4, makeSessionInfo(b, 1), opTime(3), ApplyOpsType::kPrepare)},
        {"B txn 1 abort",
         makeAbortTransactionOplogEntry(opTime(5), makeSessionInfo(b, 1), opTime(4))},
    };
}

Scenario internalSessions() {
    const auto a = makeLsid(1), b = makeLsid(2), c = makeLsid(3);
    const auto aChild = makeRetryableChildLsid(a, 5);
    const auto bChild = makeNonRetryableChildLsid(b);
    const auto cChild = makeRetryableChildLsid(c, 7);
    return {
        {"A retryable child txn 0 single-entry transaction",
         makeTxnApplyOps(1, makeSessionInfo(aChild, 0), OpTime(), ApplyOpsType::kTerminal)},
        {"B non-retryable child txn 0 single-entry transaction",
         makeTxnApplyOps(2, makeSessionInfo(bChild, 0), OpTime(), ApplyOpsType::kTerminal)},
        {"C parent txn 7 retryable insert",
         makeEntry(3,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 3),
                   {.sessionInfo = makeSessionInfo(c, 7)})},
        {"C retryable child txn 0 single-entry transaction",
         makeTxnApplyOps(4, makeSessionInfo(cChild, 0), OpTime(), ApplyOpsType::kTerminal)},
    };
}

Scenario deletes() {
    const auto a = makeLsid(1), b = makeLsid(2), c = makeLsid(3), d = makeLsid(4), e = makeLsid(5);
    const auto& txnNss = NamespaceString::kSessionTransactionsTableNamespace;
    return {
        {"A txn 1 retryable delete",
         makeEntry(1,
                   OpTypeEnum::kDelete,
                   kNss,
                   BSON("_id" << 1),
                   {.sessionInfo = makeSessionInfo(a, 1)})},
        {"B txn 1 retryable insert",
         makeEntry(2,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 2),
                   {.sessionInfo = makeSessionInfo(b, 1)})},
        {"delete of B's config.transactions row",
         makeEntry(3, OpTypeEnum::kDelete, txnNss, BSON("_id" << b.toBSON()), {})},
        {"C txn 1 retryable insert",
         makeEntry(4,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 4),
                   {.sessionInfo = makeSessionInfo(c, 1)})},
        {"direct update of C's config.transactions row",
         makeEntry(5,
                   OpTypeEnum::kUpdate,
                   txnNss,
                   BSON("$set" << BSON("x" << 1)),
                   {.o2 = BSON("_id" << c.toBSON())})},
        {"D txn 1 retryable insert",
         makeEntry(6,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 6),
                   {.sessionInfo = makeSessionInfo(d, 1)})},
        {"config.$cmd index build",
         makeEntry(7,
                   OpTypeEnum::kCommand,
                   kConfigCmdNss,
                   BSON("createIndexes" << "transactions"
                                        << "v" << 2 << "key" << BSON("x" << 1) << "name"
                                        << "x_1"),
                   {})},
        {"E txn 1 retryable insert",
         makeEntry(8,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 8),
                   {.sessionInfo = makeSessionInfo(e, 1)})},
        {"config.$cmd drop",
         makeEntry(9, OpTypeEnum::kCommand, kConfigCmdNss, BSON("drop" << "other"), {})},
    };
}

Scenario interleavedSessions() {
    const auto a = makeLsid(1), b = makeLsid(2), c = makeLsid(3), d = makeLsid(4);
    return {
        {"A txn 1 retryable insert",
         makeEntry(1,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 1),
                   {.sessionInfo = makeSessionInfo(a, 1)})},
        {"A txn 2 single-entry transaction",
         makeTxnApplyOps(2, makeSessionInfo(a, 2), OpTime(), ApplyOpsType::kTerminal)},
        {"B txn 1 single-entry transaction",
         makeTxnApplyOps(3, makeSessionInfo(b, 1), OpTime(), ApplyOpsType::kTerminal)},
        {"B txn 2 retryable insert",
         makeEntry(4,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 4),
                   {.sessionInfo = makeSessionInfo(b, 2)})},
        {"C txn 1 retryable insert",
         makeEntry(5,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 5),
                   {.sessionInfo = makeSessionInfo(c, 1)})},
        {"D txn 1 retryable insert",
         makeEntry(6,
                   OpTypeEnum::kInsert,
                   kNss,
                   BSON("_id" << 6),
                   {.sessionInfo = makeSessionInfo(d, 1)})},
        {"C txn 1 retryable update",
         makeEntry(7,
                   OpTypeEnum::kUpdate,
                   kNss,
                   BSON("$set" << BSON("x" << 1)),
                   {.o2 = BSON("_id" << 5), .sessionInfo = makeSessionInfo(c, 1)})},
        {"D txn 1 retryable update",
         makeEntry(8,
                   OpTypeEnum::kUpdate,
                   kNss,
                   BSON("$set" << BSON("x" << 1)),
                   {.o2 = BSON("_id" << 6), .sessionInfo = makeSessionInfo(d, 1)})},
    };
}

const SessionTxnRecord& recordOf(const SessionRecordUpdate& update) {
    return std::get<SessionRecordReplace>(update).record;
}

// Each write has one record, in the same order, with the same fields as the write's document. A
// prepare written as a delta has a record without startOpTime.
void assertRecordsMatchWrites(const std::vector<OplogEntry>& writes,
                              const std::vector<SessionRecordUpdate>& records) {
    ASSERT_EQ(writes.size(), records.size());
    for (size_t i = 0; i < writes.size(); ++i) {
        ASSERT_TRUE(std::holds_alternative<SessionRecordReplace>(records[i]));
        const auto& write = writes[i];
        const auto& record = recordOf(records[i]);
        ASSERT_BSONOBJ_EQ((*write.getObject2())["_id"].Obj(), record.getSessionId().toBSON());
        const auto& o = write.getObject();
        if (o.hasField("$v")) {
            ASSERT_TRUE(o["diff"]["u"].Obj().binaryEqual(record.toBSON()));
            ASSERT_TRUE(record.getState() == DurableTxnStateEnum::kPrepared);
            ASSERT_FALSE(record.getStartOpTime());
        } else {
            ASSERT_TRUE(o.binaryEqual(record.toBSON()));
        }
    }
}

void assertSameWrites(std::vector<OplogEntry> withRecordUpdates,
                      std::vector<OplogEntry> withoutRecordUpdates) {
    ASSERT_EQ(withRecordUpdates.size(), withoutRecordUpdates.size());
    auto byLsid = [](const OplogEntry& l, const OplogEntry& r) {
        return l.getObject2()->woCompare(*r.getObject2()) < 0;
    };
    std::sort(withRecordUpdates.begin(), withRecordUpdates.end(), byLsid);
    std::sort(withoutRecordUpdates.begin(), withoutRecordUpdates.end(), byLsid);
    for (size_t i = 0; i < withRecordUpdates.size(); ++i) {
        ASSERT_TRUE(withRecordUpdates[i].getEntry().toBSON().binaryEqual(
            withoutRecordUpdates[i].getEntry().toBSON()))
            << withRecordUpdates[i].toBSONForLogging() << " vs "
            << withoutRecordUpdates[i].toBSONForLogging();
    }
}

std::vector<Scenario> allScenarios() {
    return {retryableWrites(),
            batchedWrites(),
            unpreparedTransactions(),
            preparedTransactions(),
            commitAndAbortOfPrepare(),
            internalSessions(),
            deletes(),
            interleavedSessions()};
}

TEST(SessionUpdateTrackerTest, RecordsMatchWrites) {
    for (const auto& scenario : allScenarios()) {
        for (bool disableCoalescing : {false, true}) {
            std::vector<SessionRecordUpdate> records;
            SessionUpdateTracker tracker(disableCoalescing, &records);
            for (const auto& step : scenario) {
                records.clear();
                auto writes = tracker.updateSession(step.entry, step.derivedFields);
                assertRecordsMatchWrites(writes ? *writes : std::vector<OplogEntry>{}, records);
            }
            records.clear();
            assertRecordsMatchWrites(tracker.flushAll(), records);
        }
    }
}

TEST(SessionUpdateTrackerTest, RecordUpdatesDoNotChangeTheWrites) {
    for (const auto& scenario : allScenarios()) {
        for (bool disableCoalescing : {false, true}) {
            std::vector<SessionRecordUpdate> records;
            SessionUpdateTracker withRecordUpdates(disableCoalescing, &records);
            SessionUpdateTracker withoutRecordUpdates(disableCoalescing);
            for (const auto& step : scenario) {
                auto a = withRecordUpdates.updateSession(step.entry, step.derivedFields);
                auto b = withoutRecordUpdates.updateSession(step.entry, step.derivedFields);
                ASSERT_EQ(bool(a), bool(b));
                if (a) {
                    assertSameWrites(std::move(*a), std::move(*b));
                }
            }
            assertSameWrites(withRecordUpdates.flushAll(), withoutRecordUpdates.flushAll());
        }
    }
}

}  // namespace
}  // namespace repl
}  // namespace mongo
