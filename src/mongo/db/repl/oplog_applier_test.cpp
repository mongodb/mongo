// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/oplog_applier.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/oplog_applier_batcher_test_fixture.h"
#include "mongo/db/repl/oplog_buffer_blocking_queue.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/tenant_id.h"
#include "mongo/platform/atomic.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/clock_source_mock.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"

#include <limits>
#include <string>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <fmt/format.h>

namespace mongo {
namespace repl {
namespace {
using namespace std::literals::string_view_literals;

constexpr std::size_t kTestOplogBufferSize = 64 * 1024 * 1024;
constexpr std::size_t kTestOplogBufferCount = std::numeric_limits<std::size_t>::max();

/**
 * Minimal implementation of OplogApplier for testing.
 * executor::TaskExecutor is required only to test startup().
 */
class OplogApplierMock : public OplogApplier {
    OplogApplierMock(const OplogApplierMock&) = delete;
    OplogApplierMock& operator=(const OplogApplierMock&) = delete;

public:
    explicit OplogApplierMock(OplogBuffer* oplogBuffer);

    void _run(OplogBuffer* oplogBuffer) final;
    StatusWith<OpTime> _applyOplogBatch(OperationContext* opCtx, std::vector<OplogEntry> ops) final;
};

OplogApplierMock::OplogApplierMock(OplogBuffer* oplogBuffer)
    : OplogApplier(nullptr,
                   oplogBuffer,
                   nullptr,
                   OplogApplier::Options(OplogApplication::Mode::kSecondary)) {}

void OplogApplierMock::_run(OplogBuffer* oplogBuffer) {}

StatusWith<OpTime> OplogApplierMock::_applyOplogBatch(OperationContext* opCtx,
                                                      std::vector<OplogEntry> ops) {
    return OpTime();
}

class OplogApplierTest : public ServiceContextTest {
public:
    using ServiceContextTest::ServiceContextTest;

