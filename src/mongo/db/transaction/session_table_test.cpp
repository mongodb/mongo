// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/transaction/session_table.h"

#include "mongo/config.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/replicated_fast_count/durable_size_metadata_gen.h"
#include "mongo/db/server_parameter.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/session_catalog.h"
#include "mongo/db/transaction/session_table_gen.h"
#include "mongo/platform/atomic.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/barrier.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <memory>
#include <vector>

namespace mongo {
namespace {

repl::OpTime opTime(unsigned inc, long long term = 1) {
    return repl::OpTime(Timestamp(1, inc), term);
}

std::shared_ptr<SessionTxnRecord> makeMutableRecord(const LogicalSessionId& lsid,
                                                    TxnNumber txnNum,
                                                    const repl::OpTime& lastWriteOpTime) {
    auto record = std::make_shared<SessionTxnRecord>(lsid, txnNum, lastWriteOpTime, Date_t::now());
    if (isInternalSessionForRetryableWrite(lsid)) {
        record->setParentSessionId(*getParentSessionId(lsid));
    }
    return record;
}

SessionTable::Record makeRecord(const LogicalSessionId& lsid,
                                TxnNumber txnNum,
                                const repl::OpTime& lastWriteOpTime) {
    return makeMutableRecord(lsid, txnNum, lastWriteOpTime);
}

SessionTable::Record makeTxnRecord(const LogicalSessionId& lsid,
                                   TxnNumber txnNum,
                                   const repl::OpTime& lastWriteOpTime,
                                   DurableTxnStateEnum state) {
    auto record = makeMutableRecord(lsid, txnNum, lastWriteOpTime);
    record->setState(state);
    return record;
}

SessionTable::Record makePreparedRecord(const LogicalSessionId& lsid,
                                        TxnNumber txnNum,
                                        const repl::OpTime& lastWriteOpTime) {
    auto record = makeMutableRecord(lsid, txnNum, lastWriteOpTime);
    record->setState(DurableTxnStateEnum::kPrepared);
    record->setAffectedNamespaces(std::vector<NamespaceString>{
        NamespaceString::createNamespaceString_forTest("testDb", "firstCollection"),
        NamespaceString::createNamespaceString_forTest("testDb", "secondCollection")});
    record->setSizeMetadata(std::vector<MultiOpSizeMetadata>{
        MultiOpSizeMetadata(UUID::gen(), 100, 1), MultiOpSizeMetadata(UUID::gen(), -50, -1)});
    return record;
}

bool contains(const std::vector<SessionTable::Record>& records,
              const SessionTable::Record& record) {
    return std::find(records.begin(), records.end(), record) != records.end();
}

// Sets 'sessionTablePartitions' and restores it on destruction.
class PartitionsGuard {
public:
    explicit PartitionsGuard(int numPartitions) : _saved(gSessionTablePartitions) {
        gSessionTablePartitions = numPartitions;
    }

    ~PartitionsGuard() {
        gSessionTablePartitions = _saved;
    }

private:
    const int _saved;
};

class SessionTableTest : public unittest::Test {
protected:
    // Asserts that the entry counter equals the number of 'entries', which must be every entry in
    // the table, and that the byte counter covers their records' estimates. The rest of the byte
    // counter is what the maps hold, which depends on their capacity.
    void assertCounters(const std::vector<SessionTable::Record>& entries) {
        int64_t recordBytes = 0;
        for (const auto& record : entries) {
            recordBytes += SessionTable::estimateBytes(*record);
        }
        ASSERT_EQ(static_cast<int64_t>(entries.size()), _table.getNumEntries());
        ASSERT_GTE(_table.getNumBytes(), recordBytes);
    }

    // Asserts that getOpenTransactions() equals a scan of the entries of 'lsids', which must
    // include every session in the table.
    void assertOpenTransactionsMatchScan(const std::vector<LogicalSessionId>& lsids) {
        int64_t numEntries = 0;
        std::vector<SessionTable::Record> scanned;
        for (const auto& lsid : lsids) {
            auto record = _table.get(lsid);
            if (!record) {
                continue;
            }
            ++numEntries;
            if (record->getState() == DurableTxnStateEnum::kInProgress ||
                record->getState() == DurableTxnStateEnum::kPrepared) {
                scanned.push_back(std::move(record));
            }
        }
        ASSERT_EQ(numEntries, _table.getNumEntries());
        auto open = _table.getOpenTransactions();
        auto byPointer = [](const auto& a, const auto& b) {
            return a.get() < b.get();
        };
        std::sort(scanned.begin(), scanned.end(), byPointer);
        std::sort(open.begin(), open.end(), byPointer);
        ASSERT_TRUE(scanned == open);
    }