    void setUp() override;
    void tearDown() override;
    virtual OperationContext* opCtx() {
        return _opCtxHolder.get();
    }

protected:
    std::unique_ptr<OplogBuffer> _buffer;
    std::unique_ptr<OplogApplier> _applier;
    ServiceContext::UniqueOperationContext _opCtxHolder;
    OplogApplier::BatchLimits _limits;
};

void OplogApplierTest::setUp() {
    ServiceContextTest::setUp();
    _buffer =
        std::make_unique<OplogBufferBlockingQueue>(kTestOplogBufferSize, kTestOplogBufferCount);
    _applier = std::make_unique<OplogApplierMock>(_buffer.get());
    _opCtxHolder = makeOperationContext();

    _limits.bytes = std::numeric_limits<decltype(_limits.bytes)>::max();
    _limits.ops = std::numeric_limits<decltype(_limits.ops)>::max();
}

void OplogApplierTest::tearDown() {
    _limits = {};
    _opCtxHolder = {};
    _applier = {};
    _buffer = {};
    ServiceContextTest::tearDown();
}

const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "test"sv);

TEST_F(OplogApplierTest, GetNextApplierBatchReturnsBadValueIfAnyOplogEntryHasWrongVersion) {
    unittest::ServerParameterGuard featureFlagController("featureFlagReduceMajorityWriteLatency",
                                                         false);
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "foo")));
    auto secondEntry =
        makeInsertOplogEntry(2,
                             NamespaceString::createNamespaceString_forTest(dbName, "bar"),
                             boost::none,
                             OplogEntry::kOplogVersion - 1);
    srcOps.push_back(secondEntry);
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch = _applier->getNextApplierBatch(opCtx(), _limits);
    ASSERT_EQUALS(ErrorCodes::BadValue, batch.getStatus().code());
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsCrudOps) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "foo")));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(srcOps.size(), batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsUnpreparedApplyOpsOpWithOtherOps) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(makeApplyOpsOplogEntry(1, false));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchReturnsSystemDotViewsOpInOwnBatch) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(makeInsertOplogEntry(1, NamespaceString::makeSystemDotViewsNamespace(dbName)));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchReturnsServerConfigurationOpInOwnBatch) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(makeInsertOplogEntry(1, NamespaceString::kServerConfigurationNamespace));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchReturnsConfigReshardingDonorOpInOwnBatch) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(makeInsertOplogEntry(1, NamespaceString::kDonorReshardingOperationsNamespace));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsUnpreparedCommitTransactionOpWithOtherOps) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(makeCommitTransactionOplogEntry(1, dbName, false, 3));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsPreparedApplyOpsOrPreparedCommits) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(makeApplyOpsOplogEntry(1, /*prepare=*/true));
    srcOps.push_back(makeApplyOpsOplogEntry(2, /*prepare=*/true));
    srcOps.push_back(makeCommitTransactionOplogEntry(3, dbName, /*prepared=*/true));
    srcOps.push_back(makeAbortTransactionOplogEntry(4, dbName));
    srcOps.push_back(makeApplyOpsOplogEntry(5, /*prepare=*/true));
    srcOps.push_back(makeApplyOpsOplogEntry(6, /*prepare=*/true));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Prepares can be batched together.
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);

    // Prepared commit or abort must start a new batch with commits or aborts only.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[2], batch[0]);
    ASSERT_EQUALS(srcOps[3], batch[1]);

    // Prepares can be batched together.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[4], batch[0]);
    ASSERT_EQUALS(srcOps[5], batch[1]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsCrudOpsWithPreparedApplyOpsOrPreparedCommits) {
    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    srcOps.push_back(makeInsertOplogEntry(1, nss));
    srcOps.push_back(makeApplyOpsOplogEntry(2, /*prepare=*/true));
    srcOps.push_back(makeApplyOpsOplogEntry(3, /*prepare=*/true));
    srcOps.push_back(makeCommitTransactionOplogEntry(4, dbName, /*prepared=*/true));
    srcOps.push_back(makeInsertOplogEntry(5, nss));
    srcOps.push_back(makeAbortTransactionOplogEntry(6, dbName));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Prepares can be batched together with normal CRUDs.
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(3U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);
    ASSERT_EQUALS(srcOps[2], batch[2]);

    // Prepared commit must start a new batch.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[3], batch[0]);

    // CRUD op cannot be in the same batch with the previous prepared commit.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[4], batch[0]);

    // Prepared abort must start a new batch.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[5], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsDBCheckWithCrudOps) {
    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    srcOps.push_back(makeInsertOplogEntry(1, nss));
    // The DBCheck oplog shouldn't be batched with any preceding oplog, but it can be batched with
    // any subsequent oplog that is batchable.
    srcOps.push_back(makeDBCheckBatchEntry(2, nss));
    srcOps.push_back(makeApplyOpsOplogEntry(3, /*prepare=*/false));
    srcOps.push_back(makeInsertOplogEntry(4, nss));
    srcOps.push_back(makeApplyOpsOplogEntry(5, /*prepare=*/true));

    // The DBCheck oplog shouldn't be batched with the previous DBCheck oplog.
    srcOps.push_back(makeDBCheckBatchEntry(6, nss));
    srcOps.push_back(makeInsertOplogEntry(7, nss));

    // DBCheck oplog shouldn't be batched with a prepared commit that follows it as prepared commit
    // must start a new batch.
    srcOps.push_back(makeCommitTransactionOplogEntry(8, dbName, /*prepared=*/true));

    // DBCheck oplog shouldn't be batched with a prepared commit that precedes it.
    srcOps.push_back(makeDBCheckBatchEntry(9, nss));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // 1st batch: [insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);

    // 2nd batch: [DBCheck, Unprepared ApplyOps, Insert, Prepared ApplyOps]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(4U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[1], batch[0]);
    ASSERT_EQUALS(srcOps[2], batch[1]);
    ASSERT_EQUALS(srcOps[3], batch[2]);
    ASSERT_EQUALS(srcOps[4], batch[3]);

    // 3rd batch:  [DBCheck, Insert]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[5], batch[0]);
    ASSERT_EQUALS(srcOps[6], batch[1]);

    // 4th batch: [Commit]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[7], batch[0]);

    // 5th batch: [Dbcheck]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[8], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsNewPrimary) {
    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    srcOps.push_back(makeInsertOplogEntry(1, nss));

    // The New Primary oplog shouldn't be batched with any preceding oplog, but it can be batched
    // with any subsequent oplog that is batchable.
    srcOps.push_back(makeNewPrimaryBatchEntry(2));
    srcOps.push_back(makeApplyOpsOplogEntry(3, /*prepare=*/false));
    srcOps.push_back(makeInsertOplogEntry(4, nss));
    srcOps.push_back(makeApplyOpsOplogEntry(5, /*prepare=*/true));

    // The New Primary oplog shouldn't be batched with the previous New Primary oplog.
    srcOps.push_back(makeNewPrimaryBatchEntry(6));
    srcOps.push_back(makeInsertOplogEntry(7, nss));

    // New Primary oplog shouldn't be batched with a prepared commit that follows it as prepared
    // commit must start a new batch.
    srcOps.push_back(makeCommitTransactionOplogEntry(8, dbName, /*prepared=*/true));

    // New Primary oplog shouldn't be batched with a prepared commit that precedes it.
    srcOps.push_back(makeNewPrimaryBatchEntry(9));

    // New Primary oplog shouldn't be batched with a DBCCheck that follows it as DBCheck
    // must start a new batch.
    srcOps.push_back(makeDBCheckBatchEntry(10, nss));

    // New Primary oplog shouldn't be batched with a DBCheck that precedes it.
    srcOps.push_back(makeNewPrimaryBatchEntry(11));

    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // 1st batch: [insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);

    // 2nd batch: [New Primary, Unprepared ApplyOps, Insert, Prepared ApplyOps]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(4U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[1], batch[0]);
    ASSERT_EQUALS(srcOps[2], batch[1]);
    ASSERT_EQUALS(srcOps[3], batch[2]);
    ASSERT_EQUALS(srcOps[4], batch[3]);

    // 3rd batch:  [New Primary, Insert]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[5], batch[0]);
    ASSERT_EQUALS(srcOps[6], batch[1]);

    // 4th batch: [Commit]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[7], batch[0]);

    // 5th batch: [New Primary]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[8], batch[0]);

    // 6th batch: [Dbcheck]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[9], batch[0]);

    // 7th batch: [New Primary]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[10], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsNewPrimaryAnnouncingRecordIdsGroup) {
    // A new-primary no-op that announces a Replicated RecordIds group is still recognized as a
    // new-primary no-op, so it starts a new batch.
    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    srcOps.push_back(makeInsertOplogEntry(1, nss));
    srcOps.push_back(makeNewPrimaryBatchEntry(
        2, RecordIdsGroupMembership{UUID::gen(), OpTime(Timestamp(2, 1), 1)}));
    srcOps.push_back(makeInsertOplogEntry(3, nss));
    EXPECT_TRUE(srcOps[1].isNewPrimaryNoop());
    EXPECT_TRUE(srcOps[1].getNewPrimaryRecordIdsGroup());

    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // 1st batch: [insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);

    // 2nd batch starts with the new-primary no-op.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(srcOps[1], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchChecksBatchLimitsForNumberOfOperations) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(3, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(4, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(5, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Set batch limits so that each batch contains a maximum of 'BatchLimit::ops'.
    _limits.ops = 3U;

    // First batch: [insert, insert, insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(3U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);
    ASSERT_EQUALS(srcOps[2], batch[2]);

    // Second batch: [insert, insert]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[3], batch[0]);
    ASSERT_EQUALS(srcOps[4], batch[1]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchChecksBatchLimitsForSizeOfOperations) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(3, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Set batch limits so that only the first two operations can fit into the first batch.
    _limits.bytes =
        std::size_t(srcOps[0].getRawObjSizeBytes()) + std::size_t(srcOps[1].getRawObjSizeBytes());

    // First batch: [insert, insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);

    // Second batch: [insert]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[2], batch[0]);
}

TEST_F(OplogApplierTest,
       GetNextApplierBatchChecksBatchLimitsUsingEmbeddedCountInUnpreparedCommitTransactionOp1) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(makeCommitTransactionOplogEntry(2, dbName, false, 3));
    srcOps.push_back(
        makeInsertOplogEntry(3, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Set batch limits so that commit transaction entry has to go into next batch as the only entry
    // after taking into account the embedded op count.
    _limits.ops = 3U;

    // First batch: [insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);

    // Second batch: [commit]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[1], batch[0]);
}

TEST_F(OplogApplierTest,
       GetNextApplierBatchChecksBatchLimitsUsingEmbeddedCountInUnpreparedCommitTransactionOp2) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(makeCommitTransactionOplogEntry(3, dbName, false, 3));
    srcOps.push_back(
        makeInsertOplogEntry(4, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Set batch limits so that commit transaction entry has to go into next batch after taking into
    // account embedded op count.
    _limits.ops = 4U;

    // First batch: [insert, insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);

    // Second batch: [commit, insert]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[2], batch[0]);
    ASSERT_EQUALS(srcOps[3], batch[1]);
}

TEST_F(OplogApplierTest,
       GetNextApplierBatchChecksBatchLimitsUsingEmbeddedCountInUnpreparedCommitTransactionOp3) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(makeCommitTransactionOplogEntry(2, dbName, false, 5));
    srcOps.push_back(
        makeInsertOplogEntry(3, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Set batch limits so that commit transaction entry goes into its own batch because its
    // embedded count exceeds the batch limit for ops.
    _limits.ops = 4U;

    // First batch: [insert]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);

    // Second batch: [commit]
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[1], batch[0]);
}

TEST_F(OplogApplierTest, LastOpInLargeTransactionIsProcessedIndividually) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "bar")));

    // Makes entries with ts from range [2, 5).
    std::vector<OplogEntry> multiEntryTransaction =
        makeMultiEntryTransactionOplogEntries(2, dbName, /* prepared */ false, /* num entries*/ 3);
    for (const auto& entry : multiEntryTransaction) {
        srcOps.push_back(entry);
    }

    // Push one extra operation to ensure that the last oplog entry of a large transaction
    // is processed by itself.
    srcOps.push_back(
        makeInsertOplogEntry(5, NamespaceString::createNamespaceString_forTest(dbName, "bar")));

    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    // Set large enough batch limit to ensure that batcher is not batching because of limit, but
    // rather because it encountered the final oplog entry of a large transaction.
    _limits.ops = 10U;

    // First batch: [insert, applyOps, applyOps]
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(3U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);
    ASSERT_EQUALS(srcOps[2], batch[2]);

    // Second batch: [applyOps]. The last oplog entry of a large transaction must be processed by
    // itself.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[3], batch[0]);

    // Third batch: [insert]. The this confirms that the last oplog entry of a large txn will be
    // batched individually.
    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[4], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsCrudOpsWithTruncateRangeOnPreImagesCollection) {
    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    int oplogTs = 4;

    // First entry in batch is timestamped (5, 1)
    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));
    // Truncate preImages to (4, 1).
    // Should continue in current batch since maxTruncateTimestamp < firstEntryTimestamp
    srcOps.push_back(makeTruncateRangeOnPreImagesEntry(++oplogTs, 4));

    // Truncate preImages to (5, 1)
    // Should start a new batch since maxTruncateTimestamp == firstEntryTimestamp
    // New batch's first entry is timestamped (7, 1)
    srcOps.push_back(makeTruncateRangeOnPreImagesEntry(++oplogTs, 5));
    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));

    // Truncate preImages to (8, 1)
    // Should start a new batch since maxTruncateTimestamp > firstEntryTimestamp
    srcOps.push_back(makeTruncateRangeOnPreImagesEntry(++oplogTs, 8));
    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));

    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);
    ASSERT_EQUALS(srcOps[1], batch[1]);

    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[2], batch[0]);
    ASSERT_EQUALS(srcOps[3], batch[1]);

    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(2U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[4], batch[0]);
    ASSERT_EQUALS(srcOps[5], batch[1]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsCrudOpsWithTruncateRangeOnOplog) {
    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    int oplogTs = 0;

    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));
    srcOps.push_back(makeTruncateRangeOnOplogEntry(++oplogTs, 0));
    srcOps.push_back(makeTruncateRangeOnOplogEntry(++oplogTs, 1));
    srcOps.push_back(makeTruncateRangeOnOplogEntry(++oplogTs, 2));
    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));

    // Oplog truncation is always batched
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(5U, batch.size()) << toString(batch);
    for (int i = 0; i < 5; i++) {
        ASSERT_EQUALS(srcOps[i], batch[i]);
    }
}

TEST_F(OplogApplierTest, GetNextApplierBatchGroupsCrudOpsWithTruncateRangeOnNormalColls) {
    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    int oplogTs = 0;

    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));
    srcOps.push_back(makeTruncateRangeEntry(++oplogTs, nss, RecordId()));
    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));

    // Truncation on normal collections is always processed individually
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());
    auto batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[0], batch[0]);

    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[1], batch[0]);

    batch = unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
    ASSERT_EQUALS(1U, batch.size()) << toString(batch);
    ASSERT_EQUALS(srcOps[2], batch[0]);
}

TEST_F(OplogApplierTest, GetNextApplierBatchProcessesTruncateRangeIndividuallyDuringMagicRestore) {
    storageGlobalParams.magicRestore = true;
    ScopeGuard resetMagicRestore([] { storageGlobalParams.magicRestore = false; });

    std::vector<OplogEntry> srcOps;
    auto nss = NamespaceString::createNamespaceString_forTest(dbName, "bar");
    int oplogTs = 0;

    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));
    // Without magicRestore this would batch with the entry above.
    srcOps.push_back(makeTruncateRangeOnPreImagesEntry(++oplogTs, 0));
    // Without magicRestore, these entries would sit with each other.
    srcOps.push_back(makeTruncateRangeOnOplogEntry(++oplogTs, 1));
    srcOps.push_back(makeInsertOplogEntry(++oplogTs, nss));

    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    for (int i = 0; i < 4; i++) {
        auto batch =
            unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits)).getBatch();
        ASSERT_EQUALS(1U, batch.size()) << toString(batch);
        ASSERT_EQUALS(srcOps[i], batch[0]);
    }
}