    SessionTable _table;
};

TEST_F(SessionTableTest, GetAllRecordsIncludesEveryStateAndRetainsRemovedRecords) {
    ASSERT_TRUE(_table.getAllRecords().empty());
    std::vector<SessionTable::Record> expected;
    for (unsigned i = 1; i <= 100; ++i) {
        auto record = makeRecord(makeLogicalSessionIdForTest(), 1, opTime(i));
        _table.upsert(record);
        expected.push_back(record);
    }
    auto prepared = makePreparedRecord(makeLogicalSessionIdForTest(), 2, opTime(101));
    _table.upsert(prepared);
    expected.push_back(prepared);
    for (const auto state : {DurableTxnStateEnum::kInProgress,
                             DurableTxnStateEnum::kCommitted,
                             DurableTxnStateEnum::kAborted}) {
        auto record = makeTxnRecord(makeLogicalSessionIdForTest(), 3, opTime(102), state);
        _table.upsert(record);
        expected.push_back(record);
    }
    auto records = _table.getAllRecords();
    ASSERT_EQ(expected.size(), records.size());
    for (const auto& record : expected) {
        ASSERT_TRUE(contains(records, record));
    }
    _table.remove(expected.front()->getSessionId());
    ASSERT_TRUE(contains(records, expected.front()));
    ASSERT_EQ(expected.size() - 1, _table.getAllRecords().size());
}

TEST_F(SessionTableTest, EmptyTable) {
    const auto lsid = makeLogicalSessionIdForTest();
    ASSERT_FALSE(_table.get(lsid));
    ASSERT_TRUE(_table.getChildren(lsid).empty());
    ASSERT_FALSE(_table.remove(lsid));
    ASSERT_FALSE(_table.removeIfOlderThan(lsid, opTime(10)));
    ASSERT_EQ(0, _table.removeAllAtOrBefore(Timestamp::max()));
    assertCounters({});
}

TEST_F(SessionTableTest, UpsertAndGet) {
    const auto lsid1 = makeLogicalSessionIdForTest();
    const auto lsid2 = makeLogicalSessionIdForTest();
    const auto record1 = makeRecord(lsid1, 1, opTime(10));
    const auto record2 = makeRecord(lsid2, 5, opTime(11));

    ASSERT_EQ(_table.upsert(record1), boost::none);
    ASSERT_EQ(_table.upsert(record2), boost::none);

    ASSERT_EQ(record1, _table.get(lsid1));
    ASSERT_EQ(record2, _table.get(lsid2));
    ASSERT_FALSE(_table.get(makeLogicalSessionIdForTest()));
    assertCounters({record1, record2});
}

TEST_F(SessionTableTest, UpsertKeepsLatestRecord) {
    const auto lsid = makeLogicalSessionIdForTest();
    const auto first = makeRecord(lsid, 1, opTime(10));
    const auto newer = makeRecord(lsid, 2, opTime(11));
    const auto older = makeRecord(lsid, 3, opTime(9));
    const auto sameOpTime = makeRecord(lsid, 4, opTime(11));

    ASSERT_EQ(_table.upsert(first), boost::none);
    ASSERT_EQ(_table.upsert(newer), boost::none);
    ASSERT_EQ(newer, _table.get(lsid));

    ASSERT_EQ(_table.upsert(older), newer->getLastWriteOpTime());
    ASSERT_EQ(newer, _table.get(lsid));

    ASSERT_EQ(_table.upsert(sameOpTime), boost::none);
    ASSERT_EQ(sameOpTime, _table.get(lsid));
    assertCounters({sameOpTime});
}

TEST_F(SessionTableTest, UpsertOrdersByTermFirst) {
    const auto lsid = makeLogicalSessionIdForTest();
    const auto newerTerm = makeRecord(lsid, 1, opTime(10, 2));

    ASSERT_EQ(_table.upsert(newerTerm), boost::none);
    ASSERT_EQ(_table.upsert(makeRecord(lsid, 2, opTime(11, 1))), newerTerm->getLastWriteOpTime());
    ASSERT_EQ(newerTerm, _table.get(lsid));
}

TEST_F(SessionTableTest, Remove) {
    const auto lsid1 = makeLogicalSessionIdForTest();
    const auto lsid2 = makeLogicalSessionIdForTest();
    const auto record2 = makeRecord(lsid2, 1, opTime(11));
    ASSERT_EQ(_table.upsert(makeRecord(lsid1, 1, opTime(10))), boost::none);
    ASSERT_EQ(_table.upsert(record2), boost::none);

    ASSERT_TRUE(_table.remove(lsid1));
    ASSERT_FALSE(_table.get(lsid1));
    ASSERT_FALSE(_table.remove(lsid1));
    ASSERT_EQ(record2, _table.get(lsid2));
    assertCounters({record2});

    ASSERT_TRUE(_table.remove(lsid2));
    assertCounters({});
}

TEST_F(SessionTableTest, UpsertAfterRemove) {
    const auto lsid = makeLogicalSessionIdForTest();
    ASSERT_EQ(_table.upsert(makeRecord(lsid, 2, opTime(10))), boost::none);
    ASSERT_TRUE(_table.remove(lsid));

    // A removed entry leaves nothing behind, so an older record is installed.
    const auto older = makeRecord(lsid, 1, opTime(9));
    ASSERT_EQ(_table.upsert(older), boost::none);
    ASSERT_EQ(older, _table.get(lsid));
    assertCounters({older});
}

TEST_F(SessionTableTest, RemoveIfOlderThan) {
    const auto lsid = makeLogicalSessionIdForTest();
    const auto record = makeRecord(lsid, 1, opTime(10));
    ASSERT_EQ(_table.upsert(record), boost::none);

    ASSERT_FALSE(_table.removeIfOlderThan(lsid, opTime(9)));
    ASSERT_FALSE(_table.removeIfOlderThan(lsid, opTime(10)));
    ASSERT_FALSE(_table.removeIfOlderThan(lsid, opTime(11, 0)));
    ASSERT_EQ(record, _table.get(lsid));
    assertCounters({record});

    ASSERT_TRUE(_table.removeIfOlderThan(lsid, opTime(11)));
    ASSERT_FALSE(_table.get(lsid));
    assertCounters({});

    ASSERT_FALSE(_table.removeIfOlderThan(lsid, opTime(12)));
}

TEST_F(SessionTableTest, RemoveIfOlderThanKeepsOtherSessions) {
    const auto lsid1 = makeLogicalSessionIdForTest();
    const auto lsid2 = makeLogicalSessionIdForTest();
    const auto record2 = makeRecord(lsid2, 1, opTime(10));
    ASSERT_EQ(_table.upsert(makeRecord(lsid1, 1, opTime(10))), boost::none);
    ASSERT_EQ(_table.upsert(record2), boost::none);

    ASSERT_TRUE(_table.removeIfOlderThan(lsid1, opTime(11)));
    ASSERT_EQ(record2, _table.get(lsid2));
    assertCounters({record2});
}

TEST_F(SessionTableTest, RemoveAllAtOrBefore) {
    const auto lsid1 = makeLogicalSessionIdForTest();
    const auto lsid2 = makeLogicalSessionIdForTest();
    const auto lsid3 = makeLogicalSessionIdForTest();
    const auto record3 = makeRecord(lsid3, 1, opTime(11));
    ASSERT_EQ(_table.upsert(makeRecord(lsid1, 1, opTime(9))), boost::none);
    ASSERT_EQ(_table.upsert(makeRecord(lsid2, 1, opTime(10))), boost::none);
    ASSERT_EQ(_table.upsert(record3), boost::none);
    auto reader = _table.get(lsid1);

    ASSERT_EQ(0, _table.removeAllAtOrBefore(Timestamp(1, 8)));
    assertCounters({reader, _table.get(lsid2), record3});

    // The bound is inclusive.
    ASSERT_EQ(2, _table.removeAllAtOrBefore(Timestamp(1, 10)));
    ASSERT_FALSE(_table.get(lsid1));
    ASSERT_FALSE(_table.get(lsid2));
    ASSERT_EQ(record3, _table.get(lsid3));
    assertCounters({record3});

    // The reader's copy outlives the entry.
    ASSERT_EQ(1, reader.use_count());
    ASSERT_EQ(opTime(9), reader->getLastWriteOpTime());

    ASSERT_EQ(0, _table.removeAllAtOrBefore(Timestamp(1, 10)));
    ASSERT_EQ(1, _table.removeAllAtOrBefore(Timestamp::max()));
    assertCounters({});
}

TEST_F(SessionTableTest, RemoveAllAtOrBeforeKeepsOpenTransactions) {
    using State = DurableTxnStateEnum;
    const auto started = makeLogicalSessionIdForTest();
    const auto prepared = makeLogicalSessionIdForTest();
    const auto committed = makeLogicalSessionIdForTest();
    const auto aborted = makeLogicalSessionIdForTest();
    const auto retryable = makeLogicalSessionIdForTest();
    const std::vector<LogicalSessionId> lsids{started, prepared, committed, aborted, retryable};

    const auto startedRecord = makeTxnRecord(started, 1, opTime(5), State::kInProgress);
    const auto preparedRecord = makeTxnRecord(prepared, 1, opTime(6), State::kPrepared);
    ASSERT_EQ(_table.upsert(startedRecord), boost::none);
    ASSERT_EQ(_table.upsert(preparedRecord), boost::none);
    ASSERT_EQ(_table.upsert(makeTxnRecord(committed, 1, opTime(7), State::kCommitted)),
              boost::none);
    ASSERT_EQ(_table.upsert(makeTxnRecord(aborted, 1, opTime(8), State::kAborted)), boost::none);
    ASSERT_EQ(_table.upsert(makeRecord(retryable, 1, opTime(9))), boost::none);

    ASSERT_EQ(3, _table.removeAllAtOrBefore(Timestamp(1, 20)));
    ASSERT_EQ(startedRecord, _table.get(started));
    ASSERT_EQ(preparedRecord, _table.get(prepared));
    assertOpenTransactionsMatchScan(lsids);
    assertCounters({startedRecord, preparedRecord});

    // Once the transaction ends, the first bound at or after its end removes it.
    ASSERT_EQ(_table.upsert(makeTxnRecord(prepared, 1, opTime(21), State::kCommitted)),
              boost::none);
    ASSERT_EQ(0, _table.removeAllAtOrBefore(Timestamp(1, 20)));
    ASSERT_EQ(1, _table.removeAllAtOrBefore(Timestamp(1, 21)));
    ASSERT_FALSE(_table.get(prepared));
    assertOpenTransactionsMatchScan(lsids);
    assertCounters({startedRecord});
}

TEST_F(SessionTableTest, RemoveAllAtOrBeforeIgnoresTerm) {
    const auto newerTerm = makeLogicalSessionIdForTest();
    const auto laterTimestamp = makeLogicalSessionIdForTest();
    const auto laterRecord = makeRecord(laterTimestamp, 1, opTime(11, 1));
    ASSERT_EQ(_table.upsert(makeRecord(newerTerm, 1, opTime(10, 5))), boost::none);
    ASSERT_EQ(_table.upsert(laterRecord), boost::none);

    ASSERT_EQ(1, _table.removeAllAtOrBefore(Timestamp(1, 10)));
    ASSERT_FALSE(_table.get(newerTerm));
    ASSERT_EQ(laterRecord, _table.get(laterTimestamp));
}

TEST_F(SessionTableTest, RemoveAllAtOrBeforeUpdatesParentIndex) {
    const auto parent = makeLogicalSessionIdForTest();
    const auto child1 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, 1);
    const auto child2 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, 2);
    const auto child2Record = makeRecord(child2, 0, opTime(13));
    ASSERT_EQ(_table.upsert(makeRecord(parent, 2, opTime(10))), boost::none);
    ASSERT_EQ(_table.upsert(makeRecord(child1, 0, opTime(11))), boost::none);
    ASSERT_EQ(_table.upsert(child2Record), boost::none);

    ASSERT_EQ(2, _table.removeAllAtOrBefore(Timestamp(1, 12)));
    ASSERT_FALSE(_table.get(parent));
    ASSERT_TRUE(std::vector<SessionTable::Record>{child2Record} == _table.getChildren(parent));

    ASSERT_EQ(1, _table.removeAllAtOrBefore(Timestamp(1, 13)));
    ASSERT_TRUE(_table.getChildren(parent).empty());
    assertCounters({});
}

TEST_F(SessionTableTest, ParentIndex) {
    const auto parent = makeLogicalSessionIdForTest();
    const auto child1 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, 1);
    const auto child2 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, 2);
    const auto otherParent = makeLogicalSessionIdForTest();
    const auto otherChild = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(otherParent, 1);

    const auto parentRecord = makeRecord(parent, 2, opTime(10));
    const auto child1Record = makeRecord(child1, 0, opTime(11));
    const auto child2Record = makeRecord(child2, 0, opTime(12));
    const auto otherChildRecord = makeRecord(otherChild, 0, opTime(13));
    ASSERT_EQ(_table.upsert(parentRecord), boost::none);
    ASSERT_EQ(_table.upsert(child1Record), boost::none);
    ASSERT_EQ(_table.upsert(child2Record), boost::none);
    ASSERT_EQ(_table.upsert(otherChildRecord), boost::none);

    auto children = _table.getChildren(parent);
    ASSERT_EQ(2U, children.size());
    ASSERT_TRUE(contains(children, child1Record));
    ASSERT_TRUE(contains(children, child2Record));

    // The index is keyed by parentLsid, so it lists children whose parent has no entry.
    children = _table.getChildren(otherParent);
    ASSERT_EQ(1U, children.size());
    ASSERT_EQ(otherChildRecord, children.front());

    // A child has no children of its own.
    ASSERT_TRUE(_table.getChildren(child1).empty());

    // Replacing a child's record replaces it in the index.
    const auto newerChild1Record = makeRecord(child1, 1, opTime(14));
    ASSERT_EQ(_table.upsert(newerChild1Record), boost::none);
    children = _table.getChildren(parent);
    ASSERT_EQ(2U, children.size());
    ASSERT_TRUE(contains(children, newerChild1Record));
    ASSERT_TRUE(contains(children, child2Record));

    // An ignored upsert leaves the index as it was.
    ASSERT_EQ(_table.upsert(makeRecord(child2, 1, opTime(9))), child2Record->getLastWriteOpTime());
    children = _table.getChildren(parent);
    ASSERT_EQ(2U, children.size());
    ASSERT_TRUE(contains(children, child2Record));

    ASSERT_TRUE(_table.remove(child1));
    children = _table.getChildren(parent);
    ASSERT_EQ(1U, children.size());
    ASSERT_EQ(child2Record, children.front());

    ASSERT_TRUE(_table.removeIfOlderThan(child2, opTime(20)));
    ASSERT_TRUE(_table.getChildren(parent).empty());

    // Removing the parent's own entry does not touch the other family.
    ASSERT_TRUE(_table.remove(parent));
    ASSERT_EQ(1U, _table.getChildren(otherParent).size());
    assertCounters({otherChildRecord});
}