class OplogApplierDelayTest : public OplogApplierTest {
public:
    std::unique_ptr<ScopedGlobalServiceContextForTest> makeScopedServiceContext() override {
        return std::make_unique<ScopedGlobalServiceContextForTest>(
            ServiceContext::make(std::make_unique<SharedClockSourceAdapter>(_mockClock),
                                 std::make_unique<SharedClockSourceAdapter>(_mockClock)));
    }

    void setUp() override {
        OplogApplierTest::setUp();

        // Avoid any issues due to a clock exactly at 0 (e.g. dates being default Date_t());
        _mockClock = std::make_shared<ClockSourceMock>();
        _mockClock->advance(Milliseconds(60000));

        // Use a smaller limit for these tests.
        _limits.ops = 3;
    }

    // Wait for the opCtx to be waited on, or for killWaits() to be run.
    bool waitForWait() {
        while (!_failWaits.load()) {
            if (opCtx()->isWaitingForConditionOrInterrupt())
                return true;
            sleepmillis(1);
        }
        return false;
    }

    // Ends any waitForWait calls.  Used to turn some potential hangs into outright failures.
    void killWaits() {
        _failWaits.store(true);
    }

protected:
    std::shared_ptr<ClockSourceMock> _mockClock = std::make_shared<ClockSourceMock>();
    ServiceContext::UniqueOperationContext _opCtxHolder;
    Atomic<bool> _failWaits{false};

private:
    std::string _origThreadName;
};