TEST_F(SessionTableTest, ParentIndexIsKeyedByRecordParentLsid) {
    const auto parent = makeLogicalSessionIdForTest();
    const auto child = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, 1);

    // A record without parentLsid is not indexed, whatever its lsid.
    auto withoutParent = makeMutableRecord(child, 0, opTime(10));
    withoutParent->setParentSessionId(boost::none);
    ASSERT_EQ(_table.upsert(withoutParent), boost::none);
    ASSERT_TRUE(_table.getChildren(parent).empty());

    const auto withParent = makeRecord(child, 0, opTime(11));
    ASSERT_EQ(_table.upsert(withParent), boost::none);
    ASSERT_EQ(1U, _table.getChildren(parent).size());

    // Replacing it with a record without parentLsid drops it from the index.
    auto newerWithoutParent = makeMutableRecord(child, 0, opTime(12));
    newerWithoutParent->setParentSessionId(boost::none);
    ASSERT_EQ(_table.upsert(newerWithoutParent), boost::none);
    ASSERT_TRUE(_table.getChildren(parent).empty());
    ASSERT_EQ(newerWithoutParent, _table.get(child));
}

TEST_F(SessionTableTest, NonRetryableChildIsNotIndexed) {
    const auto parent = makeLogicalSessionIdForTest();
    const auto child = makeLogicalSessionIdWithTxnUUIDForTest(parent);
    const auto record = makeRecord(child, 0, opTime(10));
    ASSERT_FALSE(record->getParentSessionId());

    ASSERT_EQ(_table.upsert(record), boost::none);
    ASSERT_EQ(record, _table.get(child));
    ASSERT_TRUE(_table.getChildren(parent).empty());
}

DEATH_TEST_REGEX(SessionTableDeathTest,
                 UpsertWithParentLsidFromAnotherFamily,
                 "Tripwire assertion.*13976300") {
    SessionTable table;
    const auto child =
        makeLogicalSessionIdWithTxnNumberAndUUIDForTest(makeLogicalSessionIdForTest(), 1);
    auto record = makeMutableRecord(child, 0, opTime(10));
    record->setParentSessionId(makeLogicalSessionIdForTest());
    (void)table.upsert(record);
}

TEST_F(SessionTableTest, EstimateBytes) {
    using State = DurableTxnStateEnum;
    const auto lsid = makeLogicalSessionIdForTest();
    const auto child = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(lsid, 1);
    auto estimate = [](const SessionTable::Record& record) {
        return SessionTable::estimateBytes(*record);
    };

    // The record and its control block. The indexes a record is in are counted with the maps.
    const auto base = estimate(makeRecord(lsid, 1, opTime(10)));
    ASSERT_GT(base, static_cast<int64_t>(sizeof(SessionTxnRecord)));
    ASSERT_EQ(base, estimate(makeTxnRecord(lsid, 1, opTime(10), State::kInProgress)));
    ASSERT_EQ(base, estimate(makeTxnRecord(child, 0, opTime(10), State::kInProgress)));

    // A prepared record also holds its arrays and namespace strings.
    const auto prepared = makePreparedRecord(lsid, 1, opTime(10));
    const auto& namespaces = *prepared->getAffectedNamespaces();
    const auto& sizeMetadata = *prepared->getSizeMetadata();
    int64_t expected = base + namespaces.capacity() * sizeof(NamespaceString) +
        sizeMetadata.capacity() * sizeof(MultiOpSizeMetadata);
    for (const auto& nss : namespaces) {
        expected += nss.size();
    }
    ASSERT_EQ(expected, SessionTable::estimateBytes(*prepared));
}

TEST_F(SessionTableTest, ByteCounterFollowsReplacedRecords) {
    const auto lsid = makeLogicalSessionIdForTest();
    const auto other = makeRecord(makeLogicalSessionIdForTest(), 1, opTime(9));
    const auto plain = makeRecord(lsid, 1, opTime(10));
    const auto prepared = makePreparedRecord(lsid, 2, opTime(11));
    const auto committed = makeRecord(lsid, 2, opTime(12));
    ASSERT_GT(SessionTable::estimateBytes(*prepared), SessionTable::estimateBytes(*plain));

    ASSERT_EQ(_table.upsert(other), boost::none);
    ASSERT_EQ(_table.upsert(plain), boost::none);
    assertCounters({other, plain});

    ASSERT_EQ(_table.upsert(prepared), boost::none);
    assertCounters({other, prepared});

    // An ignored upsert changes no counter.
    const auto bytesBefore = _table.getNumBytes();
    ASSERT_EQ(_table.upsert(makePreparedRecord(lsid, 1, opTime(10))),
              prepared->getLastWriteOpTime());
    ASSERT_EQ(bytesBefore, _table.getNumBytes());
    assertCounters({other, prepared});

    ASSERT_EQ(_table.upsert(committed), boost::none);
    assertCounters({other, committed});

    ASSERT_TRUE(_table.remove(lsid));
    assertCounters({other});
}

TEST_F(SessionTableTest, ByteCounterCountsTheMaps) {
    // An empty table's maps have allocated nothing.
    ASSERT_EQ(0, _table.getNumBytes());

    // Children of one parent, so the parent index and the parent's set of children grow too.
    constexpr int kNumSessions = 100;
    const auto parent = makeLogicalSessionIdForTest();
    std::vector<LogicalSessionId> lsids;
    int64_t recordBytes = 0;
    for (int i = 0; i < kNumSessions; ++i) {
        lsids.push_back(makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, i));
        const auto record = makeRecord(lsids.back(), 0, opTime(i + 1));
        recordBytes += SessionTable::estimateBytes(*record);
        ASSERT_EQ(_table.upsert(record), boost::none);
    }

    // Every entry has a map node holding its lsid, and so does every child in the parent's set.
    ASSERT_GTE(_table.getNumBytes() - recordBytes,
               2 * kNumSessions * static_cast<int64_t>(sizeof(LogicalSessionId)));

    // Removing every entry frees the records and the nodes, but the maps keep their slot arrays.
    for (const auto& lsid : lsids) {
        ASSERT_TRUE(_table.remove(lsid));
    }
    ASSERT_GT(_table.getNumBytes(), 0);
    ASSERT_LT(_table.getNumBytes(), kNumSessions * static_cast<int64_t>(sizeof(LogicalSessionId)));
}

TEST_F(SessionTableTest, ReaderKeepsRecordAfterRemove) {
    const auto lsid = makeLogicalSessionIdForTest();
    ASSERT_EQ(_table.upsert(makePreparedRecord(lsid, 5, opTime(10))), boost::none);

    auto record = _table.get(lsid);
    ASSERT_TRUE(record);
    ASSERT_TRUE(_table.remove(lsid));
    ASSERT_FALSE(_table.get(lsid));

    // The table no longer shares the record, and the reader's copy is intact.
    ASSERT_EQ(1, record.use_count());
    ASSERT_EQ(lsid, record->getSessionId());
    ASSERT_EQ(5, record->getTxnNum());
    ASSERT_EQ(opTime(10), record->getLastWriteOpTime());
    ASSERT_EQ(2U, record->getAffectedNamespaces()->size());
}

TEST_F(SessionTableTest, ReaderKeepsRecordAfterReplaceAndRemoveIfOlderThan) {
    const auto lsid = makeLogicalSessionIdForTest();
    ASSERT_EQ(_table.upsert(makeRecord(lsid, 1, opTime(10))), boost::none);

    auto first = _table.get(lsid);
    ASSERT_EQ(_table.upsert(makeRecord(lsid, 2, opTime(11))), boost::none);
    auto second = _table.get(lsid);
    ASSERT_TRUE(_table.removeIfOlderThan(lsid, opTime(12)));

    ASSERT_EQ(1, first.use_count());
    ASSERT_EQ(1, first->getTxnNum());
    ASSERT_EQ(1, second.use_count());
    ASSERT_EQ(2, second->getTxnNum());
}