TEST_F(OplogApplierDelayTest, GetNextApplierBatchReturnsEmptyBatchImmediately) {
    auto batch =
        unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits, Milliseconds(10)));
    ASSERT_EQ(0, batch.count());
}

TEST_F(OplogApplierDelayTest, GetNextApplierBatchReturnsFullBatchImmediately) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "foo")));
    srcOps.push_back(
        makeInsertOplogEntry(2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
    srcOps.push_back(
        makeInsertOplogEntry(3, NamespaceString::createNamespaceString_forTest(dbName, "baz")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    auto batch =
        unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits, Milliseconds(10)));
    ASSERT_EQ(3, batch.count());
}

TEST_F(OplogApplierDelayTest, GetNextApplierBatchWaitsForBatchToFill) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "foo")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    stdx::thread insertThread([this, &srcOps] {
        ASSERT(waitForWait());
        {
            FailPointEnableBlock peekFailPoint("oplogBatcherPauseAfterSuccessfulPeek");
            srcOps.clear();
            srcOps.push_back(makeInsertOplogEntry(
                2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
            _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());
            peekFailPoint.wait();
            _mockClock->advance(Milliseconds(5));
        }
        ASSERT(waitForWait());
        srcOps.clear();
        srcOps.push_back(
            makeInsertOplogEntry(3, NamespaceString::createNamespaceString_forTest(dbName, "baz")));
        _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());
    });
    auto batch =
        unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits, Milliseconds(10)));
    ASSERT_EQ(3, batch.count());
    killWaits();
    insertThread.join();
}