TEST_F(SessionTableTest, OpenTransactionSetFollowsEveryStateChange) {
    using State = DurableTxnStateEnum;
    const auto txnSession = makeLogicalSessionIdForTest();
    const auto retryableSession = makeLogicalSessionIdForTest();
    const auto parent = makeLogicalSessionIdForTest();
    const auto child = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, 1);
    const std::vector<LogicalSessionId> lsids{txnSession, retryableSession, parent, child};
    auto assertOpen = [&](const std::vector<SessionTable::Record>& expected) {
        assertOpenTransactionsMatchScan(lsids);
        const auto open = _table.getOpenTransactions();
        ASSERT_EQ(expected.size(), open.size());
        for (const auto& record : expected) {
            ASSERT_TRUE(contains(open, record));
        }
    };
    assertOpen({});

    // Start, then commit.
    const auto started = makeTxnRecord(txnSession, 1, opTime(10), State::kInProgress);
    ASSERT_EQ(_table.upsert(started), boost::none);
    assertOpen({started});

    // A retryable write has no state and is never open.
    ASSERT_EQ(_table.upsert(makeRecord(retryableSession, 1, opTime(11))), boost::none);
    assertOpen({started});

    ASSERT_EQ(_table.upsert(makeTxnRecord(txnSession, 1, opTime(12), State::kCommitted)),
              boost::none);
    assertOpen({});

    // Start, prepare, then commit.
    const auto started2 = makeTxnRecord(txnSession, 2, opTime(13), State::kInProgress);
    ASSERT_EQ(_table.upsert(started2), boost::none);
    assertOpen({started2});
    const auto prepared2 = makeTxnRecord(txnSession, 2, opTime(14), State::kPrepared);
    ASSERT_EQ(_table.upsert(prepared2), boost::none);
    assertOpen({prepared2});
    ASSERT_EQ(_table.upsert(makeTxnRecord(txnSession, 2, opTime(15), State::kCommitted)),
              boost::none);
    assertOpen({});

    // Start, then abort.
    ASSERT_EQ(_table.upsert(makeTxnRecord(txnSession, 3, opTime(16), State::kInProgress)),
              boost::none);
    ASSERT_EQ(_table.upsert(makeTxnRecord(txnSession, 3, opTime(17), State::kAborted)),
              boost::none);
    assertOpen({});

    // Prepare, then abort.
    const auto prepared4 = makeTxnRecord(txnSession, 4, opTime(18), State::kPrepared);
    ASSERT_EQ(_table.upsert(prepared4), boost::none);
    assertOpen({prepared4});
    const auto aborted4 = makeTxnRecord(txnSession, 4, opTime(19), State::kAborted);
    ASSERT_EQ(_table.upsert(aborted4), boost::none);
    assertOpen({});

    // An ignored upsert of an open record leaves the set as it was.
    ASSERT_EQ(_table.upsert(prepared4), aborted4->getLastWriteOpTime());
    assertOpen({});

    // An ignored upsert of a closed record keeps an open entry in the set.
    const auto started5 = makeTxnRecord(txnSession, 5, opTime(20), State::kInProgress);
    ASSERT_EQ(_table.upsert(started5), boost::none);
    ASSERT_EQ(_table.upsert(aborted4), started5->getLastWriteOpTime());
    assertOpen({started5});

    // Internal child sessions and their parents are tracked separately.
    const auto childStarted = makeTxnRecord(child, 0, opTime(21), State::kInProgress);
    const auto parentPrepared = makeTxnRecord(parent, 7, opTime(22), State::kPrepared);
    ASSERT_EQ(_table.upsert(childStarted), boost::none);
    ASSERT_EQ(_table.upsert(parentPrepared), boost::none);
    assertOpen({started5, childStarted, parentPrepared});

    // Removal.
    ASSERT_TRUE(_table.remove(child));
    assertOpen({started5, parentPrepared});
    ASSERT_FALSE(_table.removeIfOlderThan(parent, opTime(22)));
    assertOpen({started5, parentPrepared});
    ASSERT_TRUE(_table.removeIfOlderThan(parent, opTime(23)));
    assertOpen({started5});
    ASSERT_TRUE(_table.remove(txnSession));
    assertOpen({});
}

TEST_F(SessionTableTest, OpenTransactionsAcrossPartitions) {
    using State = DurableTxnStateEnum;
    const std::vector<boost::optional<State>> states{
        boost::none, State::kInProgress, State::kPrepared, State::kCommitted, State::kAborted};

    std::vector<LogicalSessionId> lsids;
    for (unsigned i = 0; i < 200; ++i) {
        lsids.push_back(makeLogicalSessionIdForTest());
        auto record = makeMutableRecord(lsids.back(), 1, opTime(i + 1));
        record->setState(states[i % states.size()]);
        ASSERT_EQ(_table.upsert(std::move(record)), boost::none);
    }
    ASSERT_EQ(80U, _table.getOpenTransactions().size());
    assertOpenTransactionsMatchScan(lsids);

    for (size_t i = 0; i < lsids.size(); i += 3) {
        ASSERT_TRUE(_table.remove(lsids[i]));
    }
    assertOpenTransactionsMatchScan(lsids);
}

TEST_F(SessionTableTest, ConcurrentUpsertsAndReadsAcrossPartitions) {
    constexpr int kNumWriters = 8;
    constexpr int kNumReaders = 4;
    constexpr int kOwnSessionsPerWriter = 32;
    constexpr int kOpsPerWriter = 4000;

    // Every writer upserts its own sessions, which spread across the partitions and alternate
    // between an open and a committed transaction, and two sessions shared by all writers:
    // 'shared', and the child of 'parent' that the writer owns.
    const auto shared = makeLogicalSessionIdForTest();
    const auto parent = makeLogicalSessionIdForTest();
    std::vector<LogicalSessionId> children;
    std::vector<std::vector<LogicalSessionId>> ownSessions(kNumWriters);
    for (int w = 0; w < kNumWriters; ++w) {
        children.push_back(makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, w));
        for (int i = 0; i < kOwnSessionsPerWriter; ++i) {
            ownSessions[w].push_back(makeLogicalSessionIdForTest());
        }
    }

    // Optimes are unique across writers and increase with 'op' for each writer.
    auto opTimeFor = [](int writer, int op) {
        return opTime(static_cast<unsigned>(op * kNumWriters + writer + 1));
    };

    unittest::Barrier barrier(kNumWriters + kNumReaders);
    Atomic<int> failures{0};
    Atomic<int> writersDone{0};
    std::vector<stdx::thread> threads;

    for (int w = 0; w < kNumWriters; ++w) {
        threads.emplace_back([&, w] {
            barrier.countDownAndWait();
            for (int op = 0; op < kOpsPerWriter; ++op) {
                const auto ot = opTimeFor(w, op);
                const auto& own = ownSessions[w][op % kOwnSessionsPerWriter];
                // Assertions throw, so failures are counted and checked after the join.
                const auto state = op % 2 == 0 ? DurableTxnStateEnum::kInProgress
                                               : DurableTxnStateEnum::kCommitted;
                if (_table.upsert(makeTxnRecord(own, op, ot, state)).has_value() ||
                    _table.upsert(makeRecord(children[w], op, ot)).has_value()) {
                    failures.fetchAndAdd(1);
                }
                (void)_table.upsert(makeRecord(shared, op, ot));
                const auto ownRecord = _table.get(own);
                if (!ownRecord || ownRecord->getLastWriteOpTime() != ot) {
                    failures.fetchAndAdd(1);
                }
            }
            writersDone.fetchAndAdd(1);
        });
    }

    for (int r = 0; r < kNumReaders; ++r) {
        threads.emplace_back([&] {
            barrier.countDownAndWait();
            while (writersDone.load() < kNumWriters) {
                if (auto record = _table.get(shared); record && record->getSessionId() != shared) {
                    failures.fetchAndAdd(1);
                }
                const auto familyRecords = _table.getChildren(parent);
                if (familyRecords.size() > static_cast<size_t>(kNumWriters)) {
                    failures.fetchAndAdd(1);
                }
                for (const auto& record : familyRecords) {
                    if (!record || record->getParentSessionId() != parent) {
                        failures.fetchAndAdd(1);
                    }
                }
                for (const auto& record : _table.getOpenTransactions()) {
                    if (!record || record->getState() != DurableTxnStateEnum::kInProgress) {
                        failures.fetchAndAdd(1);
                    }
                }
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }
    ASSERT_EQ(0, failures.load());

    std::vector<SessionTable::Record> entries;
    for (int w = 0; w < kNumWriters; ++w) {
        // Each own session's last write was the last op that cycled to it.
        for (int i = 0; i < kOwnSessionsPerWriter; ++i) {
            const auto lastOp = kOpsPerWriter - kOwnSessionsPerWriter + i;
            auto record = _table.get(ownSessions[w][i]);
            ASSERT_TRUE(record);
            ASSERT_EQ(opTimeFor(w, lastOp), record->getLastWriteOpTime());
            entries.push_back(std::move(record));
        }
        auto childRecord = _table.get(children[w]);
        ASSERT_TRUE(childRecord);
        ASSERT_EQ(opTimeFor(w, kOpsPerWriter - 1), childRecord->getLastWriteOpTime());
        entries.push_back(std::move(childRecord));
    }

    // The shared session holds the latest write of all, whatever order the writers ran in.
    auto sharedRecord = _table.get(shared);
    ASSERT_TRUE(sharedRecord);
    ASSERT_EQ(opTimeFor(kNumWriters - 1, kOpsPerWriter - 1), sharedRecord->getLastWriteOpTime());
    entries.push_back(std::move(sharedRecord));

    ASSERT_EQ(static_cast<size_t>(kNumWriters), _table.getChildren(parent).size());
    assertCounters(entries);

    std::vector<LogicalSessionId> lsids{shared};
    lsids.insert(lsids.end(), children.begin(), children.end());
    for (const auto& own : ownSessions) {
        lsids.insert(lsids.end(), own.begin(), own.end());
    }
    assertOpenTransactionsMatchScan(lsids);
}

TEST_F(SessionTableTest, RemoveAllAtOrBeforeRacesUpserts) {
    constexpr int kNumWriters = 4;
    constexpr int kNumSessions = 256;
    constexpr int kNumRewritten = kNumSessions / 2;
    constexpr int kSessionsPerWriter = kNumRewritten / kNumWriters;
    constexpr int kOpsPerWriter = 4000;
    constexpr unsigned kBound = kNumSessions;

    // Every session starts with a committed record at or before the bound. The first
    // 'kNumRewritten' are rewritten after the bound, session i by writer i % kNumWriters,
    // alternating between an open and a committed transaction; the rest keep their first record.
    std::vector<LogicalSessionId> lsids;
    for (int i = 0; i < kNumSessions; ++i) {
        lsids.push_back(makeLogicalSessionIdForTest());
        ASSERT_EQ(_table.upsert(makeTxnRecord(
                      lsids.back(), 0, opTime(i + 1), DurableTxnStateEnum::kCommitted)),
                  boost::none);
    }
    auto opTimeFor = [](int writer, int op) {
        return opTime(kBound + 1 + static_cast<unsigned>(op * kNumWriters + writer));
    };
    auto sessionIndexFor = [](int writer, int op) {
        return (op % kSessionsPerWriter) * kNumWriters + writer;
    };

    unittest::Barrier barrier(kNumWriters + 1);
    Atomic<int> failures{0};
    Atomic<int> writersDone{0};
    int64_t numRemoved = 0;
    std::vector<stdx::thread> threads;

    for (int w = 0; w < kNumWriters; ++w) {
        threads.emplace_back([&, w] {
            barrier.countDownAndWait();
            for (int op = 0; op < kOpsPerWriter; ++op) {
                const auto ot = opTimeFor(w, op);
                const auto& lsid = lsids[sessionIndexFor(w, op)];
                const auto state = op % 2 == 0 ? DurableTxnStateEnum::kInProgress
                                               : DurableTxnStateEnum::kCommitted;
                // A write after the bound is never removed, so the writer reads it back.
                if (_table.upsert(makeTxnRecord(lsid, op + 1, ot, state)).has_value()) {
                    failures.fetchAndAdd(1);
                }
                const auto record = _table.get(lsid);
                if (!record || record->getLastWriteOpTime() != ot) {
                    failures.fetchAndAdd(1);
                }
            }
            writersDone.fetchAndAdd(1);
        });
    }

    threads.emplace_back([&] {
        barrier.countDownAndWait();
        while (writersDone.load() < kNumWriters) {
            numRemoved += _table.removeAllAtOrBefore(Timestamp(1, kBound));
        }
    });

    for (auto& thread : threads) {
        thread.join();
    }
    ASSERT_EQ(0, failures.load());

    numRemoved += _table.removeAllAtOrBefore(Timestamp(1, kBound));
    ASSERT_GTE(numRemoved, kNumSessions - kNumRewritten);

    std::vector<SessionTable::Record> entries;
    for (int i = 0; i < kNumSessions; ++i) {
        auto record = _table.get(lsids[i]);
        if (i >= kNumRewritten) {
            ASSERT_FALSE(record);
            continue;
        }
        // The session holds the last op that cycled to it.
        const auto lastOp = kOpsPerWriter - kSessionsPerWriter + i / kNumWriters;
        ASSERT_TRUE(record);
        ASSERT_EQ(opTimeFor(i % kNumWriters, lastOp), record->getLastWriteOpTime());
        entries.push_back(std::move(record));
    }
    assertCounters(entries);
    assertOpenTransactionsMatchScan(lsids);
}

TEST(SessionTablePartitionsTest, DefaultIsTwiceTheCoreCountBetween1And64) {
    PartitionsGuard guard(0);
    const auto expected =
        std::clamp<size_t>(2 * ProcessInfo::getNumAvailableCores(), size_t{1}, size_t{64});

    ASSERT_EQ(expected, SessionTable().numPartitions_forTest());
    // The computed count is published so getParameter reports the partitions in use.
    ASSERT_EQ(static_cast<int>(expected), gSessionTablePartitions);
}

TEST(SessionTablePartitionsTest, OverrideIsUsedAsGiven) {
    for (int numPartitions : {1, 7, 256}) {
        PartitionsGuard guard(numPartitions);
        ASSERT_EQ(static_cast<size_t>(numPartitions), SessionTable().numPartitions_forTest());
    }
}

TEST(SessionTablePartitionsTest, OverrideIsAtMost1024) {
    PartitionsGuard guard(0);
    auto* parameter = ServerParameterSet::getNodeParameterSet()->get("sessionTablePartitions");
    ASSERT_OK(parameter->setFromString("1024"));
    ASSERT_EQ(1024, gSessionTablePartitions);
    ASSERT_NOT_OK(parameter->setFromString("1025"));
    ASSERT_EQ(1024, gSessionTablePartitions);
}

TEST(SessionTablePartitionsTest, SinglePartition) {
    PartitionsGuard guard(1);
    SessionTable table;
    ASSERT_EQ(1U, table.numPartitions_forTest());

    // Two session families and an unrelated session share the one partition.
    const auto parent1 = makeLogicalSessionIdForTest();
    const auto child1 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent1, 1);
    const auto parent2 = makeLogicalSessionIdForTest();
    const auto child2 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent2, 1);
    const auto other = makeLogicalSessionIdForTest();

    const auto child1Record = makeRecord(child1, 0, opTime(10));
    const auto child2Record = makeRecord(child2, 0, opTime(11));
    const auto otherRecord = makeTxnRecord(other, 1, opTime(12), DurableTxnStateEnum::kPrepared);
    ASSERT_EQ(table.upsert(makeRecord(parent1, 1, opTime(9))), boost::none);
    ASSERT_EQ(table.upsert(child1Record), boost::none);
    ASSERT_EQ(table.upsert(child2Record), boost::none);
    ASSERT_EQ(table.upsert(otherRecord), boost::none);

    ASSERT_EQ(4, table.getNumEntries());
    ASSERT_TRUE(std::vector<SessionTable::Record>{child1Record} == table.getChildren(parent1));
    ASSERT_TRUE(std::vector<SessionTable::Record>{child2Record} == table.getChildren(parent2));
    ASSERT_TRUE(std::vector<SessionTable::Record>{otherRecord} == table.getOpenTransactions());

    ASSERT_TRUE(table.remove(parent1));
    ASSERT_TRUE(std::vector<SessionTable::Record>{child1Record} == table.getChildren(parent1));
    ASSERT_TRUE(table.remove(child1));
    ASSERT_TRUE(table.getChildren(parent1).empty());
    ASSERT_TRUE(std::vector<SessionTable::Record>{child2Record} == table.getChildren(parent2));
    ASSERT_EQ(2, table.getNumEntries());
}