TEST_F(OplogApplierDelayTest, GetNextApplierBatchWaitsForBatchToTimeout) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "foo")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    stdx::thread insertThread([this, &srcOps] {
        ASSERT(waitForWait());
        {
            FailPointEnableBlock peekFailPoint("oplogBatcherPauseAfterSuccessfulPeek");
            srcOps.clear();
            srcOps.push_back(makeInsertOplogEntry(
                2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
            _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());
            peekFailPoint.wait();
            _mockClock->advance(Milliseconds(5));
        }
        ASSERT(waitForWait());
        _mockClock->advance(Milliseconds(5));
    });
    auto batch =
        unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits, Milliseconds(10)));
    ASSERT_EQ(2, batch.count());
    killWaits();
    insertThread.join();
}

// Makes sure that interrupting the batch while waiting does interrupt the timeout,
// but does not throw or lose any data.
TEST_F(OplogApplierDelayTest, GetNextApplierBatchInterrupted) {
    std::vector<OplogEntry> srcOps;
    srcOps.push_back(
        makeInsertOplogEntry(1, NamespaceString::createNamespaceString_forTest(dbName, "foo")));
    _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());

    stdx::thread insertThread([this, &srcOps] {
        ASSERT(waitForWait());
        {
            FailPointEnableBlock peekFailPoint("oplogBatcherPauseAfterSuccessfulPeek");
            srcOps.clear();
            srcOps.push_back(makeInsertOplogEntry(
                2, NamespaceString::createNamespaceString_forTest(dbName, "bar")));
            _applier->enqueue(opCtx(), srcOps.cbegin(), srcOps.cend());
            peekFailPoint.wait();
            _mockClock->advance(Milliseconds(5));
        }
        ASSERT(waitForWait());
        opCtx()->markKilled(ErrorCodes::InterruptedAtShutdown);
    });
    auto batch =
        unittest::assertGet(_applier->getNextApplierBatch(opCtx(), _limits, Milliseconds(10)));
    ASSERT_EQ(2, batch.count());
    ASSERT_EQ(ErrorCodes::InterruptedAtShutdown, opCtx()->checkForInterruptNoAssert());
    killWaits();
    insertThread.join();
}

}  // namespace
}  // namespace repl
}  // namespace mongo