// Every table operation can run while a session catalog partition is held, including the ones that
// lock each table partition in turn.
TEST(SessionTableLockOrderTest, TableOperationsRunWhileHoldingCatalogPartition) {
    SessionCatalog catalog;
    SessionTable table;
    const auto parent = makeLogicalSessionIdForTest();
    const auto child = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parent, 1);
    const auto childRecord = makeRecord(child, 0, opTime(10));
    const auto openRecord = makeTxnRecord(parent, 1, opTime(11), DurableTxnStateEnum::kInProgress);

    bool ran = false;
    catalog.scanSession(
        parent,
        [&](ObservableSession&) {
            ASSERT_EQ(table.upsert(childRecord), boost::none);
            ASSERT_EQ(table.upsert(openRecord), boost::none);
            ASSERT_EQ(childRecord, table.get(child));
            ASSERT_TRUE(std::vector<SessionTable::Record>{childRecord} ==
                        table.getChildren(parent));
            ASSERT_TRUE(std::vector<SessionTable::Record>{openRecord} ==
                        table.getOpenTransactions());
            ASSERT_EQ(1, table.removeAllAtOrBefore(Timestamp(1, 11)));
            ASSERT_FALSE(table.removeIfOlderThan(parent, opTime(11)));
            ASSERT_TRUE(table.remove(parent));
            ran = true;
        },
        SessionCatalog::ScanSessionCreateSession::kYes);
    ASSERT_TRUE(ran);
    ASSERT_EQ(0, table.getNumEntries());
}

#ifdef MONGO_CONFIG_DEBUG_BUILD
// Locks the same partition twice, which would deadlock without the check.
DEATH_TEST_REGEX(SessionTableLockOrderDeathTest,
                 TablePartitionWhileHoldingTablePartition,
                 "Locked a second session table partition") {
    SessionTable table;
    const auto lsid = makeLogicalSessionIdForTest();
    table.withPartitionLocked_forTest(lsid, [&] { (void)table.get(lsid); });
}

DEATH_TEST_REGEX(SessionTableLockOrderDeathTest,
                 CatalogPartitionWhileHoldingTablePartition,
                 "Locked a session catalog partition while holding a session table partition") {
    SessionCatalog catalog;
    SessionTable table;
    const auto lsid = makeLogicalSessionIdForTest();
    table.withPartitionLocked_forTest(
        lsid, [&] { catalog.scanSession(lsid, [](ObservableSession&) {}); });
}
#endif

}  // namespace
}  // namespace mongo
