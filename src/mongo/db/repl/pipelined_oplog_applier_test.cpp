// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/pipelined_oplog_applier.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/ticketing/admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/index/wildcard_access_method.h"
#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_applier.h"
#include "mongo/db/repl/oplog_applier_batcher_test_fixture.h"
#include "mongo/db/repl/oplog_applier_dispatch.h"
#include "mongo/db/repl/oplog_applier_impl_test_fixture.h"
#include "mongo/db/repl/oplog_applier_utils.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/pipelined_applier_otel_metrics.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/split_prepare_session_manager.h"
#include "mongo/db/repl/storage_interface_impl.h"
#include "mongo/db/replicated_fast_count/durable_size_metadata_gen.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/session_catalog.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog_entry.h"
#include "mongo/db/shard_role/shard_catalog/set_multikey_metadata_oplog_helpers.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/key_format.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/db/update/document_diff_serialization.h"
#include "mongo/db/update/update_oplog_entry_serialization.h"
#include "mongo/executor/network_interface_mock.h"
#include "mongo/executor/thread_pool_task_executor.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/concurrency/thread_name.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/future.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <boost/optional.hpp>

namespace mongo::repl {
namespace {

std::unique_ptr<PipelinedOplogApplier> makeApplier() {
    return std::make_unique<PipelinedOplogApplier>(
        /*executor=*/nullptr,
        /*oplogBuffer=*/nullptr,
        &noopOplogApplierObserver,
        /*replCoord=*/nullptr,
        /*storageInterface=*/nullptr,
        OplogApplier::Options(OplogApplication::Mode::kSecondary),
        /*numWorkers=*/16);
}

using PipelinedOplogApplierTest = ServiceContextTest;
using PipelinedOplogApplierDeathTest = ServiceContextTest;

// Creates a collection and index with untimestamped catalog writes.
UUID createCollectionWithIndex(OperationContext* opCtx,
                               const NamespaceString& nss,
                               const BSONObj& key) {
    UnreplicatedWritesBlock noRep(opCtx);
    auto uuid = createCollectionWithUuid(opCtx, nss);
    createIndex(opCtx, nss, uuid, BSON("v" << 2 << "name" << "idx" << "key" << key));
    return uuid;
}

// Checks the index's catalog multikey state after application.
void assertIndexMultikey(OperationContext* opCtx,
                         const NamespaceString& nss,
                         const std::string& indexName,
                         bool expected,
                         const MultikeyPaths& paths) {
    const auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead),
        MODE_IS);
    ASSERT_TRUE(coll.exists());
    const auto& collPtr = coll.getCollectionPtr();
    const auto* entry = collPtr->getIndexCatalog()->findIndexByName(opCtx, indexName);
    ASSERT_TRUE(entry);
    ASSERT_EQ(entry->isMultikey(opCtx, collPtr), expected);
    ASSERT_EQ(entry->getMultikeyPaths(opCtx, collPtr), paths);
}

TEST_F(PipelinedOplogApplierTest, ConstructsWithSecondaryMode) {
    auto applier = makeApplier();
    ASSERT_EQ(applier->getOptions().mode, OplogApplication::Mode::kSecondary);
}

DEATH_TEST_REGEX_F(PipelinedOplogApplierDeathTest,
                   ApplyOplogBatchIsUnimplemented,
                   "Hit a MONGO_UNIMPLEMENTED") {
    auto applier = makeApplier();
    applier->applyOplogBatch(/*opCtx=*/nullptr, {}).getStatus().ignore();
}

// Exercises applyWorkItem() and consumeWorkItem() against real oplog entries.
class PipelinedWorkItemTest : public OplogApplierImplTest {
protected:
    using WorkItem = PipelinedApplierWorkerPool::WorkItem;

    void setUp() override {
        OplogApplierImplTest::setUp();
        PipelinedApplyOtelMetrics::initialize();
    }

    // A work item bundled with the backing memory for its ops. WorkItem.ops holds
    // ApplierOperations whose pointers alias `backing`; the caller must keep `backing` alive for
    // as long as the item is being applied (i.e. until the worker pool has consumed it).
    struct OwnedWorkItem {
        std::vector<OplogEntry> backing;
        WorkItem item;
    };

    static OplogApplier::Options secondaryOptions() {
        return OplogApplier::Options(OplogApplication::Mode::kSecondary);
    }

    static OwnedWorkItem makeItem(std::vector<OplogEntry> ops) {
        OwnedWorkItem owned;
        owned.backing = std::move(ops);
        owned.item.ops.reserve(owned.backing.size());
        for (const auto& op : owned.backing) {
            owned.item.ops.emplace_back(&op);
        }
        return owned;
    }

    OplogEntry insertOp(const NamespaceString& nss, const BSONObj& doc) {
        return makeInsertDocumentOplogEntry(nextOpTime(), nss, doc);
    }

    OplogEntry updateOp(const NamespaceString& nss, const BSONObj& query, const BSONObj& setDoc) {
        return makeUpdateDocumentOplogEntry(nextOpTime(),
                                            nss,
                                            query,
                                            update_oplog_entry::makeDeltaOplogEntry(
                                                BSON(doc_diff::kUpdateSectionFieldName << setDoc)));
    }

    OplogEntry deleteOp(const NamespaceString& nss, const BSONObj& query) {
        return makeDeleteDocumentOplogEntry(nextOpTime(), nss, query);
    }

    long long countDocs(const NamespaceString& nss) {
        DBDirectClient client(_opCtx.get());
        return client.count(nss);
    }

    // Consumes items on one worker and reads each slice's results from its completed batch.
    std::vector<WorkerMultikeyPathInfo> consumeOnWorker(const OplogApplier::Options& options,
                                                        std::vector<OwnedWorkItem> items) {
        PipelinedApplierBatchTracker tracker;
        PipelinedApplierWorkerPool pool(
            /*numWorkers=*/1, [&](size_t workerIdx, const WorkItem& item) {
                consumeWorkItem(workerIdx, options, item, tracker);
            });
        for (auto& owned : items) {
            auto& item = owned.item;
            auto multikeyMetadata = std::make_shared<std::vector<WorkerMultikeyPathInfo>>(1);
            item.multikeyPathInfo = &(*multikeyMetadata)[0];
            item.batchRemainingWorkers =
                tracker.addBatch({.lastOpTime = item.ops.empty()
                                      ? OpTimeAndWallTime{}
                                      : OpTimeAndWallTime{item.ops.back()->getOpTime(),
                                                          item.ops.back()->getWallClockTime()},
                                  .multikeyMetadata = multikeyMetadata},
                                 1);
            pool.enqueue(0, std::move(item));
        }
        pool.shutdownAndJoin();
        std::vector<WorkerMultikeyPathInfo> multikey;
        // Every successfully consumed item completes its batch exactly once.
        for (size_t i = 0; i < items.size(); ++i) {
            auto batch = tracker.popCompletedBatch(Milliseconds(0));
            ASSERT_TRUE(batch);
            ASSERT_TRUE(batch->multikeyMetadata);
            ASSERT_EQ(batch->multikeyMetadata->size(), 1U);
            multikey.push_back((*batch->multikeyMetadata)[0]);
            tracker.onBatchPublished();
        }
        ASSERT_FALSE(tracker.popCompletedBatch(Milliseconds(0)));
        return multikey;
    }

    // Creates an empty indexed collection for multikey tracking tests.
    UUID createIndexedCollection(const BSONObj& key = BSON("a" << 1)) {
        return createCollectionWithIndex(_opCtx.get(), kNss, key);
    }

    const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.poa_apply");
};

TEST_F(PipelinedWorkItemTest, AppliesOpsInWorkItemOrder) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto options = secondaryOptions();

    // The final state is only correct if the ops are applied in the order given.
    auto owned = makeItem({insertOp(kNss, BSON("_id" << 0)),
                           updateOp(kNss, BSON("_id" << 0), BSON("a" << 1)),
                           updateOp(kNss, BSON("_id" << 0), BSON("a" << 2)),
                           insertOp(kNss, BSON("_id" << 1)),
                           deleteOp(kNss, BSON("_id" << 1))});
    WorkerMultikeyPathInfo multikey;
    ASSERT_OK(applyWorkItem(_opCtx.get(), options, owned.item, &multikey));

    ASSERT_EQ(countDocs(kNss), 1);
    ASSERT_TRUE(docExists(_opCtx.get(), kNss, BSON("_id" << 0 << "a" << 2)));
}

TEST_F(PipelinedWorkItemTest, GroupsConsecutiveInsertsOnTheSameCollection) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto options = secondaryOptions();

    std::vector<size_t> insertBatchSizes;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString&, const std::vector<BSONObj>& docs) {
            insertBatchSizes.push_back(docs.size());
        };

    auto item = makeItem({insertOp(kNss, BSON("_id" << 0)),
                          insertOp(kNss, BSON("_id" << 1)),
                          insertOp(kNss, BSON("_id" << 2))});
    WorkerMultikeyPathInfo multikey;
    ASSERT_OK(applyWorkItem(_opCtx.get(), options, item.item, &multikey));

    // Exactly one insert call, carrying all three documents: the shared apply path groups
    // consecutive inserts to one collection.
    ASSERT_EQ(insertBatchSizes, (std::vector<size_t>{3}));
    ASSERT_EQ(countDocs(kNss), 3);
}

TEST_F(PipelinedWorkItemTest, WriteConflictRetryCompletesBatchOnce) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto options = secondaryOptions();

    int insertAttempts = 0;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString&, const std::vector<BSONObj>&) {
            if (++insertAttempts == 1) {
                throwWriteConflictException("injected write conflict");
            }
        };

    consumeOnWorker(options, {makeItem({insertOp(kNss, BSON("_id" << 0))})});

    ASSERT_EQ(insertAttempts, 2);
    ASSERT_TRUE(docExists(_opCtx.get(), kNss, BSON("_id" << 0)));
}

TEST_F(PipelinedWorkItemTest, WriteConflictRetryRecordsMultikeyAndCompletesBatchOnce) {
    auto uuid = createIndexedCollection();
    const auto options = secondaryOptions();
    auto doc = BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2));
    auto op = insertOp(kNss, doc);

    int insertAttempts = 0;
    bool failedAttemptTrackedMultikey = false;
    _opObserver->onInsertsFn =
        [&](OperationContext* opCtx, const NamespaceString&, const std::vector<BSONObj>&) {
            if (++insertAttempts == 1) {
                failedAttemptTrackedMultikey = !MultikeyPathTracker::get(opCtx).isEmpty();
                throwWriteConflictException("injected write conflict");
            }
        };

    auto multikey = consumeOnWorker(options, {makeItem({op})});

    // Retry after multikey discovery must retain one timestamped result and complete the batch
    // once.
    ASSERT_EQ(insertAttempts, 2);
    ASSERT_TRUE(failedAttemptTrackedMultikey);
    const std::vector<WorkerMultikeyPathInfo> expected{
        {{kNss, uuid, "idx", {}, {{0U}}, op.getTimestamp()}},
    };
    ASSERT_EQ(multikey, expected);
    ASSERT_TRUE(docExists(_opCtx.get(), kNss, doc));
    ASSERT_EQ(countDocs(kNss), 1);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", false, MultikeyPaths({{}}));
}

TEST_F(PipelinedWorkItemTest, ReturnsErrorWhenCollectionIsMissingInSteadyState) {
    createDatabase(_opCtx.get(), kNss.db_forTest());
    const auto options = secondaryOptions();

    WorkerMultikeyPathInfo multikey;
    auto status = applyWorkItem(
        _opCtx.get(), options, makeItem({insertOp(kNss, BSON("_id" << 0))}).item, &multikey);

    ASSERT_EQ(status, ErrorCodes::NamespaceNotFound);
    ASSERT_FALSE(collectionExists(_opCtx.get(), kNss));
}

TEST_F(PipelinedWorkItemTest, IgnoresMissingCollectionWhenOptionsAllowIt) {
    createDatabase(_opCtx.get(), kNss.db_forTest());
    // kInitialSync is the mode whose Options set allowNamespaceNotFoundErrorsOnCrudOps.
    const OplogApplier::Options options(OplogApplication::Mode::kInitialSync);

    WorkerMultikeyPathInfo multikey;
    ASSERT_OK(applyWorkItem(
        _opCtx.get(), options, makeItem({insertOp(kNss, BSON("_id" << 0))}).item, &multikey));
    ASSERT_FALSE(collectionExists(_opCtx.get(), kNss));
}

TEST_F(PipelinedWorkItemTest, AppliesCommands) {
    const auto options = secondaryOptions();
    auto createOp = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kNss);

    WorkerMultikeyPathInfo multikey;
    ASSERT_OK(applyWorkItem(_opCtx.get(),
                            options,
                            makeItem({createOp, insertOp(kNss, BSON("_id" << 0))}).item,
                            &multikey));

    ASSERT_TRUE(collectionExists(_opCtx.get(), kNss));
    ASSERT_TRUE(docExists(_opCtx.get(), kNss, BSON("_id" << 0)));
}

TEST_F(PipelinedWorkItemTest, FallsBackToSingleInsertsWhenAnInjectedGroupedInsertFails) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto options = secondaryOptions();

    // Fail any insert carrying more than one document. This stands in for a grouped insert
    // hitting an error such as a duplicate key, after which the shared apply path applies the
    // ops one at a time so the failing op is isolated.
    std::vector<size_t> insertBatchSizes;
    _opObserver->onInsertsFn = [&](OperationContext*,
                                   const NamespaceString&,
                                   const std::vector<BSONObj>& docs) {
        insertBatchSizes.push_back(docs.size());
        uassert(ErrorCodes::OperationFailed, "injected grouped insert failure", docs.size() == 1);
    };

    WorkerMultikeyPathInfo multikey;
    ASSERT_OK(applyWorkItem(_opCtx.get(),
                            options,
                            makeItem({insertOp(kNss, BSON("_id" << 0)),
                                      insertOp(kNss, BSON("_id" << 1)),
                                      insertOp(kNss, BSON("_id" << 2))})
                                .item,
                            &multikey));

    // The grouped attempt, then each op individually.
    ASSERT_EQ(insertBatchSizes, (std::vector<size_t>{3, 1, 1, 1}));
    ASSERT_EQ(countDocs(kNss), 3);
}

TEST_F(PipelinedWorkItemTest, GroupedInsertFallbackPreservesMultikeyPathsAndTimestamps) {
    auto uuid = createIndexedCollection(BSON("a" << 1 << "b" << 1));
    const auto options = secondaryOptions();
    auto scalar = insertOp(kNss, BSON("_id" << 0 << "a" << 0 << "b" << 0));
    auto first = insertOp(kNss, BSON("_id" << 1 << "a" << BSON_ARRAY(1 << 2) << "b" << 1));
    auto second = insertOp(kNss, BSON("_id" << 2 << "a" << 2 << "b" << BSON_ARRAY(3 << 4)));

    std::vector<size_t> insertBatchSizes;
    bool failedGroupTrackedMultikey = false;
    _opObserver->onInsertsFn =
        [&](OperationContext* opCtx, const NamespaceString&, const std::vector<BSONObj>& docs) {
            insertBatchSizes.push_back(docs.size());
            if (docs.size() > 1) {
                failedGroupTrackedMultikey =
                    MultikeyPathTracker::get(opCtx).getMultikeyPathInfo().size() == 2;
                uasserted(ErrorCodes::OperationFailed, "injected grouped insert failure");
            }
        };

    auto multikey = consumeOnWorker(options, {makeItem({scalar, first, second})});

    // Individual retries must not duplicate paths or use the scalar insert's timestamp.
    ASSERT_EQ(insertBatchSizes, (std::vector<size_t>{3, 1, 1, 1}));
    ASSERT_TRUE(failedGroupTrackedMultikey);
    const std::vector<WorkerMultikeyPathInfo> expected{
        {
            {kNss, uuid, "idx", {}, {{0U}, {}}, first.getTimestamp()},
            {kNss, uuid, "idx", {}, {{}, {0U}}, second.getTimestamp()},
        },
    };
    ASSERT_EQ(multikey, expected);
    ASSERT_EQ(countDocs(kNss), 3);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", false, MultikeyPaths({{}, {}}));
}

TEST_F(PipelinedWorkItemTest, SetsWorkerOpCtxStates) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto options = secondaryOptions();

    // Recorded rather than asserted inside the hook: applyOplogBatchCommon is noexcept, so a
    // throwing ASSERT would terminate the test instead of failing it.
    bool observed = false;
    bool writesReplicated = true;
    bool enforcingConstraints = true;
    auto prepareConflictBehavior = PrepareConflictBehavior::block;
    auto admissionPriority = AdmissionContext::Priority::kNormal;
    _opObserver->onInsertsFn =
        [&](OperationContext* opCtx, const NamespaceString&, const std::vector<BSONObj>&) {
            observed = true;
            writesReplicated = opCtx->writesAreReplicated();
            enforcingConstraints = opCtx->isEnforcingConstraints();
            prepareConflictBehavior =
                shard_role_details::getRecoveryUnit(opCtx)->getPrepareConflictBehavior();
            admissionPriority = ExecutionAdmissionContext::get(opCtx).getPriority();
        };

    WorkerMultikeyPathInfo multikey;
    ASSERT_OK(applyWorkItem(
        _opCtx.get(), options, makeItem({insertOp(kNss, BSON("_id" << 0))}).item, &multikey));

    ASSERT_TRUE(observed);
    ASSERT_FALSE(writesReplicated);
    ASSERT_FALSE(enforcingConstraints);
    ASSERT_EQ(prepareConflictBehavior, PrepareConflictBehavior::ignoreAndAllowWrites);
    ASSERT_EQ(admissionPriority, AdmissionContext::Priority::kExempt);
}

TEST_F(PipelinedWorkItemTest, WorkerAppliesItemsInFifoOrder) {
    createCollectionWithUuid(_opCtx.get(), kNss);

    // Each item depends on the one before it, so the final state is only correct in FIFO order.
    std::vector<OwnedWorkItem> items;
    items.push_back(makeItem({insertOp(kNss, BSON("_id" << 0))}));
    items.push_back(makeItem({updateOp(kNss, BSON("_id" << 0), BSON("a" << 1))}));
    items.push_back(makeItem({insertOp(kNss, BSON("_id" << 1))}));
    items.push_back(makeItem({deleteOp(kNss, BSON("_id" << 1))}));
    consumeOnWorker(secondaryOptions(), std::move(items));

    ASSERT_EQ(countDocs(kNss), 1);
    ASSERT_TRUE(docExists(_opCtx.get(), kNss, BSON("_id" << 0 << "a" << 1)));
}

TEST_F(PipelinedWorkItemTest, TracksMultikeyWritesPerItemAtTheirOwnTimestamps) {
    auto uuid = createIndexedCollection();
    auto scalar = insertOp(kNss, BSON("_id" << 0 << "a" << 1));
    auto array = insertOp(kNss, BSON("_id" << 1 << "a" << BSON_ARRAY(2 << 3)));
    auto update = updateOp(kNss, BSON("_id" << 0), BSON("a" << BSON_ARRAY(4 << 5)));
    auto later = insertOp(kNss, BSON("_id" << 2 << "a" << 6));
    auto laterArray = insertOp(kNss, BSON("_id" << 3 << "a" << BSON_ARRAY(7 << 8)));
    std::vector<size_t> insertBatchSizes;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString&, const std::vector<BSONObj>& docs) {
            insertBatchSizes.push_back(docs.size());
        };

    // The grouped insert and update retain their timestamps; the next item inherits no paths.
    auto multikey = consumeOnWorker(
        secondaryOptions(),
        {makeItem({scalar, array, update}), makeItem({later}), makeItem({laterArray})});
    ASSERT_EQ(insertBatchSizes, (std::vector<size_t>{2, 1, 1}));
    ASSERT_EQ(countDocs(kNss), 4);
    const std::vector<WorkerMultikeyPathInfo> expected{
        {
            {kNss, uuid, "idx", {}, {{0U}}, array.getTimestamp()},
            {kNss, uuid, "idx", {}, {{0U}}, update.getTimestamp()},
        },
        {},
        {{kNss, uuid, "idx", {}, {{0U}}, laterArray.getTimestamp()}},
    };
    ASSERT_EQ(multikey, expected);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", false, MultikeyPaths({{}}));
}

TEST_F(PipelinedWorkItemTest, KeepsMultikeyResultsWithTheirBatchWhenALaterBatchFinishesFirst) {
    auto uuid = createIndexedCollection(BSON("a" << 1 << "b" << 1));
    auto first = insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2) << "b" << 1));
    auto second = insertOp(kNss, BSON("_id" << 1 << "a" << 1 << "b" << BSON_ARRAY(3 << 4)));
    auto later = insertOp(kNss, BSON("_id" << 2 << "a" << BSON_ARRAY(5 << 6) << "b" << 2));
    PipelinedApplierBatchTracker tracker;
    auto metadata = std::make_shared<std::vector<WorkerMultikeyPathInfo>>(4);
    std::weak_ptr<std::vector<WorkerMultikeyPathInfo>> weakMetadata = metadata;
    auto counter = tracker.addBatch({.lastOpTime = {second.getOpTime(), second.getWallClockTime()},
                                     .multikeyMetadata = metadata},
                                    2);
    auto laterMetadata = std::make_shared<std::vector<WorkerMultikeyPathInfo>>(4);
    std::weak_ptr<std::vector<WorkerMultikeyPathInfo>> weakLaterMetadata = laterMetadata;
    auto laterCounter =
        tracker.addBatch({.lastOpTime = {later.getOpTime(), later.getWallClockTime()},
                          .multikeyMetadata = laterMetadata},
                         1);
    auto firstOwned = makeItem({first});
    firstOwned.item.batchRemainingWorkers = counter;
    firstOwned.item.multikeyPathInfo = &(*metadata)[0];
    auto secondOwned = makeItem({second});
    secondOwned.item.batchRemainingWorkers = counter;
    secondOwned.item.multikeyPathInfo = &(*metadata)[3];
    auto laterOwned = makeItem({later});
    laterOwned.item.batchRemainingWorkers = laterCounter;
    laterOwned.item.multikeyPathInfo = &(*laterMetadata)[3];
    Notification<void> firstReached;
    Notification<void> releaseFirst;
    Notification<void> laterCompleted;
    Notification<void> firstConsumed;
    Notification<void> releaseFirstWorker;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString&, const std::vector<BSONObj>& docs) {
            if (docs.front()["_id"].Int() == 0) {
                if (!firstReached) {
                    firstReached.set();
                }
                releaseFirst.get();
            }
        };
    PipelinedApplierWorkerPool pool(4, [&](size_t workerIdx, const WorkItem& item) {
        consumeWorkItem(workerIdx, secondaryOptions(), item, tracker);
        if (workerIdx == 0) {
            firstConsumed.set();
            releaseFirstWorker.get();
        }
        if (item.batchRemainingWorkers == laterCounter) {
            laterCompleted.set();
        }
    });
    ON_BLOCK_EXIT([&] {
        if (!releaseFirst) {
            releaseFirst.set();
        }
        if (!releaseFirstWorker) {
            releaseFirstWorker.set();
        }
        pool.shutdownAndJoin();
    });
    pool.enqueue(0, std::move(firstOwned.item));
    pool.enqueue(3, std::move(secondOwned.item));
    pool.enqueue(3, std::move(laterOwned.item));
    metadata.reset();
    laterMetadata.reset();

    // Worker 3 finishes both of its slices while worker 0 still holds the first batch open.
    ASSERT_TRUE(firstReached.waitFor(_opCtx.get(), Seconds(60)));
    ASSERT_TRUE(laterCompleted.waitFor(_opCtx.get(), Seconds(60)));
    ASSERT_EQ(counter->load(), 1U);
    ASSERT_EQ(laterCounter->load(), 0U);
    ASSERT_FALSE(tracker.popCompletedBatch(Milliseconds(0)));
    releaseFirst.set();

    // Reading after batch completion must see both slices without relying on joining the workers.
    auto completed = tracker.popCompletedBatch(Seconds(60));
    ASSERT_TRUE(completed);
    ASSERT_EQ(completed->lastOpTime.opTime, second.getOpTime());
    ASSERT_TRUE(completed->multikeyMetadata);
    ASSERT_EQ(counter->load(), 0U);
    const std::vector<WorkerMultikeyPathInfo> expected{
        {{kNss, uuid, "idx", {}, {{0U}, {}}, first.getTimestamp()}},
        {},
        {},
        {{kNss, uuid, "idx", {}, {{}, {0U}}, second.getTimestamp()}},
    };
    ASSERT_EQ(*completed->multikeyMetadata, expected);
    tracker.onBatchPublished();

    auto completedLater = tracker.popCompletedBatch(Milliseconds(0));
    ASSERT_TRUE(completedLater);
    ASSERT_EQ(completedLater->lastOpTime.opTime, later.getOpTime());
    ASSERT_TRUE(completedLater->multikeyMetadata);
    ASSERT_NE(completedLater->multikeyMetadata, completed->multikeyMetadata);
    const std::vector<WorkerMultikeyPathInfo> expectedLater{
        {},
        {},
        {},
        {{kNss, uuid, "idx", {}, {{0U}, {}}, later.getTimestamp()}},
    };
    ASSERT_EQ(*completedLater->multikeyMetadata, expectedLater);
    tracker.onBatchPublished();
    ASSERT_FALSE(tracker.popCompletedBatch(Milliseconds(0)));

    // A completed work item can remain alive after its batch releases the borrowed metadata.
    ASSERT_TRUE(firstConsumed.waitFor(_opCtx.get(), Seconds(60)));
    ASSERT_FALSE(weakMetadata.expired());
    ASSERT_FALSE(weakLaterMetadata.expired());
    completed.reset();
    ASSERT_TRUE(weakMetadata.expired());
    ASSERT_FALSE(weakLaterMetadata.expired());
    completedLater.reset();
    ASSERT_TRUE(weakLaterMetadata.expired());
    releaseFirstWorker.set();
    pool.shutdownAndJoin();
}

TEST_F(PipelinedWorkItemTest, ClearsMultikeyTrackingWhenReusingAnOperationContext) {
    auto uuid = createIndexedCollection();
    auto op = insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)));
    WorkerMultikeyPathInfo multikey;
    ASSERT_OK(applyWorkItem(_opCtx.get(), secondaryOptions(), makeItem({op}).item, &multikey));
    const WorkerMultikeyPathInfo expected{
        {kNss, uuid, "idx", {}, {{0U}}, op.getTimestamp()},
    };
    ASSERT_EQ(multikey, expected);
    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    ASSERT_FALSE(tracker.isTrackingMultikeyPathInfo());
    ASSERT_TRUE(tracker.isEmpty());

    // Reusing the opCtx for a scalar write must not recapture the previous item's paths.
    multikey.clear();
    ASSERT_OK(applyWorkItem(_opCtx.get(),
                            secondaryOptions(),
                            makeItem({insertOp(kNss, BSON("_id" << 1 << "a" << 3))}).item,
                            &multikey));
    ASSERT_TRUE(multikey.empty());
    ASSERT_FALSE(tracker.isTrackingMultikeyPathInfo());
    ASSERT_TRUE(tracker.isEmpty());
}

TEST_F(PipelinedWorkItemTest, ClearsMultikeyTrackingOnApplicationFailure) {
    createIndexedCollection();
    bool hadTrackedPaths = false;
    _opObserver->onDeleteFn = [&](OperationContext* opCtx,
                                  const CollectionPtr&,
                                  StmtId,
                                  const BSONObj&,
                                  const OplogDeleteEntryArgs&) {
        hadTrackedPaths = !MultikeyPathTracker::get(opCtx).isEmpty();
        uasserted(ErrorCodes::OperationFailed, "injected failure after multikey insert");
    };
    WorkerMultikeyPathInfo multikey;
    auto status =
        applyWorkItem(_opCtx.get(),
                      secondaryOptions(),
                      makeItem({insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2))),
                                deleteOp(kNss, BSON("_id" << 0))})
                          .item,
                      &multikey);

    // A partially applied item exports no result and leaves no tracker state behind.
    ASSERT_EQ(status, ErrorCodes::OperationFailed);
    ASSERT_TRUE(hadTrackedPaths);
    ASSERT_TRUE(multikey.empty());
    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    ASSERT_FALSE(tracker.isTrackingMultikeyPathInfo());
    ASSERT_TRUE(tracker.isEmpty());
}

TEST_F(PipelinedWorkItemTest, PreservesExactWildcardMetadataPathsAtEachTimestamp) {
    const auto keyPattern = BSON("$**" << 1);
    const auto ordering = WildcardAccessMethod::makeOrdering(keyPattern);
    auto uuid = createIndexedCollection(keyPattern);
    auto first = insertOp(
        kNss,
        BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2) << "b" << BSON("c" << BSON_ARRAY(3 << 4))));
    auto second =
        insertOp(kNss, BSON("_id" << 1 << "a" << BSON_ARRAY(5 << 6) << "d" << BSON_ARRAY(7 << 8)));
    auto multikey = consumeOnWorker(secondaryOptions(), {makeItem({first, second})});

    // Repeated and nested paths must survive the handoff without leaking between write timestamps.
    ASSERT_EQ(multikey.size(), 1U);
    ASSERT_EQ(multikey[0].size(), 2U);
    ASSERT_EQ(multikey[0][0].earliestTimestamp, first.getTimestamp());
    ASSERT_EQ(multikey[0][1].earliestTimestamp, second.getTimestamp());
    std::vector<std::vector<std::string>> paths;
    for (const auto& info : multikey[0]) {
        ASSERT_EQ(info.collectionUUID, uuid);
        ASSERT_EQ(info.indexName, "idx");
        ASSERT_TRUE(info.multikeyPaths.empty());
        auto fieldPaths = set_multikey_metadata_oplog_helpers::extractFieldPathsFromMetadataKeys(
            info.multikeyMetadataKeys, ordering);
        std::sort(fieldPaths.begin(), fieldPaths.end());
        paths.push_back(std::move(fieldPaths));
    }
    ASSERT_EQ(paths[0], (std::vector<std::string>{"a", "b.c"}));
    ASSERT_EQ(paths[1], (std::vector<std::string>{"a", "d"}));
}

TEST_F(PipelinedWorkItemTest, AppliesSetMultikeyMetadataWithoutAccumulatingIt) {
    createIndexedCollection();
    auto op = makeCommandOplogEntry(nextOpTime(),
                                    kNss.getCommandNS(),
                                    BSON("setMultikeyMetadata"
                                         << kNss.ns_forTest() << "idxName" << "idx" << "paths"
                                         << multikey_paths::serialize(BSON("a" << 1), {{0U}})));
    auto multikey = consumeOnWorker(secondaryOptions(), {makeItem({op})});

    // Replicated multikey metadata is applied directly, even when the worker is tracking.
    ASSERT_EQ(multikey, std::vector<WorkerMultikeyPathInfo>(1));
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}}));
}

TEST_F(PipelinedWorkItemTest, WorkerAlwaysDefersCompoundAndWildcardMultikey) {
    const auto uuid = createIndexedCollection();
    const auto wildcardKey = BSON("$**" << 1);
    createIndex(
        _opCtx.get(), kNss, uuid, BSON("v" << 2 << "name" << "wildcard" << "key" << wildcardKey));
    const auto op = insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)));
    const auto multikey = consumeOnWorker(secondaryOptions(), {makeItem({op})});

    // The worker exports both indexes' metadata without changing their catalog multikey state.
    ASSERT_EQ(multikey.size(), 1U);
    ASSERT_EQ(multikey[0].size(), 2U);
    std::set<std::string> indexes;
    for (const auto& info : multikey[0]) {
        indexes.insert(info.indexName);
        ASSERT_EQ(info.collectionUUID, uuid);
        ASSERT_EQ(info.earliestTimestamp, op.getTimestamp());
        if (info.indexName == "idx") {
            ASSERT_EQ(info.multikeyPaths, MultikeyPaths({{0U}}));
        } else {
            ASSERT_EQ(info.indexName, "wildcard");
            ASSERT_EQ(
                set_multikey_metadata_oplog_helpers::extractFieldPathsFromMetadataKeys(
                    info.multikeyMetadataKeys, WildcardAccessMethod::makeOrdering(wildcardKey)),
                (std::vector<std::string>{"a"}));
        }
    }
    ASSERT_EQ(indexes, (std::set<std::string>{"idx", "wildcard"}));
    assertIndexMultikey(_opCtx.get(), kNss, "idx", false, MultikeyPaths({{}}));
    assertIndexMultikey(_opCtx.get(), kNss, "wildcard", false, {});
}

TEST_F(PipelinedWorkItemTest, BatchStaysIncompleteUntilTheWholeSliceIsApplied) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto owned = makeItem({insertOp(kNss, BSON("_id" << 0)), deleteOp(kNss, BSON("_id" << 0))});
    PipelinedApplierBatchTracker tracker;
    const OpTimeAndWallTime lastOpTime{owned.item.ops.back()->getOpTime(),
                                       owned.item.ops.back()->getWallClockTime()};
    auto multikeyMetadata = std::make_shared<std::vector<WorkerMultikeyPathInfo>>(1);
    owned.item.multikeyPathInfo = &(*multikeyMetadata)[0];
    auto counter =
        tracker.addBatch({.lastOpTime = lastOpTime, .multikeyMetadata = multikeyMetadata}, 1);
    owned.item.batchRemainingWorkers = counter;
    Notification<void> reached;
    Notification<void> release;
    _opObserver->onDeleteFn = [&](OperationContext*,
                                  const CollectionPtr&,
                                  StmtId,
                                  const BSONObj&,
                                  const OplogDeleteEntryArgs&) {
        if (!reached) {
            reached.set();
        }
        release.get();
    };
    PipelinedApplierWorkerPool pool(1, [&](size_t workerIdx, const WorkItem& work) {
        consumeWorkItem(workerIdx, secondaryOptions(), work, tracker);
    });
    ON_BLOCK_EXIT([&] {
        if (!release) {
            release.set();
        }
        pool.shutdownAndJoin();
    });
    pool.enqueue(0, std::move(owned.item));

    // If reached is set, the applier has processed the delete operation, but is waiting on release
    // to be set.
    ASSERT_TRUE(reached.waitFor(_opCtx.get(), Seconds(60)));
    ASSERT_EQ(counter->load(), 1);
    ASSERT_FALSE(tracker.popCompletedBatch(Milliseconds(0)));
    release.set();
    // The pool will wait on the worker completing its work item.
    pool.shutdownAndJoin();

    auto completed = tracker.popCompletedBatch(Milliseconds(0));
    ASSERT_TRUE(completed);
    ASSERT_EQ(completed->lastOpTime, lastOpTime);
    tracker.onBatchPublished();
    ASSERT_EQ(counter->load(), 0);
    ASSERT_EQ(countDocs(kNss), 0);
}

TEST_F(PipelinedWorkItemTest, RecordsMultikeyAfterTheWholeSliceIsApplied) {
    auto uuid = createIndexedCollection();
    auto insert = insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)));
    auto owned = makeItem({insert, deleteOp(kNss, BSON("_id" << 0))});
    PipelinedApplierBatchTracker tracker;
    const OpTimeAndWallTime lastOpTime{owned.item.ops.back()->getOpTime(),
                                       owned.item.ops.back()->getWallClockTime()};
    auto multikeyMetadata = std::make_shared<std::vector<WorkerMultikeyPathInfo>>(1);
    owned.item.multikeyPathInfo = &(*multikeyMetadata)[0];
    auto counter =
        tracker.addBatch({.lastOpTime = lastOpTime, .multikeyMetadata = multikeyMetadata}, 1);
    owned.item.batchRemainingWorkers = counter;
    Notification<void> reached;
    Notification<void> release;
    _opObserver->onDeleteFn = [&](OperationContext*,
                                  const CollectionPtr&,
                                  StmtId,
                                  const BSONObj&,
                                  const OplogDeleteEntryArgs&) {
        if (!reached) {
            reached.set();
        }
        release.get();
    };
    PipelinedApplierWorkerPool pool(1, [&](size_t workerIdx, const WorkItem& work) {
        consumeWorkItem(workerIdx, secondaryOptions(), work, tracker);
    });
    ON_BLOCK_EXIT([&] {
        if (!release) {
            release.set();
        }
        pool.shutdownAndJoin();
    });
    pool.enqueue(0, std::move(owned.item));

    // If reached is set, the applier has processed the delete operation, but is waiting on release
    // to be set.
    ASSERT_TRUE(reached.waitFor(_opCtx.get(), Seconds(60)));
    ASSERT_EQ(counter->load(), 1);
    ASSERT_FALSE(tracker.popCompletedBatch(Milliseconds(0)));
    release.set();
    // The pool will wait on the worker completing its work item.
    pool.shutdownAndJoin();

    auto completed = tracker.popCompletedBatch(Milliseconds(0));
    ASSERT_TRUE(completed);
    ASSERT_EQ(completed->lastOpTime, lastOpTime);
    ASSERT_TRUE(completed->multikeyMetadata);
    const std::vector<WorkerMultikeyPathInfo> expected{
        {{kNss, uuid, "idx", {}, {{0U}}, insert.getTimestamp()}},
    };
    ASSERT_EQ(*completed->multikeyMetadata, expected);
    tracker.onBatchPublished();
    ASSERT_EQ(counter->load(), 0);
    ASSERT_EQ(countDocs(kNss), 0);
}

using PipelinedWorkItemDeathTest = PipelinedWorkItemTest;

DEATH_TEST_REGEX_F(PipelinedWorkItemDeathTest, ConsumeRejectsEmptyWorkItem, "item.ops.empty") {
    std::vector<OwnedWorkItem> items(1);
    consumeOnWorker(secondaryOptions(), std::move(items));
}

DEATH_TEST_REGEX_F(PipelinedWorkItemDeathTest,
                   ConsumeFassertsOnUnrecoverableError,
                   "13322100.*Pipelined oplog applier worker failed to apply a work item") {
    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto options = secondaryOptions();

    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString&, const std::vector<BSONObj>&) {
            uasserted(ErrorCodes::OperationFailed, "injected unrecoverable failure");
        };

    std::vector<OwnedWorkItem> items;
    items.push_back(makeItem({insertOp(kNss, BSON("_id" << 0))}));
    consumeOnWorker(options, std::move(items));
}

DEATH_TEST_REGEX_F(PipelinedWorkItemDeathTest,
                   ConsumeFassertsOnShutdownInterruption,
                   "13322100.*injected global shutdown") {
    createCollectionWithUuid(_opCtx.get(), kNss);
    _opObserver->onInsertsFn =
        [](OperationContext*, const NamespaceString&, const std::vector<BSONObj>&) {
            uasserted(ErrorCodes::InterruptedAtShutdown, "injected global shutdown");
        };
    std::vector<OwnedWorkItem> items;
    items.push_back(makeItem({insertOp(kNss, BSON("_id" << 0))}));
    consumeOnWorker(secondaryOptions(), std::move(items));
}

// Tests the dispatch decision made for a batch re: pipelined or serialized.
class PipelinedBatchSerializationTest : public OplogApplierImplTest {
protected:
    const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.poa_serial");
    const NamespaceString kOtherNss =
        NamespaceString::createNamespaceString_forTest("test.poa_serial_other");
    const UUID kUuid = UUID::gen();

    OplogEntry insertOp(const NamespaceString& nss, const BSONObj& doc) {
        return makeInsertDocumentOplogEntry(nextOpTime(), nss, doc);
    }

    OplogEntry noopOp(const NamespaceString& nss, const BSONObj& object) {
        return makeOplogEntry(nextOpTime(), OpTypeEnum::kNoop, nss, boost::none /* uuid */, object);
    }

    OplogEntry commandOp(const NamespaceString& nss,
                         const BSONObj& command,
                         boost::optional<UUID> uuid = boost::none) {
        return makeCommandOplogEntry(nextOpTime(), nss, command, boost::none, std::move(uuid));
    }

    // A non-transactional applyOps entry.
    OplogEntry standaloneApplyOpsOp(std::vector<ReplOperation> ops) {
        return makeApplyOpsOplogEntry(nextOpTime(),
                                      std::move(ops),
                                      OperationSessionInfo(),
                                      Date_t::now(),
                                      {} /* stmtIds */,
                                      boost::none /* prevWriteOpTimeInTransaction */);
    }

    // A transaction applyOps entry. A null 'prevOpTime' marks the transaction's first entry.
    OplogEntry transactionApplyOpsOp(std::vector<ReplOperation> ops,
                                     const OperationSessionInfo& sessionInfo,
                                     OpTime prevOpTime,
                                     ApplyOpsType applyOpsType) {
        return makeApplyOpsOplogEntry(nextOpTime(),
                                      std::move(ops),
                                      sessionInfo,
                                      Date_t::now(),
                                      {} /* stmtIds */,
                                      prevOpTime,
                                      boost::none /* multiOpType */,
                                      applyOpsType);
    }

    ReplOperation innerInsert(const NamespaceString& nss, const BSONObj& doc) {
        return MutableOplogEntry::makeInsertOperation(nss, kUuid, doc, doc);
    }

    // A command op suitable for nesting in a transaction's applyOps.
    ReplOperation innerCommand(const NamespaceString& nss, const BSONObj& command) {
        ReplOperation op;
        op.setOpType(OpTypeEnum::kCommand);
        op.setNss(nss);
        op.setObject(command);
        return op;
    }

    static OperationSessionInfo makeSessionInfo() {
        OperationSessionInfo sessionInfo;
        sessionInfo.setSessionId(makeLogicalSessionIdForTest());
        sessionInfo.setTxnNumber(1);
        return sessionInfo;
    }

    // Whether a batch of 'ops' must be applied serialized at the given lastApplied timestamp.
    bool serialized(std::vector<OplogEntry> ops, Timestamp lastApplied = Timestamp()) {
        return batchMustBeAppliedSerialized(OplogApplication::Mode::kSecondary, lastApplied, ops);
    }
};

TEST_F(PipelinedBatchSerializationTest, PipelinesCrudContainerAndNoopOps) {
    auto ident = serviceContext->getStorageEngine()->generateNewInternalIdent();
    auto value = BSONBinData("V", 1, BinDataGeneral);
    ASSERT_FALSE(serialized({insertOp(kNss, BSON("_id" << 0))}));
    ASSERT_FALSE(
        serialized({makeContainerInsertOplogEntry(nextOpTime(), ident, 1 /* key */, value)}));
    ASSERT_FALSE(serialized({noopOp(kNss, BSON("msg" << "periodic noop"))}));
    ASSERT_FALSE(
        serialized({insertOp(kNss, BSON("_id" << 0)), insertOp(kOtherNss, BSON("_id" << 1))}));
}

TEST_F(PipelinedBatchSerializationTest, SerializesTheBatchOfANewPrimaryNoop) {
    auto op = noopOp(kNss, BSON(kNewPrimaryMsgField << kNewPrimaryMsg));
    ASSERT_TRUE(op.isNewPrimaryNoop());
    ASSERT_TRUE(serialized({op, insertOp(kNss, BSON("_id" << 0))}));
}

TEST_F(PipelinedBatchSerializationTest, SerializesOpsOnOwnBatchNamespaces) {
    // These namespaces get their own batch in the classic applier, for any non-command op type.
    const auto systemViews = NamespaceString::makeSystemDotViewsNamespace(kNss.dbName());
    ASSERT_TRUE(serialized({insertOp(systemViews, BSON("_id" << "test.v"))}));
    ASSERT_TRUE(serialized({insertOp(NamespaceString::kServerConfigurationNamespace,
                                     BSON("_id" << "featureCompatibility"))}));
}

TEST_F(PipelinedBatchSerializationTest, SerializesCommands) {
    ASSERT_TRUE(serialized({commandOp(kNss, BSON("create" << kNss.coll()), kUuid)}));
    ASSERT_TRUE(serialized({commandOp(kNss, BSON("dropDatabase" << 1))}));
    ASSERT_TRUE(
        serialized({makeCreateIndexOplogEntry(nextOpTime(), kNss, "a_1", BSON("a" << 1), kUuid)}));
}

// A pre-images ranged truncate validates its range against lastApplied and the storage engine's
// all-durable timestamp, which do not cover batches still in flight. When the truncate range
// reaches entries above lastApplied, the batch applies serialized so that every batch writing
// into the range is published first.
TEST_F(PipelinedBatchSerializationTest, SerializesPreImagesTruncateReachingUnappliedEntries) {
    const auto truncate =
        makeTruncateRangeOnPreImagesEntry(10 /* t */, 5 /* maxTruncateTimestamp */);
    // The truncate leading a batch is the shape the batcher produces when it cuts the previous
    // batch at the truncate; that previous batch, containing the pre-images inside the range,
    // may still be in flight.
    ASSERT_TRUE(serialized({truncate, insertOp(kNss, BSON("_id" << 0))}, Timestamp(5, 0)));
    ASSERT_TRUE(serialized({truncate}, Timestamp(5, 0)));
    // lastApplied below the top of the truncate range by any amount forces serialization.
    ASSERT_TRUE(serialized({truncate}, Timestamp(4, 0)));
}

TEST_F(PipelinedBatchSerializationTest, PipelinesPreImagesTruncateWhenRangeIsFullyApplied) {
    // lastApplied is above the truncate range, so every pre-image in the range belongs to a
    // published batch: the truncate may be pipelined with batches applying later entries.
    const auto truncate =
        makeTruncateRangeOnPreImagesEntry(10 /* t */, 5 /* maxTruncateTimestamp */);
    ASSERT_FALSE(serialized({truncate}, Timestamp(6, 0)));
    ASSERT_FALSE(serialized({truncate, insertOp(kNss, BSON("_id" << 0))}, Timestamp(6, 0)));
    // Truncating the oplog is not gated on lastApplied: the range cannot receive more writes,
    // because the applier buffer has already consumed the entries within it.
    ASSERT_FALSE(serialized({makeTruncateRangeOnOplogEntry(10, 5)}, Timestamp(4, 0)));
}

// A single-entry transaction whose applyOps embeds a DDL command applies serialized
// (isSingleOplogEntryTransactionWithCommand), while a CRUD-only single-entry transaction stays
// pipelined: it is the command inside the applyOps, not the transaction itself, that forces
// serialization.
TEST_F(PipelinedBatchSerializationTest, SerializesASingleEntryTransactionContainingACommand) {
    auto sessionInfo = makeSessionInfo();
    auto commitWithCommand =
        transactionApplyOpsOp({innerInsert(kNss, BSON("_id" << 0)),
                               innerCommand(kOtherNss, BSON("create" << kOtherNss.coll()))},
                              sessionInfo,
                              OpTime() /* prevWriteOpTimeInTransaction: first entry */,
                              ApplyOpsType::kTerminal);
    ASSERT_TRUE(serialized({commitWithCommand, insertOp(kNss, BSON("_id" << 1))}));

    auto commitCrudOnly =
        transactionApplyOpsOp({innerInsert(kNss, BSON("_id" << 0))},
                              sessionInfo,
                              OpTime() /* prevWriteOpTimeInTransaction: first entry */,
                              ApplyOpsType::kTerminal);
    ASSERT_FALSE(serialized({commitCrudOnly, insertOp(kNss, BSON("_id" << 1))}));
}

// The partial entries of a multi-entry transaction chain stay pipelined, but the terminal entry,
// which reassembles the chain, applies serialized (isEndOfLargeTransaction).
TEST_F(PipelinedBatchSerializationTest, SerializesTheTerminalEntryOfATransactionChain) {
    auto sessionInfo = makeSessionInfo();
    auto partial1 = transactionApplyOpsOp({innerInsert(kNss, BSON("_id" << 0))},
                                          sessionInfo,
                                          OpTime() /* prevWriteOpTimeInTransaction: first entry */,
                                          ApplyOpsType::kPartial);
    auto partial2 = transactionApplyOpsOp({innerInsert(kNss, BSON("_id" << 1))},
                                          sessionInfo,
                                          partial1.getOpTime(),
                                          ApplyOpsType::kPartial);
    auto terminal = transactionApplyOpsOp({innerInsert(kNss, BSON("_id" << 2))},
                                          sessionInfo,
                                          partial2.getOpTime(),
                                          ApplyOpsType::kTerminal);

    ASSERT_FALSE(serialized({partial1, partial2, insertOp(kNss, BSON("_id" << 3))}));
    ASSERT_TRUE(serialized({terminal, insertOp(kNss, BSON("_id" << 3))}));
}

TEST_F(PipelinedBatchSerializationTest, PipelinesSingleEntryPreparesWithoutCommands) {
    auto sessionInfo = makeSessionInfo();
    auto prepare = transactionApplyOpsOp(
        {innerInsert(kNss, BSON("_id" << 0))}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    ASSERT_TRUE(prepare.shouldPrepare());
    ASSERT_FALSE(serialized({prepare, insertOp(kNss, BSON("_id" << 1))}));
    auto emptyPrepare = transactionApplyOpsOp({}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    ASSERT_FALSE(serialized({emptyPrepare, insertOp(kNss, BSON("_id" << 2))}));
}

TEST_F(PipelinedBatchSerializationTest, SerializesPreparesWithCommands) {
    auto prepare =
        transactionApplyOpsOp({innerCommand(kOtherNss, BSON("create" << kOtherNss.coll()))},
                              makeSessionInfo(),
                              OpTime(),
                              ApplyOpsType::kPrepare);
    ASSERT_TRUE(serialized({prepare, insertOp(kNss, BSON("_id" << 0))}));
}

TEST_F(PipelinedBatchSerializationTest, SerializesMultiEntryPrepares) {
    auto sessionInfo = makeSessionInfo();
    auto partial = transactionApplyOpsOp({innerInsert(kNss, BSON("_id" << 0))},
                                         sessionInfo,
                                         OpTime() /* prevWriteOpTimeInTransaction: first entry */,
                                         ApplyOpsType::kPartial);
    auto prepare = transactionApplyOpsOp({innerInsert(kNss, BSON("_id" << 1))},
                                         sessionInfo,
                                         partial.getOpTime(),
                                         ApplyOpsType::kPrepare);
    ASSERT_TRUE(prepare.shouldPrepare());
    ASSERT_FALSE(serialized({partial, insertOp(kNss, BSON("_id" << 2))}));
    ASSERT_TRUE(serialized({prepare, insertOp(kNss, BSON("_id" << 2))}));
}

TEST_F(PipelinedBatchSerializationTest, SerializesAllPreparedCommitsAndAborts) {
    auto sessionInfo = makeSessionInfo();
    auto prepareOpTime = nextOpTime();
    auto commit = makeCommitTransactionOplogEntry(
        nextOpTime(), sessionInfo, prepareOpTime.getTimestamp(), prepareOpTime);
    auto abort = makeAbortTransactionOplogEntry(nextOpTime(), sessionInfo, prepareOpTime);
    ASSERT_TRUE(serialized({commit}));
    ASSERT_TRUE(serialized({abort}));
    auto* manager = ReplicationCoordinator::get(serviceContext)->getSplitPrepareSessionManager();
    manager->splitSession(*sessionInfo.getSessionId(), *sessionInfo.getTxnNumber(), {0, 1});
    ON_BLOCK_EXIT([&] { manager->releaseAllSplitSessions(); });
    ASSERT_TRUE(serialized({commit}));
    ASSERT_TRUE(serialized({abort}));

    auto otherSession = makeSessionInfo();
    auto otherCommit = makeCommitTransactionOplogEntry(
        nextOpTime(), otherSession, prepareOpTime.getTimestamp(), prepareOpTime);
    auto otherAbort = makeAbortTransactionOplogEntry(nextOpTime(), otherSession, prepareOpTime);
    ASSERT_TRUE(serialized({commit, otherCommit}));
    ASSERT_TRUE(serialized({abort, otherAbort}));
    manager->splitSession(*otherSession.getSessionId(), *otherSession.getTxnNumber(), {2, 3});
    ASSERT_TRUE(serialized({commit, otherCommit}));
    ASSERT_TRUE(serialized({abort, otherAbort}));
}

// Runs the applier over a mock oplog buffer: the batcher pulls from the buffer, _run dispatches
// each batch, and the workers apply it to real collections. Each write is attributed to the worker
// thread that made it via the thread name the pool assigns,
// "PipelinedApplierWorker-<workerIdx>-<n>". A test may also gate on the write of a given document
// to hold that worker mid-batch or to learn when the document was written.
class PipelinedOplogApplierRunTest : public OplogApplierImplTest {
protected:
    static constexpr size_t kNumWorkers = 4;

    // Checks that lastApplied matches the batch's final op time and wall time.
    void assertPublished(const OplogEntry& batchEnd) {
        auto* replCoord = ReplicationCoordinator::get(serviceContext);
        const OpTimeAndWallTime expected{batchEnd.getOpTime(), batchEnd.getWallClockTime()};
        ASSERT_EQ(replCoord->getMyLastAppliedOpTimeAndWallTime(), expected);
    }

    enum class WriteKind { kInsert, kDelete, kUpdate };

    // Tracks metadata about writes in tests, used to make correctness assertions.
    struct ObservedWrite {
        size_t workerIdx;
        WriteKind kind;
        NamespaceString nss;
        BSONObj doc;
        // Non-zero for inserts only: a unique ID shared by every document inserted in the same
        // onInserts call, so a test can determine whether or not an insert was batched.
        uint64_t insertCallId = 0;
    };

    // Set when the watched document is written by a worker; if 'hold' is set, that worker then
    // blocks until 'release' is set. Used to pause workers mid-batch to make correctness assertions
    // about concurrency.
    struct Gate {
        bool hold = false;
        Notification<void> reached;
        Notification<void> release;
    };

    void setUp() override {
        OplogApplierImplTest::setUp();
        PipelinedApplyOtelMetrics::initialize();
        // Keep the writer thread count equal to kNumWorkers so per-batch resizing is a no-op.
        setServerParameter("replWriterThreadCount", static_cast<int>(kNumWorkers));
        // Synthetic optimes bypass the oplog writer, so allDurable can move backwards during apply.
        // Disable the mock's automatic committed-snapshot updates while still recording
        // lastApplied.
        static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(serviceContext))
            ->setUpdateCommittedSnapshot(false);
        ThreadPool::Options options;
        options.poolName = "PipelinedOplogApplierRunTest";
        options.maxThreads = 1;
        options.onCreateThread = [](const std::string& threadName) {
            Client::initThread(threadName, getGlobalServiceContext()->getService());
        };
        _executor = executor::ThreadPoolTaskExecutor::create(
            std::make_unique<ThreadPool>(options),
            std::make_unique<executor::NetworkInterfaceMock>());
        _executor->startup();
        _buffer.startup(_opCtx.get());

        _opObserver->onInsertsFn = [&](OperationContext*,
                                       const NamespaceString& nss,
                                       const std::vector<BSONObj>& docs) {
            // Writes the tests themselves make into the oplog (see writeToOplog) happen on this
            // thread, not a worker, so skip them like the classic applier's test observer does.
            if (nss.isOplog()) {
                return;
            }
            auto workerIdx = currentWorkerIdx();
            auto callId = _nextInsertCallId++;
            {
                std::lock_guard lk(_mutex);
                for (const auto& doc : docs) {
                    _writes.push_back({workerIdx, WriteKind::kInsert, nss, doc.getOwned(), callId});
                }
            }
            // The derived config.transactions session updates are gated by namespace rather than
            // by _id (session records are keyed by the session id, not a number), so tests can
            // hold the worker that owns a session's record mid-write.
            if (nss == NamespaceString::kSessionTransactionsTableNamespace) {
                if (!_txnTableGate.reached) {
                    _txnTableGate.reached.set();
                }
                if (_txnTableGate.hold) {
                    _txnTableGate.release.get();
                }
            }
            for (const auto& doc : docs) {
                passGate(doc);
            }
        };
        _opObserver->onDeleteFn = [&](OperationContext*,
                                      const CollectionPtr& coll,
                                      StmtId,
                                      const BSONObj& doc,
                                      const OplogDeleteEntryArgs&) {
            {
                std::lock_guard lk(_mutex);
                _writes.push_back(
                    {currentWorkerIdx(), WriteKind::kDelete, coll->ns(), doc.getOwned()});
            }
            passGate(doc);
        };
        // Derived config.transactions session updates are upserts: the first write to a session's
        // record goes through the insert path, later ones through this update path, so both
        // hooks gate and record them.
        _opObserver->onUpdateFn = [&](OperationContext*, const OplogUpdateEntryArgs& args) {
            const auto& nss = args.coll->ns();
            auto workerIdx = currentWorkerIdx();
            {
                std::lock_guard lk(_mutex);
                _writes.push_back(
                    {workerIdx, WriteKind::kUpdate, nss, args.updateArgs->updatedDoc.getOwned()});
            }
            if (nss == NamespaceString::kSessionTransactionsTableNamespace) {
                if (!_txnTableGate.reached) {
                    _txnTableGate.reached.set();
                }
                if (_txnTableGate.hold) {
                    _txnTableGate.release.get();
                }
            }
        };

        // Skip the batcher's 1-second wait on empty buffer to speed up this test.
        globalFailPointRegistry().find("skipOplogBatcherWaitForData")->setMode(FailPoint::alwaysOn);
    }

    void tearDown() override {
        releaseGatesAndShutdownApplier();
        _applier.reset();
        _buffer.shutdown(_opCtx.get());
        _executor->shutdown();
        _executor->join();
        // Dispose of stashed transaction resources while storage and the intent registry are alive.
        SessionCatalog::get(serviceContext)->reset_forTest();
        globalFailPointRegistry().disableAllFailpoints();
        OplogApplierImplTest::tearDown();
    }

    static size_t currentWorkerIdx() {
        constexpr std::string_view kPrefix = "PipelinedApplierWorker-";
        auto name = getThreadName();
        invariant(name.starts_with(kPrefix), name);
        auto rest = name.substr(kPrefix.size());
        return static_cast<size_t>(std::stoul(std::string(rest.substr(0, rest.find('-')))));
    }

    // Registers a gate on the document with the given integer _id. Must be called before the
    // applier is started.
    Gate& watchWriteOf(int id, bool hold) {
        auto [it, inserted] = _gates.try_emplace(id);
        invariant(inserted);
        it->second.hold = hold;
        return it->second;
    }

    // Called on the worker thread for every write; marks and, if held, blocks on the doc's gate.
    void passGate(const BSONObj& doc) {
        auto idElem = doc["_id"];
        if (!idElem.isNumber()) {
            return;
        }
        auto it = _gates.find(idElem.numberInt());
        if (it == _gates.end()) {
            return;
        }
        auto& gate = it->second;
        if (!gate.reached) {
            gate.reached.set();
        }
        if (gate.hold) {
            gate.release.get();
        }
    }

    void waitForGate(Gate& gate) {
        ASSERT_TRUE(gate.reached.waitFor(_opCtx.get(), Seconds(60)));
    }

    void waitForPublication(const OplogEntry& op) {
        auto* replCoord = ReplicationCoordinator::get(serviceContext);
        const auto deadline = Date_t::now() + Seconds(60);
        while (replCoord->getMyLastAppliedOpTime() < op.getOpTime()) {
            ASSERT_LT(Date_t::now(), deadline);
            sleepmillis(1);
        }
    }

    // Waits for a failpoint entry with a bounded timeout.
    void waitForCapacityFailPoint(const FailPointEnableBlock& failPoint) {
        const auto deadline = Date_t::now() + Seconds(10);
        while (failPoint.wait(0) < 1) {
            ASSERT_LT(Date_t::now(), deadline);
            sleepFor(Milliseconds(1));
        }
    }

    void startApplier(StorageInterface* storageInterface = nullptr) {
        _applier = std::make_unique<PipelinedOplogApplier>(
            _executor.get(),
            &_buffer,
            &noopOplogApplierObserver,
            ReplicationCoordinator::get(serviceContext),
            storageInterface ? storageInterface : getStorageInterface(),
            OplogApplier::Options(OplogApplication::Mode::kSecondary),
            kNumWorkers);
        _finished.emplace(_applier->startup());
    }

    // Requests shutdown.
    void shutdownApplier() {
        _applier->shutdown();
    }

    // Also used at scope exit to join workers before test-local observer captures are destroyed.
    void releaseGatesAndShutdownApplier() {
        for (auto& [id, gate] : _gates) {
            if (!gate.release) {
                gate.release.set();
            }
        }
        if (!_txnTableGate.release) {
            _txnTableGate.release.set();
        }
        if (_finished) {
            shutdownApplier();
            _finished->get();
            _finished.reset();
        }
    }

    // Shuts the applier down and waits for it to exit, which happens once it has dispatched
    // everything in the buffer and the workers have applied it.
    void finishApplier() {
        shutdownApplier();
        _finished->get();
        _finished.reset();
        ASSERT_TRUE(_buffer.isEmpty());
    }

    void pushToBuffer(const std::vector<OplogEntry>& ops) {
        std::vector<BSONObj> docs;
        for (const auto& op : ops) {
            docs.push_back(op.getEntry().toBSON());
        }
        _buffer.push(_opCtx.get(), docs.begin(), docs.end());
    }

    // Runs a fresh applier over 'ops' until the workers have applied all of them.
    void applyThroughBuffer(const std::vector<OplogEntry>& ops,
                            StorageInterface* storageInterface = nullptr) {
        pushToBuffer(ops);
        startApplier(storageInterface);
        finishApplier();
    }

    // The worker that should receive 'op'.
    size_t expectedWorker(OplogEntry op, size_t numWorkers = kNumWorkers) {
        CachedCollectionProperties collPropertiesCache;
        std::vector<std::vector<ApplierOperation>> writerVectors(numWorkers);
        return OplogApplierUtils::addToWriterVector(
            _opCtx.get(), &op, &writerVectors, &collPropertiesCache);
    }

    // Given ops are hash-routed, a test cannot simply
    // pick _ids and know which worker are assigned. This searches upward from 'startFrom' for the
    // first _id whose document in kNss routes to 'workerIdx', giving tests a deterministic way to
    // build ops for a chosen worker: to spread a batch across every worker, to hold one worker
    // while another stays free, or to keep a payload on held workers.
    int idRoutedTo(size_t workerIdx, int startFrom = 0) {
        for (int id = startFrom;; ++id) {
            if (expectedWorker(makeInsertDocumentOplogEntry(
                    OpTime(Timestamp(1, 1), 1), kNss, BSON("_id" << id))) == workerIdx) {
                return id;
            }
        }
    }

    // The observed writes to 'nss', in observation order.
    std::vector<ObservedWrite> writesTo(const NamespaceString& nss) {
        std::lock_guard lk(_mutex);
        std::vector<ObservedWrite> writes;
        for (const auto& write : _writes) {
            if (write.nss == nss) {
                writes.push_back(write);
            }
        }
        return writes;
    }

    // Reconstructs the grouped insert calls to 'nss' from the flat _writes list. Every document
    // inserted in one onInserts call shares an insertCallId; this buckets those together, returning
    // one (workerIdx, docs) pair per call. A test uses the number of calls to verify that each
    // participating worker received exactly one work item per batch.
    std::vector<std::pair<size_t, std::vector<BSONObj>>> insertCallsTo(const NamespaceString& nss) {
        std::lock_guard lk(_mutex);
        std::map<uint64_t, std::pair<size_t, std::vector<BSONObj>>> byCallId;
        for (const auto& write : _writes) {
            if (write.kind != WriteKind::kInsert || write.nss != nss) {
                continue;
            }
            auto& [workerIdx, docs] = byCallId[write.insertCallId];
            workerIdx = write.workerIdx;
            docs.push_back(write.doc);
        }
        std::vector<std::pair<size_t, std::vector<BSONObj>>> calls;
        for (auto& [_, call] : byCallId) {
            calls.push_back(std::move(call));
        }
        return calls;
    }

    OplogEntry insertOp(const NamespaceString& nss, const BSONObj& doc) {
        return makeInsertDocumentOplogEntry(nextOpTime(), nss, doc);
    }

    static BSONObj setUpdate(const BSONObj& setDoc) {
        return update_oplog_entry::makeDeltaOplogEntry(
            BSON(doc_diff::kUpdateSectionFieldName << setDoc));
    }

    OplogEntry updateOp(const NamespaceString& nss, const BSONObj& query, const BSONObj& setDoc) {
        return makeUpdateDocumentOplogEntry(nextOpTime(), nss, query, setUpdate(setDoc));
    }

    OplogEntry deleteOp(const NamespaceString& nss, const BSONObj& query) {
        return makeDeleteDocumentOplogEntry(nextOpTime(), nss, query);
    }

    // A non-transactional applyOps entry holding 'innerOps'.
    OplogEntry applyOpsOp(std::vector<ReplOperation> innerOps) {
        return makeApplyOpsOplogEntry(nextOpTime(),
                                      std::move(innerOps),
                                      OperationSessionInfo(),
                                      Date_t::now(),
                                      /*stmtIds=*/{},
                                      /*prevWriteOpTimeInTransaction=*/boost::none);
    }

    // A non-transactional applyOps entry holding inserts of 'docs' into 'nss'.
    OplogEntry applyOpsInsertingOp(const NamespaceString& nss,
                                   const UUID& uuid,
                                   const std::vector<BSONObj>& docs) {
        std::vector<ReplOperation> innerOps;
        for (const auto& doc : docs) {
            innerOps.push_back(MutableOplogEntry::makeInsertOperation(nss, uuid, doc, doc));
        }
        return applyOpsOp(std::move(innerOps));
    }

    // Creates a container keyed by bytes and returns its ident.
    std::string createBytesContainer() {
        auto* storageEngine = serviceContext->getStorageEngine();
        auto ident = storageEngine->generateNewInternalIdent();
        auto ru = storageEngine->newRecoveryUnit();
        StorageWriteTransaction swt(*ru);
        _container =
            storageEngine->getEngine()->makeInternalRecordStore(*ru, ident, KeyFormat::String);
        swt.commit();
        return ident;
    }

    OplogEntry containerOp(std::string_view ident, OpTypeEnum opType, const BSONObj& o) {
        return OplogEntry(DurableOplogEntry(DurableOplogEntryParams{
            .opTime = nextOpTime(),
            .opType = opType,
            .nss = NamespaceString::kContainerNamespace,
            .container = ident,
            .oField = o,
            .wallClockTime = Date_t::now(),
        }));
    }

    // A container op suitable for nesting in an applyOps entry.
    static ReplOperation containerReplOp(std::string_view ident,
                                         OpTypeEnum opType,
                                         const BSONObj& o) {
        ReplOperation op;
        op.setOpType(opType);
        op.setNss(NamespaceString::kContainerNamespace);
        op.setContainer(ident);
        op.setObject(o);
        return op;
    }

    static BSONBinData bytesKey(std::string_view key) {
        return BSONBinData(key.data(), key.size(), BinDataGeneral);
    }

    BSONObj packedInsertOf(const std::vector<std::string_view>& keys, BSONBinData value) {
        BSONArrayBuilder keyArray;
        for (auto key : keys) {
            keyArray.append(bytesKey(key));
        }
        return BSON("k" << keyArray.arr() << "v" << value);
    }

    // The container-op counterpart of idRoutedTo: the first keystring with n at or above
    // 'startFrom' whose single-key insert into 'ident' routes to 'workerIdx'.
    std::string containerKeyRoutedTo(std::string_view ident, size_t workerIdx, int startFrom = 0) {
        auto value = BSONBinData("V", 1, BinDataGeneral);
        for (int n = startFrom;; ++n) {
            auto key = "K" + std::to_string(n);
            if (expectedWorker(containerOp(ident,
                                           OpTypeEnum::kContainerInsert,
                                           BSON("k" << bytesKey(key) << "v" << value))) ==
                workerIdx) {
                return key;
            }
        }
    }

    bool containerHasKey(std::string_view ident, std::string_view key) {
        auto* kvEngine = serviceContext->getStorageEngine()->getEngine();
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        return kvEngine->getDirectCursor(ru, ident)
            ->get(std::span<const char>(key.data(), key.size()))
            .isOK();
    }

    long long numRecords(const NamespaceString& nss) {
        auto coll = acquireCollection(
            _opCtx.get(),
            CollectionAcquisitionRequest(nss,
                                         PlacementConcern(boost::none, ShardVersion::UNTRACKED()),
                                         ReadConcernArgs::get(_opCtx.get()),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        return coll.getCollectionPtr()->numRecords(_opCtx.get());
    }

    std::vector<BSONObj> readAllDocs(const NamespaceString& nss) {
        std::vector<BSONObj> docs;
        CollectionReader reader(_opCtx.get(), nss);
        while (true) {
            auto swDoc = reader.next();
            if (swDoc.getStatus() == ErrorCodes::CollectionIsEmpty) {
                return docs;
            }
            docs.push_back(unittest::assertGet(swDoc).getOwned());
        }
    }

    // Scans 'nss' with the applier threads' prepare-conflict behavior: a plain standby read blocks
    // behind an open prepared transaction's writes, so reading while a transaction is open — for
    // example to check that its writes are invisible to committed readers — would hang.
    std::vector<BSONObj> readAllDocsWhileTransactionOpen(const NamespaceString& nss) {
        invariant(!shard_role_details::getRecoveryUnit(_opCtx.get())->isActive());
        shard_role_details::getRecoveryUnit(_opCtx.get())
            ->setPrepareConflictBehavior(PrepareConflictBehavior::ignoreAndAllowWrites);
        return readAllDocs(nss);
    }

    void waitForVisibleDocumentWhileTransactionOpen(int id) {
        const auto deadline = Date_t::now() + Seconds(60);
        while (true) {
            shard_role_details::getRecoveryUnit(_opCtx.get())->abandonSnapshot();
            auto docs = readAllDocsWhileTransactionOpen(kNss);
            if (std::any_of(docs.begin(), docs.end(), [&](const BSONObj& doc) {
                    return doc["_id"].Int() == id;
                })) {
                return;
            }
            ASSERT_LT(Date_t::now(), deadline);
            sleepmillis(1);
        }
    }

    // Checks that a scan of 'nss' returns exactly 'expected' (compared by _id) and that the
    // collection's record count agrees with what the scan returned.
    void assertCollectionContainsExactly(const NamespaceString& nss,
                                         std::vector<BSONObj> expected) {
        auto actual = readAllDocs(nss);
        auto byId = [](const BSONObj& a, const BSONObj& b) {
            return a["_id"].woCompare(b["_id"]) < 0;
        };
        std::sort(actual.begin(), actual.end(), byId);
        std::sort(expected.begin(), expected.end(), byId);
        ASSERT_EQ(actual.size(), expected.size());
        for (size_t i = 0; i < actual.size(); ++i) {
            ASSERT_BSONOBJ_EQ(actual[i], expected[i]);
        }
        ASSERT_EQ(numRecords(nss), static_cast<long long>(actual.size()));
    }

    ////////////////////////////////////////////////////////////////////////////
    // Transaction and retryable-write helpers.
    ////////////////////////////////////////////////////////////////////////////

    // Creates the collections transaction and retryable-write tests write to: the data
    // collection, whose UUID the inner ops must carry, and the config.transactions session
    // table the derived session updates target.
    UUID createTxnCollections() {
        auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
        return uuid;
    }

    static OperationSessionInfo makeSessionInfo(TxnNumber txnNumber) {
        OperationSessionInfo sessionInfo;
        sessionInfo.setSessionId(makeLogicalSessionIdForTest());
        sessionInfo.setTxnNumber(txnNumber);
        return sessionInfo;
    }

    static ReplOperation innerInsertOp(const NamespaceString& nss, const UUID& uuid, int id) {
        return MutableOplogEntry::makeInsertOperation(
            nss, uuid, BSON("_id" << id), BSON("_id" << id));
    }

    // An applyOps entry of an unprepared multi-entry transaction: a partial entry, or the
    // terminal commit entry of the chain.
    OplogEntry txnApplyOpsOp(std::vector<ReplOperation> innerOps,
                             const OperationSessionInfo& sessionInfo,
                             OpTime prevOpTime,
                             ApplyOpsType applyOpsType) {
        return makeApplyOpsOplogEntry(nextOpTime(),
                                      std::move(innerOps),
                                      sessionInfo,
                                      Date_t::now(),
                                      {} /* stmtIds */,
                                      prevOpTime,
                                      boost::none /* multiOpType */,
                                      applyOpsType);
    }

    // An unprepared transaction complete in a single applyOps entry, committing 'innerOps'.
    OplogEntry singleEntryTxnCommitOp(std::vector<ReplOperation> innerOps,
                                      const OperationSessionInfo& sessionInfo) {
        return txnApplyOpsOp(std::move(innerOps),
                             sessionInfo,
                             OpTime() /* prevWriteOpTimeInTransaction */,
                             ApplyOpsType::kTerminal);
    }

    // A commitTransaction oplog entry resolving the prepared transaction whose prepare entry is at
    // 'prepareOpTime', carrying the command namespace and fields of a real commit entry.
    OplogEntry commitPreparedTxnOp(const OperationSessionInfo& sessionInfo,
                                   const OpTime& prepareOpTime) {
        auto commitOpTime = nextOpTime();
        return {DurableOplogEntry{DurableOplogEntryParams{
            .opTime = commitOpTime,
            .opType = OpTypeEnum::kCommand,
            .nss = kNss.getCommandNS(),
            .oField =
                BSON("commitTransaction" << 1 << "commitTimestamp" << commitOpTime.getTimestamp()),
            .sessionInfo = sessionInfo,
            .wallClockTime = Date_t::min(),
            .prevWriteOpTimeInTransaction = prepareOpTime}}};
    }

    // An abortTransaction oplog entry resolving the prepared transaction whose prepare entry is at
    // 'prepareOpTime'.
    OplogEntry abortPreparedTxnOp(const OperationSessionInfo& sessionInfo,
                                  const OpTime& prepareOpTime) {
        return {DurableOplogEntry{
            DurableOplogEntryParams{.opTime = nextOpTime(),
                                    .opType = OpTypeEnum::kCommand,
                                    .nss = kNss.getCommandNS(),
                                    .oField = BSON("abortTransaction" << 1),
                                    .sessionInfo = sessionInfo,
                                    .wallClockTime = Date_t::min(),
                                    .prevWriteOpTimeInTransaction = prepareOpTime}}};
    }

    // A single-statement retryable write, logged as an atomically-applied applyOps entry.
    OplogEntry retryableWriteOp(std::vector<ReplOperation> innerOps,
                                const OperationSessionInfo& sessionInfo) {
        return makeApplyOpsOplogEntry(nextOpTime(),
                                      std::move(innerOps),
                                      sessionInfo,
                                      Date_t::now(),
                                      {0} /* stmtIds */,
                                      OpTime() /* prevWriteOpTimeInTransaction */,
                                      MultiOplogEntryType::kApplyOpsAppliedAtomically,
                                      ApplyOpsType::kTerminal);
    }

    // A retryable-write applyOps entry of the batched-writes format whose entries apply
    // separately: the inner ops carry their own stmtIds and the entry carries no top-level
    // stmtIds. 'prevOpTime' chains the entry to the previous one, but the applier does not walk
    // that chain: each entry is extracted and applied standalone.
    OplogEntry separatelyAppliedRetryableOp(std::vector<ReplOperation> innerOps,
                                            const OperationSessionInfo& sessionInfo,
                                            OpTime prevOpTime) {
        return makeApplyOpsOplogEntry(nextOpTime(),
                                      std::move(innerOps),
                                      sessionInfo,
                                      Date_t::now(),
                                      {} /* stmtIds live on the inner ops */,
                                      prevOpTime,
                                      MultiOplogEntryType::kApplyOpsAppliedSeparately,
                                      ApplyOpsType::kTerminal);
    }

    static ReplOperation innerInsertOpWithStmtId(const NamespaceString& nss,
                                                 const UUID& uuid,
                                                 int id,
                                                 StmtId stmtId) {
        auto op = innerInsertOp(nss, uuid, id);
        op.setStatementIds({stmtId});
        return op;
    }

    // A 'create' collection command suitable for nesting in a transaction's applyOps.
    static ReplOperation innerCreateOp(const NamespaceString& nss, const UUID& uuid) {
        ReplOperation op;
        op.setOpType(OpTypeEnum::kCommand);
        op.setNss(nss);
        op.setUuid(uuid);
        op.setObject(MutableOplogEntry::makeCreateCollObject(
            nss, CollectionOptions{.uuid = uuid}, BSONObj() /* idIndex */));
        return op;
    }

    // Writes 'op' into the local oplog, simulating the write the fetch path makes of a fetched
    // entry: the pipelined applier itself does not persist fetched entries, but a transaction
    // terminal entry's chain walk re-reads the earlier partial entries from here.
    void writeToOplog(const OplogEntry& op) {
        ASSERT_OK(getStorageInterface()->insertDocument(
            _opCtx.get(),
            NamespaceString::kRsOplogNamespace,
            {op.getEntry().toBSON(), op.getOpTime().getTimestamp()},
            op.getOpTime().getTerm()));
    }

    // Checks the config.transactions record of 'sessionInfo' once its session was last advanced
    // by 'lastWrite'.
    void assertTxnTable(const OperationSessionInfo& sessionInfo,
                        const OplogEntry& lastWrite,
                        boost::optional<DurableTxnStateEnum> state = boost::none,
                        boost::optional<OpTime> startOpTime = boost::none) {
        checkTxnTable(_opCtx.get(),
                      *sessionInfo.getSessionId(),
                      *sessionInfo.getTxnNumber(),
                      lastWrite.getOpTime(),
                      lastWrite.getWallClockTime(),
                      startOpTime,
                      state);
    }

    // Holds the worker applying a derived config.transactions session update inside its write,
    // so tests can assert on pipeline state while the update is applied but not committed.
    void holdTxnTableWrites() {
        _txnTableGate.hold = true;
    }

    void releaseTxnTableWrites() {
        _txnTableGate.release.set();
    }

    // The worker that owns the config.transactions record of 'lsid': derived session updates
    // route by hash of (config.transactions, session id), like any other write.
    size_t txnTableWorkerFor(const LogicalSessionId& lsid) {
        return expectedWorker(
            makeInsertOplogEntry(nextOpTime(),
                                 NamespaceString::kSessionTransactionsTableNamespace,
                                 UUID::gen(),
                                 BSON("_id" << lsid.toBSON())));
    }

    // The first _id at or above 'startFrom' of a kNss document that does not route to
    // 'workerIdx', so a test can put a data write on a worker other than the one owning a
    // session's record. The session id is random per run, so which worker owns a session's
    // record is not knowable in advance: tests that hold a session update mid-write must pick
    // their data _ids this way or risk a data write queuing behind the held update.
    int idNotRoutedTo(size_t workerIdx, int startFrom = 0) {
        for (int id = startFrom;; ++id) {
            if (expectedWorker(makeInsertDocumentOplogEntry(
                    OpTime(Timestamp(1, 1), 1), kNss, BSON("_id" << id))) != workerIdx) {
                return id;
            }
        }
    }

    void assertSerializedSplitResolution(bool abort);

    // Resolves two original splits across a resize and checks ordering, release, and session reuse.
    void resolvePreparedTransactionAcrossResize(size_t prepareCount,
                                                size_t newCount,
                                                bool commit,
                                                bool resizeAtResolution) {
        const auto uuid = createTxnCollections();
        createCollectionWithUuid(_opCtx.get(), kOtherNss);
        setServerParameter("replBatchLimitOperations", 1);
        setServerParameter("replWriterThreadCount", static_cast<int>(prepareCount));
        auto session = makeSessionInfo(1);
        auto* manager =
            ReplicationCoordinator::get(serviceContext)->getSplitPrepareSessionManager();
        auto* pool = InternalSessionPool::get(serviceContext);
        const auto systemUid = makeSystemLogicalSessionId().getUid();
        const auto originalWorker = prepareCount - 1;
        int changedId = 0;
        for (;; ++changedId) {
            const auto op = makeInsertDocumentOplogEntry(
                OpTime(Timestamp(1, 1), 1), kNss, BSON("_id" << changedId));
            if (expectedWorker(op, prepareCount) == originalWorker &&
                expectedWorker(op, newCount) != originalWorker % newCount) {
                break;
            }
        }
        int otherId = changedId + 1;
        for (;; ++otherId) {
            const auto op = makeInsertDocumentOplogEntry(
                OpTime(Timestamp(1, 1), 1), kNss, BSON("_id" << otherId));
            if (expectedWorker(op, prepareCount) == 0) {
                break;
            }
        }
        const auto reuseId = otherId + 1;
        auto& reuseGate = watchWriteOf(reuseId, false);
        auto prepare = txnApplyOpsOp(
            {innerInsertOp(kNss, uuid, changedId), innerInsertOp(kNss, uuid, otherId)},
            session,
            OpTime(),
            ApplyOpsType::kPrepare);
        pushToBuffer({prepare});
        startApplier();
        ON_BLOCK_EXIT([&] { releaseGatesAndShutdownApplier(); });
        waitForPublication(prepare);
        std::vector<InternalSessionPool::Session> originalSessions;
        {
            const auto splits = manager->getSplitSessions_forTest(*session.getSessionId(), 1);
            ASSERT_TRUE(splits);
            ASSERT_EQ(splits->size(), 2U);
            ASSERT_EQ((*splits)[0].requesterId, 0U);
            ASSERT_EQ((*splits)[1].requesterId, originalWorker);
            for (const auto& split : *splits) {
                originalSessions.push_back(split.session);
            }
        }
        setServerParameter("replWriterThreadCount", static_cast<int>(newCount));
        const auto marker = insertOp(kOtherNss, BSON("_id" << 0));
        if (!resizeAtResolution) {
            pushToBuffer({marker});
            waitForPublication(marker);
        }
        auto resolution = commit ? commitPreparedTxnOp(session, prepare.getOpTime())
                                 : abortPreparedTxnOp(session, prepare.getOpTime());
        auto firstFollowup = commit ? updateOp(kNss, BSON("_id" << changedId), BSON("v" << 1))
                                    : insertOp(kNss, BSON("_id" << changedId << "v" << 1));
        auto lastFollowup = commit ? deleteOp(kNss, BSON("_id" << otherId))
                                   : insertOp(kNss, BSON("_id" << otherId << "v" << 1));
        {
            FailPointEnableBlock heldResolution(
                "hangBeforePipelinedApplierSplitTransactionApply",
                BSON("workerIdx" << static_cast<int>(originalWorker % newCount)));
            FailPointEnableBlock serializedDrain("hangBeforePipelinedApplierSerializedBatchDrain");
            pushToBuffer({resolution, firstFollowup, lastFollowup});
            heldResolution.wait();
            serializedDrain.wait();
            // The resolving batch is dispatched, but no later document writes are dispatched.
            ASSERT_EQ(writesTo(kNss).size(), 2U);
            const auto splits = manager->getSplitSessions_forTest(*session.getSessionId(), 1);
            ASSERT_TRUE(splits);
            ASSERT_EQ(splits->size(), originalSessions.size());
            for (size_t i = 0; i < splits->size(); ++i) {
                ASSERT_EQ((*splits)[i].session.getSessionId(), originalSessions[i].getSessionId());
                ASSERT_EQ((*splits)[i].session.getTxnNumber(), originalSessions[i].getTxnNumber());
            }
            ASSERT_EQ(pool->numSessionsForUser_forTest(systemUid), 0U);
        }
        waitForPublication(lastFollowup);
        ASSERT_FALSE(manager->isSessionSplit(*session.getSessionId(), 1));
        ASSERT_EQ(pool->numSessionsForUser_forTest(systemUid), 2U);
        std::vector<InternalSessionPool::Session> releasedSessions;
        for (size_t i = 0; i < originalSessions.size(); ++i) {
            auto released = pool->acquireSystemSession();
            const auto original =
                std::find_if(originalSessions.begin(), originalSessions.end(), [&](const auto& s) {
                    return s.getSessionId() == released.getSessionId();
                });
            ASSERT_NE(original, originalSessions.end());
            ASSERT_EQ(released.getTxnNumber(), original->getTxnNumber() + 1);
            releasedSessions.push_back(std::move(released));
        }
        ASSERT_NE(releasedSessions[0].getSessionId(), releasedSessions[1].getSessionId());
        for (auto& released : releasedSessions) {
            pool->release(std::move(released));
        }
        assertTxnTable(session,
                       resolution,
                       commit ? DurableTxnStateEnum::kCommitted : DurableTxnStateEnum::kAborted);
        const auto writes = writesTo(kNss);
        ASSERT_EQ(writes.size(), 4U);
        const auto followup =
            std::find_if(writes.begin() + 2, writes.end(), [&](const auto& write) {
                return write.doc["_id"].Int() == changedId;
            });
        ASSERT_NE(followup, writes.end());
        ASSERT_EQ(followup->workerIdx, expectedWorker(firstFollowup, newCount));
        // Reuse the logical session after the original splits have been released.
        session.setTxnNumber(2);
        auto nextPrepare = txnApplyOpsOp(
            {innerInsertOp(kNss, uuid, reuseId)}, session, OpTime(), ApplyOpsType::kPrepare);
        auto nextCommit = commitPreparedTxnOp(session, nextPrepare.getOpTime());
        pushToBuffer({nextPrepare});
        waitForGate(reuseGate);
        waitForPublication(nextPrepare);
        const auto progress = insertOp(kOtherNss, BSON("_id" << 1));
        pushToBuffer({nextCommit, progress});
        waitForPublication(progress);
        finishApplier();
        ASSERT_FALSE(manager->isSessionSplit(*session.getSessionId(), 2));
        ASSERT_EQ(pool->numSessionsForUser_forTest(systemUid), 2U);
        std::vector<BSONObj> expected{BSON("_id" << changedId << "v" << 1), BSON("_id" << reuseId)};
        if (!commit) {
            expected.push_back(BSON("_id" << otherId << "v" << 1));
        }
        assertCollectionContainsExactly(kNss, expected);
        assertTxnTable(session, nextCommit, DurableTxnStateEnum::kCommitted);
        assertPublished(progress);
    }

    std::shared_ptr<executor::ThreadPoolTaskExecutor> _executor;
    OplogBufferMock _buffer;
    std::unique_ptr<PipelinedOplogApplier> _applier;
    boost::optional<Future<void>> _finished;
    std::mutex _mutex;
    std::atomic<uint64_t> _nextInsertCallId{1};
    std::vector<ObservedWrite> _writes;
    std::map<int, Gate> _gates;
    // The gate on writes to config.transactions, set from onInsertsFn. Gated by namespace
    // rather than by _id because session records are keyed by the session id.
    Gate _txnTableGate;
    std::unique_ptr<RecordStore> _container;

    const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.poa_run");
    const NamespaceString kOtherNss =
        NamespaceString::createNamespaceString_forTest("test.poa_run_other");
};

// Model the synchronous validator reset performed during the step-up drain callback.
class CheckpointResetReplicationCoordinatorMock : public ReplicationCoordinatorMock {
public:
    using ReplicationCoordinatorMock::ReplicationCoordinatorMock;

    void signalApplierDrainComplete(OperationContext* opCtx, long long term) noexcept override {
        if (getOplogSyncState() == OplogSyncState::ApplierDraining) {
            invariant(applier);
            applier->resetCheckpointValidator();
        }
        ReplicationCoordinatorMock::signalApplierDrainComplete(opCtx, term);
    }

    OplogApplier* applier = nullptr;
};

// Unlike the buffer-level validation harness, these tests exercise production dispatch, adoption
// bookkeeping, and the advancer's publication barrier through the real run loop.
class PipelinedCheckpointAdoptionTest : public PipelinedOplogApplierRunTest {
protected:
    Options makeServiceContextOptions() override {
        return PipelinedOplogApplierRunTest::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<replicated_fast_count::test_helpers::
                                 ContinuousInternodeValidationTestPersistenceProvider>());
    }

    std::unique_ptr<ReplicationCoordinator> makeReplCoord(ServiceContext* service) override {
        return std::make_unique<CheckpointResetReplicationCoordinatorMock>(service);
    }

    void setUp() override {
        PipelinedOplogApplierRunTest::setUp();
        _stores = replicated_fast_count::test_helpers::createContainerFastCountStores(_opCtx.get());
        {
            UnreplicatedWritesBlock noRep(_opCtx.get());
            _uuid = createCollectionWithUuid(_opCtx.get(), kNss);
        }
        setServerParameter("replBatchLimitOperations", 1);
    }

    void tearDown() override {
        // Destroy the internal stores before the base fixture tears down the storage engine,
        // but only after all workers and publication have stopped using them.
        for (auto& [id, gate] : _gates) {
            if (!gate.release) {
                gate.release.set();
            }
        }
        if (_finished) {
            finishApplier();
        }
        _applier.reset();
        _stores = {};
        PipelinedOplogApplierRunTest::tearDown();
    }

    void startValidatingApplier() {
        startApplier();
        // The buffer starts in Running state; the callback is only used once the test asks for
        // step-up, after this pointer is installed.
        static_cast<CheckpointResetReplicationCoordinatorMock*>(
            ReplicationCoordinator::get(serviceContext))
            ->applier = _applier.get();
    }

    OplogEntry validatingInsert(int id) {
        const auto doc = BSON("_id" << id << "x" << id);
        return makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
            nextOpTime(), kNss, _uuid, doc, RecordId(id + 1), computeDocValidationHash(doc));
    }

    OplogEntry watermark() {
        return replicated_fast_count::test_helpers::makeWatermarkEntry(nextOpTime().getTimestamp());
    }

    OplogEntry checkpoint(Timestamp validAsOf, const std::vector<OplogEntry>& inserts = {}) {
        int64_t size = 0;
        CollectionHash hash{0};
        for (const auto& op : inserts) {
            size += op.getObject().objsize();
            hash ^= computeDocValidationHash(op.getObject());
        }
        return replicated_fast_count::test_helpers::makeCheckpointEntry(
            {.validAsOf = validAsOf, .ts = nextOpTime().getTimestamp()},
            {{_uuid,
              CollectionReplicatedMetadata{{size, static_cast<int64_t>(inserts.size())}, hash}}});
    }

    void awaitPublished(const OplogEntry& op) {
        auto* replCoord = ReplicationCoordinator::get(serviceContext);
        const auto deadline = Date_t::now() + Seconds(60);
        while (replCoord->getMyLastAppliedOpTime() < op.getOpTime()) {
            ASSERT_LT(Date_t::now(), deadline);
            sleepmillis(1);
        }
    }

    void adoptEmptyBaseline() {
        const auto mark = watermark();
        const auto cp = checkpoint(mark.getTimestamp());
        pushToBuffer({mark, cp});
        startValidatingApplier();
        awaitPublished(cp);
    }

    UUID _uuid = UUID::gen();
    replicated_fast_count::test_helpers::ContainerFastCountStores _stores;

private:
    unittest::ServerParameterGuard _recordIdsFlag{"featureFlagRecordIdsReplicated", true};
    unittest::ServerParameterGuard _fastCountFlag{"featureFlagReplicatedFastCount", true};
    unittest::ServerParameterGuard _containerWritesFlag{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard _perDocumentFlag{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    unittest::ServerParameterGuard _fassert{
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true};
};

TEST_F(PipelinedCheckpointAdoptionTest, OrdinaryAndAdoptionBatchesPipelineBehindEarlierWork) {
    unittest::ServerParameterGuard batchLimit{"replBatchLimitOperations", 100};
    const int heldId = idRoutedTo(0);
    const int laterId = idRoutedTo(1, heldId + 1);
    const int adoptionId = idRoutedTo(1, laterId + 1);
    auto& held = watchWriteOf(heldId, true);
    auto& later = watchWriteOf(laterId, false);
    auto& adoption = watchWriteOf(adoptionId, false);
    const auto first = validatingInsert(heldId);
    const auto second = validatingInsert(laterId);
    pushToBuffer({first});
    startValidatingApplier();
    waitForGate(held);
    pushToBuffer({second});
    waitForGate(later);
    ASSERT_LT(ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime(),
              first.getOpTime());
    const auto mark = watermark();
    const auto adoptionInsert = validatingInsert(adoptionId);
    const auto cp = checkpoint(mark.getTimestamp(), {first, second});
    otel::metrics::OtelMetricsCapturer metrics;
    pushToBuffer({mark, adoptionInsert, cp});
    waitForGate(adoption);
    // The adoption batch can apply on a free worker, but FIFO publication waits for the earlier
    // held batch. Its post-watermark delta must survive adoption and validate afterward.
    ASSERT_LT(ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime(),
              first.getOpTime());
    held.release.set();
    awaitPublished(cp);
    const auto nextMark = watermark();
    const auto nextCp = checkpoint(nextMark.getTimestamp(), {first, second, adoptionInsert});
    pushToBuffer({nextMark, nextCp});
    awaitPublished(nextCp);
    finishApplier();
    assertPublished(nextCp);
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 1, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, AdoptionReleasesSnapshotBeforeMultikeyPublication) {
    {
        UnreplicatedWritesBlock noRep(_opCtx.get());
        createIndex(_opCtx.get(),
                    kNss,
                    _uuid,
                    BSON("v" << 2 << "name" << "idx" << "key" << BSON("x" << 1)));
    }
    unittest::ServerParameterGuard batchLimit{"replBatchLimitOperations", 100};
    const auto mark = watermark();
    const auto doc = BSON("_id" << 1 << "x" << BSON_ARRAY(1 << 2));
    const auto insert = makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), kNss, _uuid, doc, RecordId(1), computeDocValidationHash(doc));
    const auto cp = checkpoint(mark.getTimestamp());
    otel::metrics::OtelMetricsCapturer metrics;
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        FailPointEnableBlock trailingDrain("hangBeforePipelinedApplierSerializedBatchDrain");
        pushToBuffer({mark, insert, cp});
        startValidatingApplier();
        publishing.wait();
        // Reaching the trailing drain while the first publish is held proves the checkpoint and
        // multikey-producing write belong to the same batch, rather than two separate publishes.
        trailingDrain.wait();
    }
    awaitPublished(cp);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths{{0U}});
    const auto nextMark = watermark();
    const auto nextCp = checkpoint(nextMark.getTimestamp(), {insert});
    pushToBuffer({nextMark, nextCp});
    awaitPublished(nextCp);
    finishApplier();
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 1, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, AdoptionBlocksLaterDispatchThroughScanAndPublication) {
    const int laterId = idRoutedTo(1);
    auto& later = watchWriteOf(laterId, false);
    const auto mark = watermark();
    pushToBuffer({mark});
    startValidatingApplier();
    awaitPublished(mark);
    const auto cp = checkpoint(mark.getTimestamp());
    const auto insert = validatingInsert(laterId);
    const auto nextMark = watermark();
    const auto nextCp = checkpoint(nextMark.getTimestamp(), {insert});
    otel::metrics::OtelMetricsCapturer metrics;
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        {
            // Arm a trailing-drain-only hook before dispatch. The idle-wait hook can either miss
            // a dispatcher already asleep on its CV, or catch the previous batch's leading drain.
            FailPointEnableBlock waiting("hangBeforePipelinedApplierSerializedBatchDrain");
            pushToBuffer({cp});
            publishing.wait();
            waiting.wait();
            pushToBuffer({insert, nextMark, nextCp});
        }
        // The dispatcher is released to execute the real trailing drain. Workers have finished,
        // and the FIFO may be empty, but the held scan/publication must still block dispatch.
        ASSERT_FALSE(later.reached.waitFor(_opCtx.get(), Milliseconds(500)));
        assertPublished(mark);
    }
    waitForGate(later);
    finishApplier();
    assertPublished(nextCp);
    // If the scan saw nextCp's later metadata, this validation would double-count the insert.
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 1, .evicted = 2, .skipped = 1, .succeeded = 1, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, MissedWatermarkDoesNotRemoveBarrierAndLaterDeltasSurvive) {
    const int laterId = idRoutedTo(1, 2);
    auto& later = watchWriteOf(laterId, false);
    const auto missedMark = watermark();  // Not sent to the standby.
    const auto missedCp = checkpoint(missedMark.getTimestamp());
    otel::metrics::OtelMetricsCapturer metrics;
    pushToBuffer({missedCp});
    startValidatingApplier();
    awaitPublished(missedCp);
    const auto mark = watermark();
    pushToBuffer({mark});
    awaitPublished(mark);
    // This delta follows the adopted watermark, but precedes the checkpoint entry itself.
    const auto insert = validatingInsert(1);
    pushToBuffer({insert});
    awaitPublished(insert);
    const auto cp = checkpoint(mark.getTimestamp());
    const auto secondInsert = validatingInsert(laterId);
    const auto nextMark = watermark();
    const auto nextCp = checkpoint(nextMark.getTimestamp(), {insert, secondInsert});
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        {
            FailPointEnableBlock waiting("hangBeforePipelinedApplierSerializedBatchDrain");
            pushToBuffer({cp});
            publishing.wait();
            waiting.wait();
            pushToBuffer({secondInsert, nextMark, nextCp});
        }
        ASSERT_FALSE(later.reached.waitFor(_opCtx.get(), Milliseconds(500)));
    }
    finishApplier();
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 2, .skipped = 2, .succeeded = 1, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, CheckpointBatchesPipelineAfterAdoption) {
    const int laterId = idRoutedTo(1);
    auto& later = watchWriteOf(laterId, false);
    adoptEmptyBaseline();
    const auto firstInsert = validatingInsert(laterId + 1);
    const auto mark = watermark();
    pushToBuffer({firstInsert, mark});
    awaitPublished(mark);
    const auto cp = checkpoint(mark.getTimestamp(), {firstInsert});
    const auto insert = validatingInsert(laterId);
    const auto nextMark = watermark();
    const auto nextCp = checkpoint(nextMark.getTimestamp(), {firstInsert, insert});
    otel::metrics::OtelMetricsCapturer metrics;
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({cp});
        publishing.wait();
        pushToBuffer({insert, nextMark, nextCp});
        waitForGate(later);
        assertPublished(mark);
    }
    finishApplier();
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 1, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, DisabledValidationAddsNoCheckpointBarrier) {
    const int laterId = idRoutedTo(1);
    auto& later = watchWriteOf(laterId, false);
    // Runtime re-enablement is forbidden, so restore the atomic without the parameter setter.
    const bool previous = disableContinuousInternodeValidationPerCollection.load();
    disableContinuousInternodeValidationPerCollection.store(true);
    ON_BLOCK_EXIT(
        [previous] { disableContinuousInternodeValidationPerCollection.store(previous); });
    const auto mark = watermark();
    pushToBuffer({mark});
    startValidatingApplier();
    awaitPublished(mark);
    const auto cp = checkpoint(mark.getTimestamp());
    const auto insert = validatingInsert(laterId);
    otel::metrics::OtelMetricsCapturer metrics;
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({cp});
        publishing.wait();
        pushToBuffer({insert});
        waitForGate(later);
    }
    finishApplier();
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 0, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, DispatchedBatchRetainsValidationAfterDisablement) {
    const auto mark = watermark();
    pushToBuffer({mark});
    startValidatingApplier();
    awaitPublished(mark);
    const auto cp = checkpoint(mark.getTimestamp());
    const bool previous = disableContinuousInternodeValidationPerCollection.load();
    ON_BLOCK_EXIT(
        [previous] { disableContinuousInternodeValidationPerCollection.store(previous); });
    otel::metrics::OtelMetricsCapturer metrics;
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({cp});
        publishing.wait();
        // Disabling validation must not change this batch's decision while it awaits publication.
        disableContinuousInternodeValidationPerCollection.store(true);
    }
    finishApplier();
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 0, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, StepUpDrainResetsBaselineAndRestoresAdoptionBarrier) {
    const int laterId = idRoutedTo(1);
    auto& later = watchWriteOf(laterId, false);
    adoptEmptyBaseline();
    auto* mock = static_cast<CheckpointResetReplicationCoordinatorMock*>(
        ReplicationCoordinator::get(serviceContext));
    mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::ApplierDraining);
    ASSERT_TRUE(mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Seconds(60)));
    mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::Running);
    const auto mark = watermark();
    pushToBuffer({mark});
    awaitPublished(mark);
    const auto cp = checkpoint(mark.getTimestamp());
    const auto insert = validatingInsert(laterId);
    otel::metrics::OtelMetricsCapturer metrics;
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        {
            FailPointEnableBlock waiting("hangBeforePipelinedApplierSerializedBatchDrain");
            pushToBuffer({cp});
            publishing.wait();
            waiting.wait();
            pushToBuffer({insert});
        }
        ASSERT_FALSE(later.reached.waitFor(_opCtx.get(), Milliseconds(500)));
    }
    finishApplier();
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 0, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});
}

TEST_F(PipelinedCheckpointAdoptionTest, ValidationBuffersFollowLiveWorkerResize) {
    CachedCollectionProperties cache;
    int id = 1;
    for (;; ++id) {
        auto op = makeInsertDocumentOplogEntry(
            OpTime(Timestamp(1, 1), 1), kNss, BSON("_id" << id << "x" << id));
        std::vector<std::vector<ApplierOperation>> writers(4);
        if (OplogApplierUtils::addToWriterVector(_opCtx.get(), &op, &writers, &cache) == 3) {
            break;
        }
    }
    auto& addedWorker = watchWriteOf(id, false);
    // The applier is constructed with four workers, but the first batch resizes to two.
    unittest::ServerParameterGuard workerCount{"replWriterThreadCount", 2};
    adoptEmptyBaseline();
    // Four workers also fit the pool's limit when CI exposes only one CPU.
    unittest::ServerParameterGuard expandedWorkers{"replWriterThreadCount", 4};
    const auto insert = validatingInsert(id);
    const auto mark = watermark();
    const auto cp = checkpoint(mark.getTimestamp(), {insert});
    otel::metrics::OtelMetricsCapturer metrics;
    pushToBuffer({insert, mark, cp});
    waitForGate(addedWorker);
    const auto writes = writesTo(kNss);
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes.front().workerIdx, 3U);
    awaitPublished(cp);
    finishApplier();
    replicated_fast_count::test_helpers::expectValidatorMetrics(
        metrics, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PipelinedOplogApplierRunTest, AppliesEveryBatchInTheBufferOnTheWorkers) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    // Small batches so the loop pulls and dispatches several of them.
    setServerParameter("replBatchLimitOperations", 8);

    std::vector<OplogEntry> ops;
    std::vector<BSONObj> expected;
    for (int i = 0; i < 50; ++i) {
        ops.push_back(insertOp(kNss, BSON("_id" << i)));
        expected.push_back(BSON("_id" << i));
    }
    ops.push_back(updateOp(kNss, BSON("_id" << 1), BSON("a" << 1)));
    expected[1] = BSON("_id" << 1 << "a" << 1);
    ops.push_back(deleteOp(kNss, BSON("_id" << 2)));
    expected.erase(expected.begin() + 2);

    applyThroughBuffer(ops);

    assertCollectionContainsExactly(kNss, expected);
    assertPublished(ops.back());
}

TEST_F(PipelinedOplogApplierRunTest, PublishesLastBatchWithItsOriginalWallTime) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 1);
    std::vector<OplogEntry> ops;
    for (int i = 0; i < 8; ++i) {
        // Decreasing wall times must not be used to order batches or replace the original wall
        // time.
        ops.emplace_back(DurableOplogEntry{DurableOplogEntryParams{
            .opTime = nextOpTime(),
            .opType = OpTypeEnum::kInsert,
            .nss = kNss,
            .oField = BSON("_id" << i),
            .wallClockTime = Date_t::fromMillisSinceEpoch(1000 - i),
        }});
    }
    applyThroughBuffer(ops);
    assertPublished(ops.back());
}

TEST_F(PipelinedOplogApplierRunTest, PublishesWhileDispatcherIsWaitingForMoreData) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto op = insertOp(kNss, BSON("_id" << 0));
    pushToBuffer({op});
    startApplier();

    const auto deadline = Date_t::now() + Seconds(60);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    while (replCoord->getMyLastAppliedOpTime() < op.getOpTime()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepmillis(1);
    }
    ASSERT_FALSE(_finished->isReady());
    assertPublished(op);
    finishApplier();
}

// Shutdown waits for the advancer to finish publication after it pops the last batch.
TEST_F(PipelinedOplogApplierRunTest, ShutdownWaitsForPublicationAfterTheLastBatchIsPopped) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    const auto before = replCoord->getMyLastAppliedOpTimeAndWallTime();
    auto op = insertOp(kNss, BSON("_id" << 0));
    {
        // Hold the advancer after it pops the last batch, before it updates lastApplied.
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({op});
        startApplier();
        publishing.wait();
        unittest::LogCaptureGuard logs;
        {
            // Pause drain after it sees the advancer is still busy, despite the empty FIFO queue.
            FailPointEnableBlock beforeWait("hangBeforePipelinedApplierIdleWait");
            shutdownApplier();
            beforeWait.wait();
            ASSERT_FALSE(_finished->isReady());
            ASSERT_EQ(logs.countTextContaining("Shutting down pipelined oplog applier advancer"),
                      0);
            ASSERT_EQ(replCoord->getMyLastAppliedOpTimeAndWallTime(), before);
            // The kNoTimestamp read sees the committed document without waiting for lastApplied.
            assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
        }
        // The idle-wait failpoint is now disabled; leaving this scope also releases publication.
    }
    _finished->get();
    _finished.reset();
    assertPublished(op);
}

// Shutdown waits for a zero-worker batch's publication even though every worker is already idle.
TEST_F(PipelinedOplogApplierRunTest, ShutdownWaitsForPublicationOfAZeroWorkerBatch) {
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    const auto before = replCoord->getMyLastAppliedOpTimeAndWallTime();
    auto op = containerOp(createBytesContainer(),
                          OpTypeEnum::kContainerInsert,
                          packedInsertOf({}, BSONBinData("V", 1, BinDataGeneral)));
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({op});
        startApplier();
        publishing.wait();
        unittest::LogCaptureGuard logs;
        {
            FailPointEnableBlock beforeWait("hangBeforePipelinedApplierIdleWait");
            shutdownApplier();
            beforeWait.wait();
            ASSERT_FALSE(_finished->isReady());
            ASSERT_EQ(logs.countTextContaining("Shutting down pipelined oplog applier advancer"),
                      0);
            ASSERT_EQ(replCoord->getMyLastAppliedOpTimeAndWallTime(), before);
        }
    }
    _finished->get();
    _finished.reset();
    assertPublished(op);
}

// Draining without dispatched batches must finish without changing replication progress.
TEST_F(PipelinedOplogApplierRunTest, DrainsAnEmptyPipeline) {
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    const auto before = replCoord->getMyLastAppliedOpTimeAndWallTime();
    applyThroughBuffer({});
    ASSERT_EQ(replCoord->getMyLastAppliedOpTimeAndWallTime(), before);
}

// The buffer ran out in ApplierDraining state with nothing in flight, so the dispatcher must
// signal drain completion without changing replication progress, and must stay alive afterwards.
TEST_F(PipelinedOplogApplierRunTest, SignalsApplierDrainCompleteOnAnEmptyPipeline) {
    auto* mock =
        static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(serviceContext));
    const auto before = mock->getMyLastAppliedOpTimeAndWallTime();
    mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::ApplierDraining);
    startApplier();

    ASSERT_TRUE(mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Seconds(60)));
    auto records = mock->getApplierDrainCompleteRecords();
    ASSERT_EQ(records.size(), 1);
    ASSERT_EQ(records[0].term, mock->getTerm());
    ASSERT_EQ(records[0].lastApplied, before);
    // The dispatcher stays alive after signaling, like the classic applier while primary.
    ASSERT_FALSE(_finished->isReady());
    finishApplier();
    // The shutdown path exits through mustShutdown and does not signal again.
    ASSERT_EQ(mock->getApplierDrainCompleteRecords().size(), 1);
}

// The drain-complete signal must not fire until every batch dispatched before the buffer ran out
// has been applied and published, even though the buffer itself is empty.
TEST_F(PipelinedOplogApplierRunTest,
       SignalsApplierDrainCompleteOnlyAfterInflightBatchesArePublished) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 1);
    auto* mock =
        static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(serviceContext));

    // The held op stays in flight on one worker; the free op routes elsewhere so the dispatcher
    // can drain the buffer and move on, leaving unpublished batches behind.
    const int heldId = idRoutedTo(0);
    const int freeId = idRoutedTo(1, heldId + 1);
    auto heldOp = insertOp(kNss, BSON("_id" << heldId));
    auto freeOp = insertOp(kNss, BSON("_id" << freeId));
    auto& gate = watchWriteOf(heldId, /*hold=*/true);
    pushToBuffer({heldOp, freeOp});
    startApplier();
    waitForGate(gate);

    {
        // Prove the dispatcher entered the step-up drain while the worker is still held.
        FailPointEnableBlock drainFp("hangBeforePipelinedApplierDrain");
        mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::ApplierDraining);
        drainFp.wait();
        // The drain cannot complete while the held worker has not finished, so the signal cannot
        // have fired.
        ASSERT_FALSE(
            mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Milliseconds(500)));
    }
    // The drain fail point is gone, but the worker is still held, so the drain still cannot
    // complete.
    ASSERT_FALSE(mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Milliseconds(500)));
    gate.release.set();

    ASSERT_TRUE(mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Seconds(60)));
    auto records = mock->getApplierDrainCompleteRecords();
    ASSERT_EQ(records.size(), 1);
    ASSERT_EQ(records[0].term, mock->getTerm());
    // Everything dispatched was published before the signal, so lastApplied reached the last
    // dispatched op.
    ASSERT_EQ(records[0].lastApplied,
              (OpTimeAndWallTime{freeOp.getOpTime(), freeOp.getWallClockTime()}));
    assertPublished(freeOp);
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId), BSON("_id" << freeId)});
    finishApplier();
}

// A resize must drain in-flight work before the next batch is dispatched. The insert is held on
// worker 3 of the 4-worker pool; the next insert runs after the resize to 3 workers and must not
// run until the held insert has finished.
TEST_F(PipelinedOplogApplierRunTest, ResizeDrainsInFlightWorkBeforeDispatchingNextBatch) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 1);
    constexpr size_t kNewNumWorkers = 3;
    ASSERT_EQ(kNumWorkers, 4);

    const int heldId = idRoutedTo(kNumWorkers - 1);
    const int nextId = heldId + 1;
    auto& gate = watchWriteOf(heldId, /*hold=*/true);
    pushToBuffer({insertOp(kNss, BSON("_id" << heldId))});
    startApplier();
    waitForGate(gate);

    const auto getInserts = [&]() {
        const auto writes = writesTo(kNss);
        std::vector<ObservedWrite> out;
        std::copy_if(writes.begin(), writes.end(), std::back_inserter(out), [&](const auto& write) {
            return write.kind == WriteKind::kInsert;
        });
        return out;
    };
    // The held insert was written by worker 3 of the 4-worker pool.
    const auto heldInserts = getInserts();
    ASSERT_EQ(heldInserts.size(), 1);
    ASSERT_EQ(heldInserts[0].workerIdx, kNumWorkers - 1);

    // The next batch dispatch resizes the pool, which must wait for the held insert.
    setServerParameter("replWriterThreadCount", static_cast<int>(kNewNumWorkers));
    pushToBuffer({insertOp(kNss, BSON("_id" << nextId))});

    // Without the drain, the next insert would be written by its new worker right away.
    sleepFor(Milliseconds(500));
    ASSERT_EQ(getInserts().size(), 1);

    gate.release.set();
    finishApplier();

    // The next insert ran once, on a worker of the 3-worker pool, after the held insert finished.
    const auto inserts = getInserts();
    ASSERT_EQ(inserts.size(), 2);
    ASSERT_EQ(inserts[0].workerIdx, kNumWorkers - 1);
    ASSERT_LT(inserts[1].workerIdx, kNewNumWorkers);
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId), BSON("_id" << nextId)});
}

// A pre-images ranged truncate may not be applied while a batch whose entries write inside its
// range is still in flight.
// In this test:
// 1. One worker is held applying inserts from an earlier batch while
// 2. A second worker will receive a truncateRange to truncate the entries being written
//    to in the earlier batch.
// The dispatcher must wait for worker (1) to drain before dispatching the truncateRange.
TEST_F(PipelinedOplogApplierRunTest, PreImagesTruncateWaitsForInFlightBatchCoveringItsRange) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    // The truncate's validation requires the pre-images collection: clustered, no indexes.
    {
        CollectionOptions preImagesOptions;
        preImagesOptions.clusteredIndex.emplace(
            clustered_util::makeCanonicalClusteredInfoForLegacyFormat());
        createCollection(
            _opCtx.get(), NamespaceString::kChangeStreamPreImagesNamespace, preImagesOptions);
    }

    // Records when the truncate's range validation passed and the truncate was applied.
    Notification<void> truncateApplied;
    _opObserver->onTruncateRangeFn = [&](OperationContext*,
                                         const CollectionPtr&,
                                         const RecordId&,
                                         const RecordId&,
                                         int64_t,
                                         int64_t,
                                         repl::OpTime&) {
        truncateApplied.set();
    };

    // Command ops route by namespace alone, so the truncate lands on a fixed worker. Hold a
    // batch of inserts routed to a different worker.
    const size_t truncateWorker = expectedWorker(makeTruncateRangeOnPreImagesEntry(0, 0));
    const size_t heldWorker = (truncateWorker + 1) % kNumWorkers;
    const int heldId = idRoutedTo(heldWorker);
    const int heldId2 = idRoutedTo(heldWorker, heldId + 1);
    auto& held = watchWriteOf(heldId, /*hold=*/true);

    auto insert1 = insertOp(kNss, BSON("_id" << heldId));
    auto insert2 = insertOp(kNss, BSON("_id" << heldId2));
    // The truncate's optime follows the inserts', and its range top covers the first insert's
    // timestamp while staying at or below the inserts batch's last op: the range becomes
    // eligible exactly once the inserts batch is published.
    const auto firstInsertSecs = static_cast<int>(insert1.getOpTime().getTimestamp().getSecs());
    auto truncateOp = makeTruncateRangeOnPreImagesEntry(firstInsertSecs + 2, firstInsertSecs);

    pushToBuffer({insert1, insert2});
    startApplier();
    // The batch of inserts is now in flight, held on its worker after the first write.
    waitForGate(held);

    pushToBuffer({truncateOp});

    // While the inserts batch is in flight, lastApplied and the all-durable timestamp are below
    // the truncate's range top, so the truncate must not apply.
    ASSERT_FALSE(truncateApplied.waitFor(_opCtx.get(), Milliseconds(500)));

    held.release.set();
    ASSERT_TRUE(truncateApplied.waitFor(_opCtx.get(), Seconds(60)));
    finishApplier();
    assertPublished(truncateOp);
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId), BSON("_id" << heldId2)});
}

// The step-up drain waits for the advancer's publication, not just worker idleness: the final
// batch's publication side effects must finish before the signal fires.
TEST_F(PipelinedOplogApplierRunTest, StepUpDrainWaitsForAdvancerPublication) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto* mock =
        static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(serviceContext));
    auto op = insertOp(kNss, BSON("_id" << 0));
    {
        // Hold the advancer after it pops the batch, before it publishes lastApplied.
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({op});
        startApplier();
        publishing.wait();
        {
            // Prove the dispatcher's step-up drain reached the advancer idle wait.
            FailPointEnableBlock beforeWait("hangBeforePipelinedApplierIdleWait");
            mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::ApplierDraining);
            beforeWait.wait();
            // Workers are idle but publication is held, so the drain cannot complete yet.
            ASSERT_FALSE(
                mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Milliseconds(500)));
        }
        // The idle-wait fail point is gone, but the advancer is still paused before publication,
        // so the drain still cannot complete.
        ASSERT_FALSE(
            mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Milliseconds(500)));
    }
    // Publication resumed, so the drain completes and signals.
    ASSERT_TRUE(mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Seconds(60)));
    auto records = mock->getApplierDrainCompleteRecords();
    ASSERT_EQ(records.size(), 1);
    ASSERT_EQ(records[0].lastApplied, (OpTimeAndWallTime{op.getOpTime(), op.getWallClockTime()}));
    assertPublished(op);
    finishApplier();
}

// After signaling drain completion the dispatcher stays alive and applies again once the sync
// state returns to Running, without restarting any threads.
TEST_F(PipelinedOplogApplierRunTest, AppliesAgainAfterStepUpDrainComplete) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto* mock =
        static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(serviceContext));

    auto first = insertOp(kNss, BSON("_id" << 0));
    pushToBuffer({first});
    startApplier();

    const auto deadline = Date_t::now() + Seconds(60);
    while (mock->getMyLastAppliedOpTime() < first.getOpTime()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepmillis(1);
    }

    mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::ApplierDraining);
    ASSERT_TRUE(mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Seconds(60)));
    ASSERT_FALSE(_finished->isReady());

    // The coordinator restarts oplog application; the same dispatcher thread picks up where it
    // left off.
    mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::Running);
    auto second = insertOp(kNss, BSON("_id" << 1));
    pushToBuffer({second});
    while (mock->getMyLastAppliedOpTime() < second.getOpTime()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepmillis(1);
    }
    assertPublished(second);
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
    finishApplier();
    ASSERT_EQ(mock->getApplierDrainCompleteRecords().size(), 1);
}

// Every op is applied by the worker the router selects for it, and the batch reaches more than one
// worker.
TEST_F(PipelinedOplogApplierRunTest, AppliesEachOpOnTheWorkerTheRouterSelects) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    createCollectionWithUuid(_opCtx.get(), kOtherNss);
    // One document per worker in kNss, plus a few in another collection.
    std::vector<OplogEntry> ops;
    int nextId = 0;
    for (size_t workerIdx = 0; workerIdx < kNumWorkers; ++workerIdx) {
        nextId = idRoutedTo(workerIdx, nextId);
        ops.push_back(insertOp(kNss, BSON("_id" << nextId++)));
    }
    for (int i = 0; i < 4; ++i) {
        ops.push_back(insertOp(kOtherNss, BSON("_id" << i)));
    }
    // {nss, _id} -> workerIdx
    std::map<std::pair<NamespaceString, int>, size_t> expectedWorkerByDoc;
    for (const auto& op : ops) {
        expectedWorkerByDoc[{op.getNss(), op.getObject()["_id"].Int()}] = expectedWorker(op);
    }

    applyThroughBuffer(ops);

    std::lock_guard lk(_mutex);
    std::set<std::pair<NamespaceString, int>> observedDocs;
    std::set<size_t> observedWorkers;
    // Check that each write was an insert, that it was only written once, and it was applied by the
    // correct worker thread.
    for (const auto& write : _writes) {
        ASSERT_EQ(write.kind, WriteKind::kInsert);
        auto key = std::make_pair(write.nss, write.doc["_id"].Int());
        ASSERT_TRUE(observedDocs.insert(key).second) << "written twice: " << write.doc;
        ASSERT_EQ(write.workerIdx, expectedWorkerByDoc.at(key)) << write.doc;
        observedWorkers.insert(write.workerIdx);
    }
    ASSERT_EQ(observedDocs.size(), expectedWorkerByDoc.size());
    ASSERT_EQ(observedWorkers.size(), kNumWorkers);
}

// Ops on one document all reach the same worker and are applied in oplog order.
TEST_F(PipelinedOplogApplierRunTest, AppliesOpsOnOneDocumentOnOneWorkerInOplogOrder) {
    createCollectionWithUuid(_opCtx.get(), kNss);

    applyThroughBuffer({insertOp(kNss, BSON("_id" << 0)),
                        deleteOp(kNss, BSON("_id" << 0)),
                        insertOp(kNss, BSON("_id" << 0 << "a" << 1)),
                        deleteOp(kNss, BSON("_id" << 0)),
                        insertOp(kNss, BSON("_id" << 0 << "a" << 2))});

    auto writes = writesTo(kNss);
    ASSERT_EQ(writes.size(), 5);
    const std::vector<WriteKind> expectedKinds{WriteKind::kInsert,
                                               WriteKind::kDelete,
                                               WriteKind::kInsert,
                                               WriteKind::kDelete,
                                               WriteKind::kInsert};
    for (size_t i = 0; i < writes.size(); ++i) {
        ASSERT_EQ(writes[i].workerIdx, writes.front().workerIdx);
        ASSERT_EQ(writes[i].kind, expectedKinds[i]) << "write " << i;
    }
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0 << "a" << 2)});
}

// A worker receives its whole slice of a batch as one work item: consecutive inserts on one
// collection in a single item are applied as one grouped insert, so each participating worker
// makes exactly one insert call holding all of its documents, in oplog order.
TEST_F(PipelinedOplogApplierRunTest, EnqueuesOneWorkItemPerParticipatingWorkerPerBatch) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    std::vector<OplogEntry> ops;
    std::map<size_t, std::vector<BSONObj>> expectedDocsByWorker;
    for (int i = 0; i < 12; ++i) {
        ops.push_back(insertOp(kNss, BSON("_id" << i)));
        expectedDocsByWorker[expectedWorker(ops.back())].push_back(BSON("_id" << i));
    }
    // Ensure at least two workers were assigned ops.
    ASSERT_GT(expectedDocsByWorker.size(), 1);

    applyThroughBuffer(ops);

    auto calls = insertCallsTo(kNss);
    // Each worker should have one grouped insert call.
    ASSERT_EQ(calls.size(), expectedDocsByWorker.size());
    std::set<size_t> workersSeen;
    for (const auto& [workerIdx, docs] : calls) {
        ASSERT_TRUE(workersSeen.insert(workerIdx).second)
            << "worker " << workerIdx << " made more than one insert call";
        const auto& expectedDocs = expectedDocsByWorker.at(workerIdx);
        ASSERT_EQ(docs.size(), expectedDocs.size()) << "worker " << workerIdx;
        for (size_t i = 0; i < docs.size(); ++i) {
            ASSERT_BSONOBJ_EQ(docs[i], expectedDocs[i]);
        }
    }
}

// A non-transactional applyOps entry is never applied as a unit: each inner op is routed as if it
// had been its own oplog entry.
TEST_F(PipelinedOplogApplierRunTest, RoutesTheInnerOpsOfANonTransactionalApplyOps) {
    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    auto applyOps =
        applyOpsInsertingOp(kNss, uuid, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)});
    auto plainInsert = insertOp(kNss, BSON("_id" << 3));
    std::map<int, size_t> expectedWorkerById;
    for (auto& innerOp : ApplyOps::extractOperations(applyOps)) {
        expectedWorkerById[innerOp.getObject()["_id"].Int()] = expectedWorker(innerOp);
    }
    expectedWorkerById[3] = expectedWorker(plainInsert);

    applyThroughBuffer({applyOps, plainInsert});

    auto writes = writesTo(kNss);
    std::set<int> observedIds;
    for (const auto& write : writes) {
        ASSERT_EQ(write.kind, WriteKind::kInsert);
        auto id = write.doc["_id"].Int();
        ASSERT_TRUE(observedIds.insert(id).second) << "written twice: " << write.doc;
        ASSERT_EQ(write.workerIdx, expectedWorkerById.at(id)) << write.doc;
    }
    ASSERT_EQ(observedIds, (std::set<int>{0, 1, 2, 3}));
    assertCollectionContainsExactly(
        kNss, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
}

// Ops on one document keep their oplog order whether they arrive as plain entries, inside one
// applyOps entry, across applyOps entries, or across batch boundaries.
TEST_F(PipelinedOplogApplierRunTest, AppliesDependentOpsInsideAndOutsideApplyOpsInOplogOrder) {
    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    // Every outer oplog entry in its own batch.
    setServerParameter("replBatchLimitOperations", 1);

    applyThroughBuffer({
        insertOp(kNss, BSON("_id" << 0 << "a" << 0)),
        // Two dependent updates of the same document inside one applyOps: only the second may win.
        applyOpsOp({MutableOplogEntry::makeUpdateOperation(
                        kNss, uuid, setUpdate(BSON("a" << 1)), BSON("_id" << 0)),
                    MutableOplogEntry::makeUpdateOperation(
                        kNss, uuid, setUpdate(BSON("a" << 2)), BSON("_id" << 0)),
                    MutableOplogEntry::makeInsertOperation(
                        kNss, uuid, BSON("_id" << 1 << "b" << 0), BSON("_id" << 1))}),
        deleteOp(kNss, BSON("_id" << 1)),
        applyOpsOp({MutableOplogEntry::makeInsertOperation(
            kNss, uuid, BSON("_id" << 1 << "b" << 1), BSON("_id" << 1))}),
        updateOp(kNss, BSON("_id" << 1), BSON("c" << 1)),
    });

    assertCollectionContainsExactly(
        kNss, {BSON("_id" << 0 << "a" << 2), BSON("_id" << 1 << "b" << 1 << "c" << 1)});
}

// A packed container op is split into single-key ops before routing, so a later op on one of its
// keys is applied after it by the same worker.
TEST_F(PipelinedOplogApplierRunTest, ExpandsPackedContainerOpsBeforeRouting) {
    auto ident = createBytesContainer();
    auto value = BSONBinData("V", 1, BinDataGeneral);

    applyThroughBuffer(
        {containerOp(
             ident, OpTypeEnum::kContainerInsert, packedInsertOf({"K1", "K2", "K3"}, value)),
         containerOp(ident, OpTypeEnum::kContainerDelete, BSON("k" << bytesKey("K2")))});

    ASSERT_TRUE(containerHasKey(ident, "K1"));
    ASSERT_FALSE(containerHasKey(ident, "K2"));
    ASSERT_TRUE(containerHasKey(ident, "K3"));
}

// A packed container op nested in an applyOps entry is expanded too, so a later delete of one of
// its keys is applied after the insert of that key.
TEST_F(PipelinedOplogApplierRunTest, ExpandsPackedContainerOpsInsideApplyOps) {
    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    auto ident = createBytesContainer();
    auto value = BSONBinData("V", 1, BinDataGeneral);

    applyThroughBuffer(
        {applyOpsOp({MutableOplogEntry::makeInsertOperation(
                         kNss, uuid, BSON("_id" << 0), BSON("_id" << 0)),
                     containerReplOp(ident,
                                     OpTypeEnum::kContainerInsert,
                                     packedInsertOf({"K1", "K2", "K3"}, value))}),
         containerOp(ident, OpTypeEnum::kContainerDelete, BSON("k" << bytesKey("K2")))});

    ASSERT_TRUE(containerHasKey(ident, "K1"));
    ASSERT_FALSE(containerHasKey(ident, "K2"));
    ASSERT_TRUE(containerHasKey(ident, "K3"));
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
}

TEST_F(PipelinedOplogApplierRunTest, PublishesAPackedContainerBatchWithNoWorkerSlices) {
    auto ident = createBytesContainer();
    auto value = BSONBinData("V", 1, BinDataGeneral);
    auto empty = containerOp(ident, OpTypeEnum::kContainerInsert, packedInsertOf({}, value));
    applyThroughBuffer({empty});
    assertPublished(empty);
}

TEST_F(PipelinedOplogApplierRunTest, PublishesOriginalBatchBoundaryWhenExpansionRemovesTheLastOp) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto ident = createBytesContainer();
    auto insert = insertOp(kNss, BSON("_id" << 0));
    auto empty = containerOp(ident,
                             OpTypeEnum::kContainerInsert,
                             packedInsertOf({}, BSONBinData("V", 1, BinDataGeneral)));
    applyThroughBuffer({insert, empty});
    assertPublished(empty);
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
}

// The collection's in-memory record count follows the writes the workers make.
TEST_F(PipelinedOplogApplierRunTest, FastCountFollowsTheWorkersWrites) {
    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    std::vector<OplogEntry> ops;
    std::vector<BSONObj> expected;
    for (int i = 0; i < 10; ++i) {
        ops.push_back(insertOp(kNss, BSON("_id" << i)));
        expected.push_back(BSON("_id" << i));
    }
    ops.push_back(updateOp(kNss, BSON("_id" << 3), BSON("a" << 1)));
    expected[3] = BSON("_id" << 3 << "a" << 1);
    ops.push_back(deleteOp(kNss, BSON("_id" << 7)));
    expected.erase(expected.begin() + 7);
    ops.push_back(applyOpsInsertingOp(kNss, uuid, {BSON("_id" << 10), BSON("_id" << 11)}));
    expected.push_back(BSON("_id" << 10));
    expected.push_back(BSON("_id" << 11));

    applyThroughBuffer(ops);

    // assertCollectionContainsExactly compares the record count against a scan of the documents.
    assertCollectionContainsExactly(kNss, expected);
}

TEST_F(PipelinedOplogApplierRunTest, PublishesImmediateMultikeyWrites) {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    auto insert = insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)));

    // Publication must include the multikey catalog write.
    applyThroughBuffer({insert});
    assertPublished(insert);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}}));
}

TEST_F(PipelinedOplogApplierRunTest, PublishesMultikeyWritesFromEveryWorker) {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1 << "b" << 1));
    auto first =
        insertOp(kNss, BSON("_id" << idRoutedTo(0) << "a" << BSON_ARRAY(1 << 2) << "b" << 1));
    auto second =
        insertOp(kNss, BSON("_id" << idRoutedTo(1) << "a" << 1 << "b" << BSON_ARRAY(3 << 4)));

    applyThroughBuffer({first, second});

    // A published batch must include the catalog changes discovered by both workers.
    assertPublished(second);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}, {0U}}));
}

TEST_F(PipelinedOplogApplierRunTest, PublishesMultikeyWritesFromSuccessiveBatches) {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1 << "b" << 1));
    auto first = insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2) << "b" << 1));
    applyThroughBuffer({first});
    assertPublished(first);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}, {}}));

    // An update in a later batch contributes a new path to an already multikey index.
    auto second = updateOp(kNss, BSON("_id" << 0), BSON("a" << 1 << "b" << BSON_ARRAY(3 << 4)));
    applyThroughBuffer({second});
    assertPublished(second);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}, {0U}}));
}

// Records the advancer's catalog writes while applying them through the real storage interface.
class PipelinedMultikeyPublishTest : public PipelinedOplogApplierRunTest {
protected:
    class RecordingStorageInterface : public StorageInterfaceImpl {
    public:
        Status setIndexIsMultikey(OperationContext* opCtx,
                                  const NamespaceString& nss,
                                  const UUID& uuid,
                                  const std::string& indexName,
                                  const KeyStringSet& keys,
                                  const MultikeyPaths& paths,
                                  Timestamp ts) override {
            MultikeyPathInfo info{nss, uuid, indexName, keys, paths, ts};
            if (beforeFlush) {
                auto status = beforeFlush(opCtx, info);
                if (!status.isOK()) {
                    return status;
                }
            }
            auto status = StorageInterfaceImpl::setIndexIsMultikey(
                opCtx, nss, uuid, indexName, keys, paths, ts);
            if (status.isOK()) {
                std::lock_guard lk(_mutex);
                _writes.push_back(std::move(info));
            }
            return status;
        }

        WorkerMultikeyPathInfo writes() {
            std::lock_guard lk(_mutex);
            return _writes;
        }

        // Set before starting the applier and reset only after it has finished.
        std::function<Status(OperationContext*, const MultikeyPathInfo&)> beforeFlush;

    private:
        std::mutex _mutex;
        WorkerMultikeyPathInfo _writes;
    };

    RecordingStorageInterface _storage;
};

TEST_F(PipelinedMultikeyPublishTest, SharedFlushMergesEqualTimestampsAndPreservesLaterPaths) {
    const auto uuid =
        createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1 << "b" << 1 << "c" << 1));
    const auto first = nextOpTime().getTimestamp();
    const auto later = nextOpTime().getTimestamp();
    std::vector<WorkerMultikeyPathInfo> metadata{
        {{kNss, uuid, "idx", {}, {{}, {}, {0U}}, later}},
        {},
        {{kNss, uuid, "idx", {}, {{0U}, {}, {}}, Timestamp()}},
        {{kNss, uuid, "idx", {}, {{}, {0U}, {}}, first}},
        {{kNss, uuid, "idx", {}, {{0U}, {}, {}}, first}},
    };

    // Equal recorded timestamps merge; legacy null timestamps use the fallback only when flushed.
    UnreplicatedWritesBlock noRep(_opCtx.get());
    ASSERT_OK(flushMultikeyPathInfo(_opCtx.get(), &_storage, metadata, first, later));
    const WorkerMultikeyPathInfo expected{
        {kNss, uuid, "idx", {}, {{0U}, {}, {}}, first},
        {kNss, uuid, "idx", {}, {{0U}, {0U}, {}}, first},
        {kNss, uuid, "idx", {}, {{}, {}, {0U}}, later},
    };
    ASSERT_EQ(_storage.writes(), expected);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}, {0U}, {0U}}));
}

TEST_F(PipelinedMultikeyPublishTest, SharedFlushSkipsEmptyMetadataAndStopsOnStorageError) {
    const auto uuid = createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1 << "b" << 1));
    const auto first = nextOpTime().getTimestamp();
    const auto later = nextOpTime().getTimestamp();
    size_t attempts = 0;
    _storage.beforeFlush = [&](OperationContext*, const MultikeyPathInfo&) {
        ++attempts;
        return Status(ErrorCodes::IndexNotFound, "injected multikey catalog failure");
    };

    UnreplicatedWritesBlock noRep(_opCtx.get());
    std::vector<WorkerMultikeyPathInfo> metadata(3);
    ASSERT_OK(flushMultikeyPathInfo(_opCtx.get(), &_storage, metadata, first, later));
    ASSERT_EQ(attempts, 0U);

    // A failure must be returned to the caller without attempting the next timestamp's write.
    metadata[0] = {{kNss, uuid, "idx", {}, {{0U}, {}}, first}};
    metadata[1] = {{kNss, uuid, "idx", {}, {{}, {0U}}, later}};
    ASSERT_EQ(flushMultikeyPathInfo(_opCtx.get(), &_storage, metadata, first, later),
              ErrorCodes::IndexNotFound);
    ASSERT_EQ(attempts, 1U);
    ASSERT_TRUE(_storage.writes().empty());
    assertIndexMultikey(_opCtx.get(), kNss, "idx", false, MultikeyPaths({{}, {}}));
}

TEST_F(PipelinedMultikeyPublishTest, FlushesWorkerResultsInTimestampOrderWithoutBackdatingPaths) {
    const auto uuid = createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1 << "b" << 1));
    // Worker slots are visited in the opposite order to these writes' timestamps.
    const auto first =
        insertOp(kNss, BSON("_id" << idRoutedTo(3) << "a" << BSON_ARRAY(1 << 2) << "b" << 1));
    const auto second =
        insertOp(kNss, BSON("_id" << idRoutedTo(0) << "a" << 1 << "b" << BSON_ARRAY(3 << 4)));
    applyThroughBuffer({first, second}, &_storage);

    const auto writes = _storage.writes();
    ASSERT_EQ(writes.size(), 2U);
    ASSERT_EQ(writes[0].earliestTimestamp, first.getTimestamp());
    ASSERT_EQ(writes[0].multikeyPaths, MultikeyPaths({{0U}, {}}));
    ASSERT_EQ(writes[1].earliestTimestamp, second.getTimestamp());
    ASSERT_EQ(writes[1].multikeyPaths, MultikeyPaths({{}, {0U}}));
    for (const auto& info : writes) {
        ASSERT_EQ(info.collectionUUID, uuid);
        ASSERT_EQ(info.indexName, "idx");
    }
    assertPublished(second);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}, {0U}}));
}

TEST_F(PipelinedMultikeyPublishTest, MergesSameTimestampPathsAndWildcardKeysAcrossWorkers) {
    // An applyOps larger than the limit must still publish as one batch at its single timestamp.
    setServerParameter("replBatchLimitOperations", 1);
    const auto uuid = createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1 << "b" << 1));
    const auto wildcardKey = BSON("$**" << 1);
    {
        UnreplicatedWritesBlock noRep(_opCtx.get());
        createIndex(_opCtx.get(),
                    kNss,
                    uuid,
                    BSON("v" << 2 << "name" << "wildcard" << "key" << wildcardKey));
    }
    const auto op = applyOpsInsertingOp(
        kNss,
        uuid,
        {BSON("_id" << idRoutedTo(0) << "a" << BSON_ARRAY(1 << 2) << "b" << 1),
         BSON("_id" << idRoutedTo(1) << "a" << 1 << "b" << BSON_ARRAY(3 << 4))});
    applyThroughBuffer({op}, &_storage);

    // One write per index at the applyOps timestamp must contain contributions from both workers.
    const auto writes = _storage.writes();
    ASSERT_EQ(writes.size(), 2U);
    for (const auto& info : writes) {
        ASSERT_EQ(info.collectionUUID, uuid);
        ASSERT_EQ(info.earliestTimestamp, op.getTimestamp());
        if (info.indexName == "idx") {
            ASSERT_EQ(info.multikeyPaths, MultikeyPaths({{0U}, {0U}}));
        } else {
            ASSERT_EQ(info.indexName, "wildcard");
            auto paths = set_multikey_metadata_oplog_helpers::extractFieldPathsFromMetadataKeys(
                info.multikeyMetadataKeys, WildcardAccessMethod::makeOrdering(wildcardKey));
            std::sort(paths.begin(), paths.end());
            ASSERT_EQ(paths, (std::vector<std::string>{"a", "b"}));
        }
    }
    assertPublished(op);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}, {0U}}));
    assertIndexMultikey(_opCtx.get(), kNss, "wildcard", true, {});
}

TEST_F(PipelinedMultikeyPublishTest, KeepsSameNamedIndexesInDifferentCollectionsSeparate) {
    const auto firstUuid = createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    const auto secondUuid = createCollectionWithIndex(_opCtx.get(), kOtherNss, BSON("a" << 1));
    const auto doc = BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2));
    const auto op =
        applyOpsOp({MutableOplogEntry::makeInsertOperation(kNss, firstUuid, doc, doc),
                    MutableOplogEntry::makeInsertOperation(kOtherNss, secondUuid, doc, doc)});
    applyThroughBuffer({op}, &_storage);

    const auto writes = _storage.writes();
    ASSERT_EQ(writes.size(), 2U);
    std::set<UUID> uuids;
    for (const auto& info : writes) {
        uuids.insert(info.collectionUUID);
        ASSERT_EQ(info.indexName, "idx");
        ASSERT_EQ(info.earliestTimestamp, op.getTimestamp());
    }
    ASSERT_EQ(uuids, (std::set<UUID>{firstUuid, secondUuid}));
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}}));
    assertIndexMultikey(_opCtx.get(), kOtherNss, "idx", true, MultikeyPaths({{0U}}));
}

TEST_F(PipelinedMultikeyPublishTest, EmptyWorkerMetadataAndZeroWorkerBatchesDoNotWriteCatalog) {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    setServerParameter("replBatchLimitOperations", 1);
    const auto scalar = insertOp(kNss, BSON("_id" << 0 << "a" << 1));
    const auto empty = applyOpsOp({});
    applyThroughBuffer({scalar, empty}, &_storage);

    ASSERT_TRUE(_storage.writes().empty());
    assertPublished(empty);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", false, MultikeyPaths({{}}));
}

TEST_F(PipelinedMultikeyPublishTest, FlushCompletesAboveStableBeforePublicationAndDrain) {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    const auto previous = nextOpTime();
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    replCoord->setMyLastAppliedOpTimeAndWallTimeForward({previous, Date_t::now()});
    serviceContext->getStorageEngine()->setStableTimestamp(previous.getTimestamp());
    const auto op = insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)));
    Notification<void> flushing;
    Notification<void> release;
    _storage.beforeFlush = [&](OperationContext* opCtx, const MultikeyPathInfo& info) {
        ASSERT_GT(info.earliestTimestamp, serviceContext->getStorageEngine()->getStableTimestamp());
        ASSERT_EQ(replCoord->getMyLastAppliedOpTime(), previous);
        ASSERT_FALSE(opCtx->writesAreReplicated());
        ASSERT_FALSE(opCtx->isEnforcingConstraints());
        ASSERT_FALSE(MultikeyPathTracker::get(opCtx).isTrackingMultikeyPathInfo());
        ASSERT_EQ(ExecutionAdmissionContext::get(opCtx).getPriority(),
                  AdmissionContext::Priority::kExempt);
        flushing.set();
        release.get();
        return Status::OK();
    };
    ON_BLOCK_EXIT([&] {
        if (!release) {
            release.set();
        }
        if (_finished) {
            finishApplier();
        }
        _storage.beforeFlush = {};
    });
    pushToBuffer({op});
    startApplier(&_storage);
    ASSERT_TRUE(flushing.waitFor(_opCtx.get(), Seconds(60)));
    {
        FailPointEnableBlock waiting("hangBeforePipelinedApplierIdleWait");
        shutdownApplier();
        waiting.wait();
        ASSERT_FALSE(_finished->isReady());
        ASSERT_EQ(replCoord->getMyLastAppliedOpTime(), previous);
        assertIndexMultikey(_opCtx.get(), kNss, "idx", false, MultikeyPaths({{}}));
    }
    release.set();
    finishApplier();

    ASSERT_EQ(_storage.writes().size(), 1U);
    assertPublished(op);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}}));
}

TEST_F(PipelinedMultikeyPublishTest, LaterCompletedBatchCannotFlushAheadOfEarlierBatch) {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1 << "b" << 1));
    setServerParameter("replBatchLimitOperations", 1);
    const auto heldId = idRoutedTo(0);
    const auto laterId = idRoutedTo(1);
    const auto markerId = idRoutedTo(1, laterId + 1);
    auto& held = watchWriteOf(heldId, true);
    auto& marker = watchWriteOf(markerId, false);
    const auto before = ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime();
    const auto first =
        insertOp(kNss, BSON("_id" << heldId << "a" << BSON_ARRAY(1 << 2) << "b" << 1));
    pushToBuffer({first});
    startApplier(&_storage);
    waitForGate(held);

    const auto later =
        insertOp(kNss, BSON("_id" << laterId << "a" << 1 << "b" << BSON_ARRAY(3 << 4)));
    const auto markerOp = insertOp(kNss, BSON("_id" << markerId << "a" << 1 << "b" << 1));
    pushToBuffer({later, markerOp});
    // The next slice on the same worker proves the later batch has reported completion.
    waitForGate(marker);
    ASSERT_TRUE(_storage.writes().empty());
    ASSERT_EQ(ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime(), before);
    held.release.set();
    finishApplier();

    const auto writes = _storage.writes();
    ASSERT_EQ(writes.size(), 2U);
    ASSERT_EQ(writes[0].earliestTimestamp, first.getTimestamp());
    ASSERT_EQ(writes[1].earliestTimestamp, later.getTimestamp());
    assertPublished(markerOp);
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}, {0U}}));
}

TEST_F(PipelinedMultikeyPublishTest, LegacyNullTimestampUsesFirstTimestampOfItsBatch) {
    const auto uuid = createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    const auto first = insertOp(kNss, BSON("_id" << idRoutedTo(0) << "a" << 1));
    const auto last = insertOp(kNss, BSON("_id" << idRoutedTo(1) << "a" << 1));
    // Model metadata returned by legacy prepared transaction application without a timestamp.
    _opObserver->onInsertsFn =
        [&](OperationContext* opCtx, const NamespaceString&, const std::vector<BSONObj>&) {
            MultikeyPathTracker::get(opCtx).addMultikeyPathInfo(
                {kNss, uuid, "idx", {}, {{0U}}, Timestamp()});
        };
    applyThroughBuffer({first, last}, &_storage);

    const auto writes = _storage.writes();
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes[0].earliestTimestamp, first.getTimestamp());
    assertPublished(last);
}

TEST_F(PipelinedMultikeyPublishTest, SerializedBatchFlushesBeforeFollowingDDL) {
    const auto nss = NamespaceString::kServerConfigurationNamespace;
    createCollectionWithIndex(_opCtx.get(), nss, BSON("a" << 1));
    const auto insert = insertOp(nss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)));
    ASSERT_TRUE(batchMustBeAppliedSerialized(
        OplogApplication::Mode::kSecondary, Timestamp() /* lastApplied */, {insert}));
    const auto drop = makeCommandOplogEntry(nextOpTime(),
                                            nss.getCommandNS(),
                                            BSON("drop" << nss.coll()),
                                            boost::none,
                                            getCollectionUUID(_opCtx.get(), nss));
    applyThroughBuffer({insert, drop}, &_storage);

    // The real catalog write must succeed before the serialized drop removes its collection.
    const auto writes = _storage.writes();
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes[0].earliestTimestamp, insert.getTimestamp());
    assertPublished(drop);
}

using PipelinedMultikeyPublishDeathTest = PipelinedMultikeyPublishTest;

DEATH_TEST_REGEX_F(PipelinedMultikeyPublishDeathTest,
                   SharedFlushRejectsTimestampBeforeBatch,
                   "Deferred multikey writes must belong to the batch") {
    std::vector<WorkerMultikeyPathInfo> metadata{
        {{kNss, UUID::gen(), "idx", {}, {{0U}}, Timestamp(2, 0)}},
    };
    ASSERT_OK(
        flushMultikeyPathInfo(_opCtx.get(), &_storage, metadata, Timestamp(3, 0), Timestamp(5, 0)));
}

DEATH_TEST_REGEX_F(PipelinedMultikeyPublishDeathTest,
                   SharedFlushRejectsTimestampAfterBatch,
                   "Deferred multikey writes must belong to the batch") {
    std::vector<WorkerMultikeyPathInfo> metadata{
        {{kNss, UUID::gen(), "idx", {}, {{0U}}, Timestamp(6, 0)}},
    };
    // A batch must not flush metadata belonging to a later write.
    ASSERT_OK(
        flushMultikeyPathInfo(_opCtx.get(), &_storage, metadata, Timestamp(3, 0), Timestamp(5, 0)));
}

DEATH_TEST_REGEX_F(PipelinedMultikeyPublishDeathTest,
                   PublishRejectsAlreadyPublishedTimestamp,
                   "Deferred multikey writes must commit above the published timestamp") {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    auto* replCoord = ReplicationCoordinator::get(serviceContext);

    // A first plain batch sets the dispatcher's baseline so the second batch is not rejected at
    // dispatch time once lastApplied is forced ahead of it. Wait for its publication: the applier
    // reads lastApplied asynchronously at startup, so bumping it earlier would race the dispatcher.
    const auto plain = insertOp(kNss, BSON("_id" << 0 << "a" << 1));
    pushToBuffer({plain});
    startApplier(&_storage);
    const auto deadline = Date_t::now() + Seconds(60);
    while (replCoord->getMyLastAppliedOpTime() != plain.getOpTime()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepFor(Milliseconds(10));
    }

    // A batch whose multikey writes are at or below lastApplied must not publish. Wait for the
    // batcher to pick the batch up before shutting down: a shutdown request sent before pickup
    // empties the batcher without applying the batch, and publication would never fail.
    replCoord->setMyLastAppliedOpTimeAndWallTimeForward(
        {OpTime(Timestamp(Seconds(1000), 0), 1LL), Date_t{}});
    pushToBuffer({insertOp(kNss, BSON("_id" << 1 << "a" << BSON_ARRAY(1 << 2)))});
    while (!_buffer.isEmpty()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepFor(Milliseconds(10));
    }
    finishApplier();
}

DEATH_TEST_REGEX_F(PipelinedMultikeyPublishDeathTest,
                   CatalogWriteFailurePreventsPublication,
                   "Pipelined oplog applier advancer failed") {
    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    const auto before = ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime();
    _storage.beforeFlush = [&](OperationContext*, const MultikeyPathInfo&) {
        ASSERT_EQ(ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime(), before);
        return Status(ErrorCodes::IndexNotFound, "injected multikey catalog failure");
    };
    applyThroughBuffer({insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)))}, &_storage);
}

// The dispatcher does not wait for a batch to finish: a batch pushed while a worker is still busy
// with the previous batch is dispatched and applied by the other workers.
TEST_F(PipelinedOplogApplierRunTest, DispatchesTheNextBatchWhileAnEarlierBatchIsStillApplying) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    const int heldId = idRoutedTo(0);
    const int laterId = idRoutedTo(1);
    auto& held = watchWriteOf(heldId, /*hold=*/true);
    auto& later = watchWriteOf(laterId, /*hold=*/false);

    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    const auto before = replCoord->getMyLastAppliedOpTimeAndWallTime();
    auto firstOp = insertOp(kNss, BSON("_id" << heldId));
    pushToBuffer({firstOp});
    startApplier();
    waitForGate(held);

    // Pushed after the applier started, while worker 0 is held mid-batch.
    auto laterOp = insertOp(kNss, BSON("_id" << laterId));
    pushToBuffer({laterOp});
    waitForGate(later);
    ASSERT_EQ(replCoord->getMyLastAppliedOpTimeAndWallTime(), before);

    // Draining must wait for the held worker to finish and its batch to be published. Both ops
    // are pipelined, so the first drain the fail point sees is the teardown drain, meaning the
    // dispatcher finished its run loop.
    {
        FailPointEnableBlock drainHang("hangBeforePipelinedApplierDrain");
        shutdownApplier();
        drainHang.wait();
    }
    // The drain is blocked waiting for the held worker's batch to be applied and published, so
    // shutdown cannot complete yet.
    ASSERT_FALSE(_finished->isReady());
    held.release.set();
    _finished->get();
    _finished.reset();

    assertPublished(laterOp);
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId), BSON("_id" << laterId)});
}

// Shutdown finishes queued work on a held worker before joining workers or stopping publication.
TEST_F(PipelinedOplogApplierRunTest, ShutdownAppliesAndPublishesQueuedWorkerItems) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 1);
    const int heldId = idRoutedTo(0);
    const int queuedId = idRoutedTo(0, heldId + 1);
    const int markerId = idRoutedTo(1);
    auto& held = watchWriteOf(heldId, /*hold=*/true);
    auto& queued = watchWriteOf(queuedId, /*hold=*/false);
    auto& marker = watchWriteOf(markerId, /*hold=*/false);
    const auto before = ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime();

    const auto firstOp = insertOp(kNss, BSON("_id" << heldId));
    pushToBuffer({firstOp});
    startApplier();
    waitForGate(held);
    const auto queuedOp = insertOp(kNss, BSON("_id" << queuedId));
    const auto markerOp = insertOp(kNss, BSON("_id" << markerId));
    pushToBuffer({queuedOp, markerOp});
    // The later worker's progress proves the dispatcher enqueued the held worker's next item.
    waitForGate(marker);
    {
        FailPointEnableBlock draining("hangBeforePipelinedApplierDrain");
        shutdownApplier();
        draining.wait();
        ASSERT_FALSE(_finished->isReady());
        ASSERT_FALSE(queued.reached);
        ASSERT_EQ(ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime(), before);
    }
    held.release.set();
    waitForGate(queued);
    _finished->get();
    _finished.reset();
    assertPublished(markerOp);
    assertCollectionContainsExactly(
        kNss, {BSON("_id" << heldId), BSON("_id" << queuedId), BSON("_id" << markerId)});
}

// Derived ops (from applyOps) live in the in-flight batch's backing memory (kept alive by
// PipelinedApplierBatchTracker until the batch is published). This holds a worker mid-batch, lets
// the dispatcher move past it, and verifies the derived ops are still applied correctly — their
// storage must outlive the dispatcher's move-on.
TEST_F(PipelinedOplogApplierRunTest, DerivedOpsRemainValidAfterTheDispatcherMovesOn) {
    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    // One entry per batch so the marker is dispatched strictly after the applyOps.
    setServerParameter("replBatchLimitOperations", 1);

    const int heldId = idRoutedTo(0);
    auto& held = watchWriteOf(heldId, /*hold=*/true);
    const int derivedId = idRoutedTo(0, heldId + 1);
    const int markerId = idRoutedTo(1, derivedId + 1);
    auto& marker = watchWriteOf(markerId, /*hold=*/false);

    pushToBuffer({insertOp(kNss, BSON("_id" << heldId))});
    startApplier();
    // Worker 0 is blocked after completing this write.
    waitForGate(held);

    // The derived op from the apply ops is also routed to worker 0, where it sits waiting in the
    // queue. The marker insert oplog entry is routed to worker 1.
    pushToBuffer({applyOpsInsertingOp(kNss, uuid, {BSON("_id" << derivedId)}),
                  insertOp(kNss, BSON("_id" << markerId))});
    // The marker oplog entry is completed by worker 1, while the derived op from the apply ops is
    // still blocked.
    waitForGate(marker);

    // Worker 0 is able to apply the derived insert.
    held.release.set();
    finishApplier();

    assertCollectionContainsExactly(
        kNss, {BSON("_id" << heldId), BSON("_id" << derivedId), BSON("_id" << markerId)});
}

using PipelinedOplogApplierRunDeathTest = PipelinedOplogApplierRunTest;

DEATH_TEST_REGEX_F(PipelinedOplogApplierRunDeathTest,
                   FassertsOnABatchThatIsNotAfterLastApplied,
                   "13322700.*does not follow the last dispatched op") {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto op = insertOp(kNss, BSON("_id" << 0));
    ReplicationCoordinator::get(serviceContext)
        ->setMyLastAppliedOpTimeAndWallTimeForward({op.getOpTime(), Date_t::now()});
    applyThroughBuffer({op});
}

// The bound is the last dispatched op, not lastApplied, which lags behind dispatch.
DEATH_TEST_REGEX_F(PipelinedOplogApplierRunDeathTest,
                   FassertsOnABatchThatPrecedesTheLastDispatchedOp,
                   "13322700.*does not follow the last dispatched op") {
    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 1);
    applyThroughBuffer(
        {makeInsertDocumentOplogEntry(OpTime(Timestamp(100, 0), 1), kNss, BSON("_id" << 0)),
         makeInsertDocumentOplogEntry(OpTime(Timestamp(50, 0), 1), kNss, BSON("_id" << 1))});
}

DEATH_TEST_REGEX_F(PipelinedOplogApplierRunDeathTest,
                   FassertsOnABatchThatRepeatsTheLastDispatchedOpTime,
                   "13322700.*does not follow the last dispatched op") {
    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 1);
    applyThroughBuffer(
        {makeInsertDocumentOplogEntry(OpTime(Timestamp(100, 0), 1), kNss, BSON("_id" << 0)),
         makeInsertDocumentOplogEntry(OpTime(Timestamp(100, 0), 1), kNss, BSON("_id" << 1))});
}

DEATH_TEST_REGEX_F(PipelinedOplogApplierRunDeathTest,
                   FassertsWhenABatchCannotBeDispatched,
                   "13322701.*failed to dispatch a batch") {
    // A non-transactional applyOps whose inner op cannot be extracted.
    applyThroughBuffer(
        {makeCommandOplogEntry(nextOpTime(),
                               NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                               BSON("applyOps" << BSON_ARRAY(BSONObj())))});
}

TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesASingleSerializedBatch) {
    auto createOp = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kNss);

    applyThroughBuffer({createOp});

    ASSERT_TRUE(collectionExists(_opCtx.get(), kNss));
    assertPublished(createOp);
}

// Each create arrives from the batcher as its own serialized batch.
TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesSeveralSerializedBatches) {
    const auto nssA = NamespaceString::createNamespaceString_forTest("test.poa_serialized_a");
    const auto nssB = NamespaceString::createNamespaceString_forTest("test.poa_serialized_b");
    const auto nssC = NamespaceString::createNamespaceString_forTest("test.poa_serialized_c");
    auto createA = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nssA);
    auto createB = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nssB);
    auto createC = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nssC);

    applyThroughBuffer({createA, createB, createC});

    ASSERT_TRUE(collectionExists(_opCtx.get(), nssA));
    ASSERT_TRUE(collectionExists(_opCtx.get(), nssB));
    ASSERT_TRUE(collectionExists(_opCtx.get(), nssC));
    assertPublished(createC);
}

// Serialized batches share the buffer with pipelined batches without losing or reordering
// anything: the batcher splits this push into a pipelined batch, the serialized createCollection
// batch, and another pipelined batch. The serialized batch drains everything in flight, is
// dispatched, and drains again (including publication) before the following pipelined batch is
// dispatched, so the following ops (which target the newly-created collection) apply after it.
// The final lastApplied is the last op in the buffer.
TEST_F(PipelinedOplogApplierRunTest, AppliesPipelinedBatchesBeforeAndAfterASerializedBatch) {
    createCollectionWithUuid(_opCtx.get(), kNss);

    // Two inserts into a pre-existing collection, a createCollection serialized batch, then two
    // inserts into the newly-created collection.
    auto ins0 = insertOp(kNss, BSON("_id" << 0));
    auto ins1 = insertOp(kNss, BSON("_id" << 1));
    auto createOther = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kOtherNss);
    auto ins2 = insertOp(kOtherNss, BSON("_id" << 100));
    auto ins3 = insertOp(kOtherNss, BSON("_id" << 101));

    applyThroughBuffer({ins0, ins1, createOther, ins2, ins3});

    ASSERT_TRUE(collectionExists(_opCtx.get(), kOtherNss));
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
    assertCollectionContainsExactly(kOtherNss, {BSON("_id" << 100), BSON("_id" << 101)});
    assertPublished(ins3);
}

// Push a serialized op to the buffer while an applier worker is paused on a pipelined batch.
// The dispatcher must finish the drain before the serialized batch — everything in flight
// applied and published — before dispatching the serialized batch, so the serialized op is not
// applied and lastApplied does not advance until the worker is unpaused.
TEST_F(PipelinedOplogApplierRunTest, WaitsForInflightPipelinedBatchToDrainBeforeASerializedBatch) {
    createCollectionWithUuid(_opCtx.get(), kNss);

    // Force one op per batch so the serialized op arrives strictly after the held insert.
    setServerParameter("replBatchLimitOperations", 1);

    // `true` when a worker has started applying the serialized op.
    WaitableAtomic<bool> createCalled{false};
    _opObserver->onCreateCollectionFn =
        [&](auto*, const auto&, const auto&, const auto&, const auto&, auto) {
            createCalled.store(true);
            createCalled.notifyAll();
        };

    // Get _id to pause worker on.
    const int heldId = idRoutedTo(0);
    auto& held = watchWriteOf(heldId, true /* hold */);

    // Push operation that worker will get stuck on.
    pushToBuffer({insertOp(kNss, BSON("_id" << heldId))});
    startApplier();
    waitForGate(held);

    // Push a serialized op while the worker is paused.
    // The dispatcher must drain first, so the observer must not fire yet.
    auto createOther = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kOtherNss);
    pushToBuffer({createOther});

    // Give the dispatcher a chance to move; we should still be stuck waiting for the drain, and
    // draining is stuck waiting for the worker to apply.
    ASSERT_EQ(createCalled.waitFor(false, Milliseconds(500)), boost::none);
    ASSERT_FALSE(collectionExists(_opCtx.get(), kOtherNss));

    // Release the held worker; the pipelined batch drains, and only then is the serialized op
    // dispatched and applied.
    held.release.set();
    ASSERT_TRUE(createCalled.waitFor(false, Seconds(60)));
    finishApplier();

    // Ensure that the serialized op was successfully applied.
    ASSERT_TRUE(collectionExists(_opCtx.get(), kOtherNss));
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId)});
    assertPublished(createOther);
}

// Drop/recreate must wait for prior publication even when the old write has released all locks.
TEST_F(PipelinedOplogApplierRunTest, CollectionRecreationWaitsForPriorPublication) {
    const auto oldUuid = [&] {
        // Catalog setup must not be timestamped ahead of the synthetic oplog entries.
        UnreplicatedWritesBlock noRep(_opCtx.get());
        return createCollectionWithUuid(_opCtx.get(), kNss);
    }();
    const auto newUuid = UUID::gen();
    setServerParameter("replBatchLimitOperations", 1);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    const auto before = replCoord->getMyLastAppliedOpTimeAndWallTime();
    const auto oldWrite = makeInsertOplogEntry(nextOpTime(), kNss, oldUuid, BSON("_id" << 0));
    const auto drop = makeCommandOplogEntry(
        nextOpTime(), kNss.getCommandNS(), BSON("drop" << kNss.coll()), boost::none, oldUuid);
    const auto recreate = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kNss, newUuid);
    const auto newWrite = makeInsertOplogEntry(nextOpTime(), kNss, newUuid, BSON("_id" << 1));

    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({oldWrite});
        startApplier();
        publishing.wait();
        assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});

        {
            FailPointEnableBlock beforeWait("hangBeforePipelinedApplierIdleWait");
            pushToBuffer({drop, recreate, newWrite});
            beforeWait.wait();

            // A missing leading drain would reach this wait only after dropping the collection.
            ASSERT_TRUE(collectionExists(_opCtx.get(), kNss));
            ASSERT_EQ(getCollectionUUID(_opCtx.get(), kNss), oldUuid);
            ASSERT_EQ(replCoord->getMyLastAppliedOpTimeAndWallTime(), before);
        }
    }
    finishApplier();

    ASSERT_EQ(getCollectionUUID(_opCtx.get(), kNss), newUuid);
    assertCollectionContainsExactly(kNss, {BSON("_id" << 1)});
    assertPublished(newWrite);
}

// The drain after a serialized batch: the next pipelined batch must not be dispatched until the
// serialized batch has been applied and published. Hold the worker applying a serialized
// createCollection, then push a pipelined batch targeting the collection it creates: its ops
// must not be applied until the create finishes.
TEST_F(PipelinedOplogApplierRunTest, WaitsForASerializedBatchToDrainBeforeDispatchingTheNextBatch) {
    createCollectionWithUuid(_opCtx.get(), kNss);

    // The worker applying the serialized create marks this gate and blocks on it until released.
    // The gate's _id never matches a written document, so only the observer reaches it; holding
    // here keeps teardown's gate release as the safety net if the test fails early.
    const int kCreateGateId = -1;
    auto& createGate = watchWriteOf(kCreateGateId, true /* hold */);
    _opObserver->onCreateCollectionFn =
        [&](auto*, const auto&, const auto&, const auto&, const auto&, auto) {
            createGate.reached.set();
            createGate.release.get();
        };

    // Gate (no hold) to learn when the insert following the create is applied.
    auto& insGate = watchWriteOf(100, false /* hold */);

    auto createOther = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kOtherNss);
    auto ins100 = insertOp(kOtherNss, BSON("_id" << 100));
    auto ins101 = insertOp(kOtherNss, BSON("_id" << 101));

    pushToBuffer({createOther});
    startApplier();

    // The serialized create batch is dispatched and a worker is stuck in the observer.
    waitForGate(createGate);

    // A pipelined batch targeting the collection the create is still building. The dispatcher
    // must stay in the drain that follows the serialized batch, so these must not be applied yet.
    pushToBuffer({ins100, ins101});
    ASSERT_FALSE(insGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));
    ASSERT_TRUE(writesTo(kOtherNss).empty());

    // Release the create; the drain completes and only then is the pipelined batch applied.
    createGate.release.set();
    waitForGate(insGate);
    finishApplier();

    ASSERT_TRUE(collectionExists(_opCtx.get(), kOtherNss));
    assertCollectionContainsExactly(kOtherNss, {BSON("_id" << 100), BSON("_id" << 101)});
    assertPublished(ins101);
}

// The drain after a serialized batch waits for publication, not just worker application: the
// serialized batch may be applied and popped from the batch tracker while lastApplied has not
// advanced, and the next pipelined batch must still wait for publication to complete.
TEST_F(PipelinedOplogApplierRunTest,
       WaitsForASerializedBatchPublicationBeforeDispatchingTheNextBatch) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);

    // `true` once a worker has applied the serialized create.
    WaitableAtomic<bool> createCalled{false};
    _opObserver->onCreateCollectionFn =
        [&](auto*, const auto&, const auto&, const auto&, const auto&, auto) {
            createCalled.store(true);
            createCalled.notifyAll();
        };

    // Gate (no hold) to learn when the insert following the create is applied.
    auto& insGate = watchWriteOf(100, false /* hold */);

    auto createOther = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kOtherNss);
    auto ins100 = insertOp(kOtherNss, BSON("_id" << 100));
    auto ins101 = insertOp(kOtherNss, BSON("_id" << 101));

    {
        // Hold the advancer after it pops the serialized batch, before it updates lastApplied.
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({createOther});
        startApplier();
        publishing.wait();

        // The create is applied and the workers are idle, but lastApplied has not reached it.
        ASSERT_TRUE(createCalled.waitFor(false, Seconds(60)));
        ASSERT_TRUE(collectionExists(_opCtx.get(), kOtherNss));
        ASSERT_LT(replCoord->getMyLastAppliedOpTime(), createOther.getOpTime());

        // The following pipelined batch must not be dispatched until publication completes.
        pushToBuffer({ins100, ins101});
        ASSERT_FALSE(insGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));
        ASSERT_TRUE(writesTo(kOtherNss).empty());

        // Leaving this scope releases publication; the drain completes and the batch applies.
    }
    waitForGate(insGate);
    finishApplier();

    assertCollectionContainsExactly(kOtherNss, {BSON("_id" << 100), BSON("_id" << 101)});
    assertPublished(ins101);
}

// Any error from a serialized op is unrecoverable: the serialized op is dispatched
// to a worker like any other op, so the worker fasserts with the worker-application fatal
// code (13322100) rather than silently skipping the op.
DEATH_TEST_REGEX_F(PipelinedOplogApplierRunDeathTest,
                   FassertsWhenSerializedOpFailsFatally,
                   "13322100.*failed to apply a work item") {
    _opObserver->onCreateCollectionFn =
        [](auto*, const auto&, const auto&, const auto&, const auto&, auto) {
            uasserted(ErrorCodes::OperationFailed,
                      "injected unrecoverable failure during serialized op");
        };
    applyThroughBuffer({makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kNss)});
}

DEATH_TEST_REGEX_F(PipelinedOplogApplierRunDeathTest,
                   FassertsWhenSerializedOpIsInterruptedAtShutdown,
                   "13322100.*injected shutdown during serialized op") {
    _opObserver->onCreateCollectionFn =
        [](auto*, const auto&, const auto&, const auto&, const auto&, auto) {
            uasserted(ErrorCodes::InterruptedAtShutdown, "injected shutdown during serialized op");
        };
    applyThroughBuffer({makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kNss)});
}

// A batch led by the new-primary noop — the batcher starts a new batch at the noop, so it shares
// a batch only with the ops that follow it.
TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesABatchLedByANewPrimaryNoop) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto noop = makeOplogEntry(nextOpTime(),
                               OpTypeEnum::kNoop,
                               kNss,
                               boost::none /* uuid */,
                               BSON(kNewPrimaryMsgField << kNewPrimaryMsg));
    auto ins0 = insertOp(kNss, BSON("_id" << 0));
    auto ins1 = insertOp(kNss, BSON("_id" << 1));

    applyThroughBuffer({noop, ins0, ins1});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
    assertPublished(ins1);
}

// An unprepared transaction with two inserts in a single applyOps entry. config.transactions
// should have been updated.
TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesAnUnpreparedTransactionCommitBatch) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    // A single-entry transaction committing two inserts, with a CRUD neighbor in the batch.
    auto commit = singleEntryTxnCommitOp(
        {innerInsertOp(kNss, uuid, 0), innerInsertOp(kNss, uuid, 1)}, sessionInfo);
    auto neighbor = insertOp(kNss, BSON("_id" << 2));

    applyThroughBuffer({commit, neighbor});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(neighbor);
}

// A single-statement retryable write touches config.transactions.
TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesADirectlyLoggedRetryableWrite) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto retryable = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        nextOpTime(),
        kNss,
        uuid,
        BSON("_id" << 0),
        *sessionInfo.getSessionId(),
        *sessionInfo.getTxnNumber(),
        {0} /* stmtIds */,
        OpTime() /* prevWriteOpTimeInTransaction: first write of this session */);
    auto neighbor = insertOp(kNss, BSON("_id" << 1));

    applyThroughBuffer({retryable, neighbor});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
    assertTxnTable(sessionInfo, retryable);
    assertPublished(neighbor);
}

// A single-statement retryable within an applyOps updates config.transactions.
TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesARetryableWriteBatch) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto retryable = retryableWriteOp({innerInsertOp(kNss, uuid, 0)}, sessionInfo);
    auto neighbor = insertOp(kNss, BSON("_id" << 1));

    applyThroughBuffer({retryable, neighbor});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
    assertTxnTable(sessionInfo, retryable);
    assertPublished(neighbor);
}

// Two transactions on one session committing in the same batch both apply in that batch; the
// session record ends at the later transaction, committed at its optime.
TEST_F(PipelinedOplogApplierRunTest, AppliesTwoUnpreparedTransactionCommitsInOneBatch) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto commit1 = singleEntryTxnCommitOp({innerInsertOp(kNss, uuid, 0)}, sessionInfo);
    sessionInfo.setTxnNumber(2);
    auto commit2 = singleEntryTxnCommitOp({innerInsertOp(kNss, uuid, 1)}, sessionInfo);

    applyThroughBuffer({commit1, commit2});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
    assertTxnTable(sessionInfo, commit2, DurableTxnStateEnum::kCommitted);
    assertPublished(commit2);
}

// Two transactions on one session in consecutive batches: both derived session updates route to
// the same worker by hash of the session id, so the record ends at the later transaction however
// the batches pipeline.
TEST_F(PipelinedOplogApplierRunTest, AppliesConsecutiveTransactionCommitsOnOneSession) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto commit1 = singleEntryTxnCommitOp({innerInsertOp(kNss, uuid, 0)}, sessionInfo);
    applyThroughBuffer({commit1});
    assertTxnTable(sessionInfo, commit1, DurableTxnStateEnum::kCommitted);
    assertPublished(commit1);

    sessionInfo.setTxnNumber(2);
    auto commit2 = singleEntryTxnCommitOp({innerInsertOp(kNss, uuid, 1)}, sessionInfo);
    applyThroughBuffer({commit2});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
    assertTxnTable(sessionInfo, commit2, DurableTxnStateEnum::kCommitted);
    assertPublished(commit2);
}

// A large unprepared transaction with partial oplog entries forming an oplog chain.
// Tests that config.transactions is updated correctly and that the pipelined applier reassembles
// the chain by fetching the partial entries from the local oplog when the terminal entry is
// applied.
TEST_F(PipelinedOplogApplierRunTest, ReassemblesALargeUnpreparedTransactionFromTheOplog) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    // A transaction of three inserts: two in partial entries, the last in the terminal commit.
    auto partial1 = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPartial);
    auto partial2 = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 1)}, sessionInfo, partial1.getOpTime(), ApplyOpsType::kPartial);
    auto terminal = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 2)}, sessionInfo, partial2.getOpTime(), ApplyOpsType::kTerminal);

    // The partial entries apply no data and leave the session record in-progress at the first
    // partial's optime, with that optime as the record's start optime.
    applyThroughBuffer({partial1, partial2});
    assertCollectionContainsExactly(kNss, {});
    assertTxnTable(sessionInfo, partial1, DurableTxnStateEnum::kInProgress, partial1.getOpTime());
    assertPublished(partial2);

    // The terminal entry arrives in its own serialized batch and reassembles the chain by
    // re-reading the partials from the local oplog. The pipelined applier does not itself
    // persist fetched entries, so simulate the fetch path's oplog writes here.
    writeToOplog(partial1);
    writeToOplog(partial2);
    applyThroughBuffer({terminal});

    // The whole chain applied at the commit, with the session record committed at the terminal
    // entry's optime.
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)});
    assertTxnTable(sessionInfo, terminal, DurableTxnStateEnum::kCommitted);
    assertPublished(terminal);
}

TEST_F(PipelinedOplogApplierRunTest, SplitCommitAfterGrowthOrdersLaterWrites) {
    resolvePreparedTransactionAcrossResize(3, 4, true, false);
}

TEST_F(PipelinedOplogApplierRunTest, SplitAbortAfterGrowthOrdersLaterWrites) {
    resolvePreparedTransactionAcrossResize(3, 4, false, false);
}

TEST_F(PipelinedOplogApplierRunTest, SplitCommitAfterNonDivisorShrinkOrdersLaterWrites) {
    resolvePreparedTransactionAcrossResize(4, 3, true, false);
}

TEST_F(PipelinedOplogApplierRunTest, SplitAbortAfterNonDivisorShrinkOrdersLaterWrites) {
    resolvePreparedTransactionAcrossResize(4, 3, false, false);
}

TEST_F(PipelinedOplogApplierRunTest, GrowthAtSplitCommitDispatchOrdersLaterWrites) {
    resolvePreparedTransactionAcrossResize(3, 4, true, true);
}

TEST_F(PipelinedOplogApplierRunTest, ShrinkAtSplitAbortDispatchOrdersLaterWrites) {
    resolvePreparedTransactionAcrossResize(4, 3, false, true);
}

TEST_F(PipelinedOplogApplierRunTest,
       ParameterChangeDuringResolutionDoesNotChangeCurrentBatchRouting) {
    const auto uuid = createTxnCollections();
    const auto session = makeSessionInfo(1);
    const auto id = idRoutedTo(3);
    const auto prepare =
        txnApplyOpsOp({innerInsertOp(kNss, uuid, id)}, session, OpTime(), ApplyOpsType::kPrepare);
    pushToBuffer({prepare});
    startApplier();
    ON_BLOCK_EXIT([&] { releaseGatesAndShutdownApplier(); });
    waitForPublication(prepare);
    setServerParameter("replWriterThreadCount", 3);
    const auto commit = commitPreparedTxnOp(session, prepare.getOpTime());
    const auto update = updateOp(kNss, BSON("_id" << id), BSON("v" << 1));
    {
        FailPointEnableBlock resized("hangBeforePipelinedApplierSerializedBatchDrain");
        pushToBuffer({commit});
        resized.wait();
        setServerParameter("replWriterThreadCount", 4);
        {
            const auto splits = ReplicationCoordinator::get(serviceContext)
                                    ->getSplitPrepareSessionManager()
                                    ->getSplitSessions_forTest(*session.getSessionId(), 1);
            ASSERT_TRUE(splits);
            ASSERT_EQ(splits->front().requesterId, 3U);
        }
    }
    waitForPublication(commit);
    pushToBuffer({update});
    waitForPublication(update);
    finishApplier();
    assertCollectionContainsExactly(kNss, {BSON("_id" << id << "v" << 1)});
    ASSERT_EQ(writesTo(kNss).back().workerIdx, 3U);
    const auto sessionWrites = writesTo(NamespaceString::kSessionTransactionsTableNamespace);
    ASSERT_LT(sessionWrites.back().workerIdx, 3U);
    assertPublished(update);
}

TEST_F(PipelinedOplogApplierRunTest, SplitPreparedByAnEarlierApplierResolvesSerialized) {
    const auto uuid = createTxnCollections();
    const auto session = makeSessionInfo(1);
    const auto prepare =
        txnApplyOpsOp({innerInsertOp(kNss, uuid, 0)}, session, OpTime(), ApplyOpsType::kPrepare);
    applyThroughBuffer({prepare});
    const auto commit = commitPreparedTxnOp(session, prepare.getOpTime());
    {
        FailPointEnableBlock drain("hangBeforePipelinedApplierSerializedBatchDrain");
        pushToBuffer({commit});
        startApplier();
        drain.wait();
    }
    waitForPublication(commit);
    finishApplier();
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
    assertPublished(commit);
}

TEST_F(PipelinedOplogApplierRunTest, RepeatedResizesRetainAllUnresolvedSplits) {
    const auto uuid = createTxnCollections();
    createCollectionWithUuid(_opCtx.get(), kOtherNss);
    const auto firstSession = makeSessionInfo(1);
    const auto secondSession = makeSessionInfo(1);
    const auto firstPrepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, firstSession, OpTime(), ApplyOpsType::kPrepare);
    pushToBuffer({firstPrepare});
    startApplier();
    ON_BLOCK_EXIT([&] { releaseGatesAndShutdownApplier(); });
    waitForPublication(firstPrepare);
    setServerParameter("replWriterThreadCount", 3);
    const auto secondPrepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 1)}, secondSession, OpTime(), ApplyOpsType::kPrepare);
    pushToBuffer({secondPrepare});
    waitForPublication(secondPrepare);
    setServerParameter("replWriterThreadCount", 4);
    const auto marker = insertOp(kOtherNss, BSON("_id" << 0));
    pushToBuffer({marker});
    waitForPublication(marker);
    // Both transactions keep their original splits when the worker count changes again.
    const auto firstCommit = commitPreparedTxnOp(firstSession, firstPrepare.getOpTime());
    const auto secondAbort = abortPreparedTxnOp(secondSession, secondPrepare.getOpTime());
    {
        FailPointEnableBlock drain("hangBeforePipelinedApplierSerializedBatchDrain");
        pushToBuffer({firstCommit, secondAbort});
        drain.wait();
    }
    waitForPublication(secondAbort);
    finishApplier();
    auto* manager = ReplicationCoordinator::get(serviceContext)->getSplitPrepareSessionManager();
    ASSERT_FALSE(manager->isSessionSplit(*firstSession.getSessionId(), 1));
    ASSERT_FALSE(manager->isSessionSplit(*secondSession.getSessionId(), 1));
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
    assertTxnTable(firstSession, firstCommit, DurableTxnStateEnum::kCommitted);
    assertTxnTable(secondSession, secondAbort, DurableTxnStateEnum::kAborted);
    assertPublished(secondAbort);
}

// A single-entry prepared transaction: the prepare applies the inner write inside an open
// prepared storage transaction on the session (invisible to committed readers), and the commit
// resolves it. The transaction's writes are prepared across split sessions that the
// commit resolves and releases.
TEST_F(PipelinedOplogApplierRunTest, AppliesSingleEntryPreparedTransactionAndCommits) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());

    applyThroughBuffer({prepare});
    // The prepared write is invisible to a committed read while the transaction is open.
    ASSERT_EQ(readAllDocsWhileTransactionOpen(kNss).size(), 0U);
    assertTxnTable(sessionInfo, prepare, DurableTxnStateEnum::kPrepared, prepare.getOpTime());
    assertPublished(prepare);

    applyThroughBuffer({commit});
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(commit);
}

TEST_F(PipelinedOplogApplierRunTest, PreparedTransactionAppliesSizeMetadataToTopLevelParticipant) {
    unittest::ServerParameterGuard fastCountFlag{"featureFlagReplicatedFastCount", true};
    auto uuid1 = createTxnCollections();
    auto uuid2 = createCollectionWithUuid(_opCtx.get(), kOtherNss);

    constexpr int32_t kSz1 = 16;
    constexpr int32_t kSz2 = 24;
    constexpr int32_t kSz3 = 32;
    constexpr CollectionHash kHash1{0x1111222233334444ULL};
    constexpr CollectionHash kHash2{0x0102030405060708ULL};

    SingleOpSizeMetadata meta1;
    meta1.setSz(kSz1);
    meta1.setH(kHash1);
    SingleOpSizeMetadata meta2;
    meta2.setSz(kSz2);
    meta2.setH(kHash2);
    SingleOpSizeMetadata meta3;
    meta3.setSz(kSz3);

    auto op1 = innerInsertOp(kNss, uuid1, 0);
    op1.setSizeMetadata(OplogEntrySizeMetadata{meta1});
    auto op2 = innerInsertOp(kNss, uuid1, 1);
    op2.setSizeMetadata(OplogEntrySizeMetadata{meta2});
    auto op3 = innerInsertOp(kOtherNss, uuid2, 2);
    op3.setSizeMetadata(OplogEntrySizeMetadata{meta3});

    auto sessionInfo = makeSessionInfo(1);
    auto prepare = txnApplyOpsOp({std::move(op1), std::move(op2), std::move(op3)},
                                 sessionInfo,
                                 OpTime(),
                                 ApplyOpsType::kPrepare);

    applyThroughBuffer({prepare});
    assertPublished(prepare);

    {
        auto newClient = serviceContext->getService()->makeClient("verifyPreparedSizeMetadata");
        AlternativeClientRegion acr(newClient);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();

        opCtx->setLogicalSessionId(*sessionInfo.getSessionId());
        opCtx->setTxnNumber(*sessionInfo.getTxnNumber());
        opCtx->setInMultiDocumentTransaction();

        auto ocs = MongoDSessionCatalog::get(opCtx)->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);
        txnParticipant.beginOrContinue(opCtx,
                                       {*sessionInfo.getTxnNumber()},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kContinue);
        const auto preparedSizeMetadata = txnParticipant.getPreparedSizeMetadata();
        ASSERT_TRUE(preparedSizeMetadata.has_value());
        ASSERT_EQ(2U, preparedSizeMetadata->size());

        std::unordered_map<UUID, const MultiOpSizeMetadata*, UUID::Hash> byUuid;
        for (const auto& entry : *preparedSizeMetadata) {
            byUuid[entry.getUuid()] = &entry;
        }
        ASSERT_EQ(1U, byUuid.count(uuid1));
        EXPECT_EQ(kSz1 + kSz2, byUuid[uuid1]->getSz());
        EXPECT_EQ(2, byUuid[uuid1]->getCt());
        EXPECT_EQ(kHash1 ^ kHash2, byUuid[uuid1]->getH());

        ASSERT_EQ(1U, byUuid.count(uuid2));
        EXPECT_EQ(kSz3, byUuid[uuid2]->getSz());
        EXPECT_EQ(1, byUuid[uuid2]->getCt());
        EXPECT_FALSE(byUuid[uuid2]->getH().has_value());
    }
}

// A large prepared transaction with partial oplog entries forming an oplog chain: the prepare
// reassembles the chain by re-reading the partial entries from the local oplog, applies the whole
// transaction as one prepared storage transaction, and the commit makes it visible.
TEST_F(PipelinedOplogApplierRunTest, ReassemblesALargePreparedTransactionFromTheOplog) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    // A transaction of three inserts: two in partial entries, the last in the prepare entry.
    auto partial1 = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPartial);
    auto partial2 = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 1)}, sessionInfo, partial1.getOpTime(), ApplyOpsType::kPartial);
    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 2)}, sessionInfo, partial2.getOpTime(), ApplyOpsType::kPrepare);

    applyThroughBuffer({partial1, partial2});
    assertCollectionContainsExactly(kNss, {});
    assertTxnTable(sessionInfo, partial1, DurableTxnStateEnum::kInProgress, partial1.getOpTime());
    assertPublished(partial2);

    // The prepare arrives in its own serialized batch and reassembles the chain by re-reading the
    // partials from the local oplog. The pipelined applier does not itself persist fetched
    // entries, so simulate the fetch path's oplog writes here.
    writeToOplog(partial1);
    writeToOplog(partial2);
    applyThroughBuffer({prepare});

    // The whole chain applied inside the open prepared transaction: nothing is visible to
    // committed readers yet.
    ASSERT_EQ(readAllDocsWhileTransactionOpen(kNss).size(), 0U);
    assertTxnTable(sessionInfo, prepare, DurableTxnStateEnum::kPrepared, partial1.getOpTime());
    assertPublished(prepare);

    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    applyThroughBuffer({commit});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(commit);
}

// An aborted prepared transaction: the prepare leaves the write invisible and the abort rolls the
// open transaction back.
TEST_F(PipelinedOplogApplierRunTest, AppliesSingleEntryPreparedTransactionAndAborts) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    auto abort = abortPreparedTxnOp(sessionInfo, prepare.getOpTime());

    applyThroughBuffer({prepare});
    assertTxnTable(sessionInfo, prepare, DurableTxnStateEnum::kPrepared, prepare.getOpTime());

    applyThroughBuffer({abort});
    assertCollectionContainsExactly(kNss, {});
    assertTxnTable(sessionInfo, abort, DurableTxnStateEnum::kAborted);
    assertPublished(abort);
}

// An empty (read-only) prepared transaction: the prepare applies no writes but still prepares the
// session's transaction, and the commit resolves it.
TEST_F(PipelinedOplogApplierRunTest, AppliesAnEmptyPreparedTransactionAndCommits) {
    createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto prepare = txnApplyOpsOp({}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());

    applyThroughBuffer({prepare});
    assertTxnTable(sessionInfo, prepare, DurableTxnStateEnum::kPrepared, prepare.getOpTime());

    applyThroughBuffer({commit});
    assertCollectionContainsExactly(kNss, {});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(commit);
}

// Between a prepare and its commit, the applier keeps dispatching other work: the open prepared
// transaction holds no pipeline barrier, and its split sessions are released once the
// commit's batch is applied.
TEST_F(PipelinedOplogApplierRunTest, KeepsDispatchingWhileAPreparedTransactionIsOpen) {
    createCollectionWithUuid(_opCtx.get(), kOtherNss);
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);

    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    // Built in push order: the other insert is applied while the transaction is open, before the
    // commit resolves it.
    auto otherInsert = insertOp(kOtherNss, BSON("_id" << 7));
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());

    pushToBuffer({prepare});
    startApplier();
    const auto deadline = Date_t::now() + Seconds(60);
    while (replCoord->getMyLastAppliedOpTime() < prepare.getOpTime()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepmillis(1);
    }

    // The prepare published with its split sessions tracked by the split-session manager.
    auto* splitSessManager = replCoord->getSplitPrepareSessionManager();
    ASSERT_TRUE(
        splitSessManager->isSessionSplit(*sessionInfo.getSessionId(), *sessionInfo.getTxnNumber()));

    // Normal dispatch continues while the transaction is open.
    pushToBuffer({otherInsert});
    while (replCoord->getMyLastAppliedOpTime() < otherInsert.getOpTime()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepmillis(1);
    }
    assertCollectionContainsExactly(kOtherNss, {BSON("_id" << 7)});

    pushToBuffer({commit});
    // Wait for the commit to be applied before shutting down: the batcher may otherwise drop the
    // still-pending batch at shutdown.
    while (replCoord->getMyLastAppliedOpTime() < commit.getOpTime()) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepmillis(1);
    }
    finishApplier();

    // The commit resolved the split sessions and released them for reuse.
    ASSERT_FALSE(
        splitSessManager->isSessionSplit(*sessionInfo.getSessionId(), *sessionInfo.getTxnNumber()));
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(commit);
}

TEST_F(PipelinedOplogApplierRunTest, SplitPreparePipelinesWhileAWorkerIsHeld) {
    auto uuid = createTxnCollections();
    setServerParameter("replBatchLimitOperations", 1);
    auto sessionInfo = makeSessionInfo(1);
    const auto heldId = idRoutedTo(0);
    const auto freeId = idRoutedTo(1, heldId + 1);
    const auto laterId = idRoutedTo(2, freeId + 1);
    auto& held = watchWriteOf(heldId, true);
    auto& free = watchWriteOf(freeId, false);
    auto& later = watchWriteOf(laterId, false);
    auto prepare =
        txnApplyOpsOp({innerInsertOp(kNss, uuid, heldId), innerInsertOp(kNss, uuid, freeId)},
                      sessionInfo,
                      OpTime(),
                      ApplyOpsType::kPrepare);
    auto laterInsert = insertOp(kNss, BSON("_id" << laterId));
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    auto* replCoord = ReplicationCoordinator::get(serviceContext);

    pushToBuffer({prepare});
    startApplier();
    waitForGate(held);
    waitForGate(free);
    pushToBuffer({laterInsert, commit});
    waitForGate(later);
    waitForVisibleDocumentWhileTransactionOpen(laterId);
    auto writes = writesTo(kNss);
    ASSERT_EQ(writes.size(), 3U);
    ASSERT_NE(writes[0].workerIdx, writes[1].workerIdx);
    ASSERT_NE(writes[0].workerIdx, writes[2].workerIdx);
    ASSERT_NE(writes[1].workerIdx, writes[2].workerIdx);
    {
        auto splits = replCoord->getSplitPrepareSessionManager()->getSplitSessions_forTest(
            *sessionInfo.getSessionId(), *sessionInfo.getTxnNumber());
        ASSERT_TRUE(splits);
        ASSERT_EQ(splits->size(), 2U);
    }
    ASSERT_LT(replCoord->getMyLastAppliedOpTime(), prepare.getOpTime());
    held.release.set();
    waitForPublication(commit);
    finishApplier();
    assertCollectionContainsExactly(
        kNss, {BSON("_id" << heldId), BSON("_id" << freeId), BSON("_id" << laterId)});
    assertPublished(commit);
}

TEST_F(PipelinedOplogApplierRunTest, SplitPreparesOnDifferentSessionsCanOverlap) {
    auto uuid = createTxnCollections();
    auto firstSession = makeSessionInfo(1);
    auto secondSession = makeSessionInfo(1);
    const auto firstId = idRoutedTo(0);
    const auto secondId = idRoutedTo(1, firstId + 1);
    auto& first = watchWriteOf(firstId, true);
    auto& second = watchWriteOf(secondId, false);
    auto firstPrepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, firstId)}, firstSession, OpTime(), ApplyOpsType::kPrepare);
    auto secondPrepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, secondId)}, secondSession, OpTime(), ApplyOpsType::kPrepare);
    auto firstCommit = commitPreparedTxnOp(firstSession, firstPrepare.getOpTime());
    auto secondCommit = commitPreparedTxnOp(secondSession, secondPrepare.getOpTime());
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    auto* manager = replCoord->getSplitPrepareSessionManager();

    pushToBuffer({firstPrepare});
    startApplier();
    waitForGate(first);
    pushToBuffer({secondPrepare});
    waitForGate(second);
    ASSERT_TRUE(manager->isSessionSplit(*firstSession.getSessionId(), 1));
    ASSERT_TRUE(manager->isSessionSplit(*secondSession.getSessionId(), 1));
    ASSERT_LT(replCoord->getMyLastAppliedOpTime(), firstPrepare.getOpTime());
    first.release.set();
    pushToBuffer({firstCommit, secondCommit});
    waitForPublication(secondCommit);
    finishApplier();
    ASSERT_FALSE(manager->isSessionSplit(*firstSession.getSessionId(), 1));
    ASSERT_FALSE(manager->isSessionSplit(*secondSession.getSessionId(), 1));
    assertCollectionContainsExactly(kNss, {BSON("_id" << firstId), BSON("_id" << secondId)});
    assertTxnTable(firstSession, firstCommit, DurableTxnStateEnum::kCommitted);
    assertTxnTable(secondSession, secondCommit, DurableTxnStateEnum::kCommitted);
    assertPublished(secondCommit);
}

TEST_F(PipelinedOplogApplierRunTest, SplitCommitBlocksLaterWorkWhileItsSessionUpdateIsHeld) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    const auto laterId = idNotRoutedTo(txnTableWorkerFor(*sessionInfo.getSessionId()), 1);
    auto& later = watchWriteOf(laterId, false);
    Notification<void> commitUpdateReached;
    auto onUpdate = _opObserver->onUpdateFn;
    _opObserver->onUpdateFn = [&, onUpdate](OperationContext* opCtx,
                                            const OplogUpdateEntryArgs& args) {
        onUpdate(opCtx, args);
        if (args.coll->ns() == NamespaceString::kSessionTransactionsTableNamespace) {
            commitUpdateReached.set();
            _txnTableGate.release.get();
        }
    };
    ON_BLOCK_EXIT([&, onUpdate] {
        releaseGatesAndShutdownApplier();
        _opObserver->onUpdateFn = onUpdate;
    });
    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    auto laterInsert = insertOp(kNss, BSON("_id" << laterId));
    auto* replCoord = ReplicationCoordinator::get(serviceContext);
    auto* manager = replCoord->getSplitPrepareSessionManager();

    pushToBuffer({prepare});
    startApplier();
    waitForPublication(prepare);
    pushToBuffer({commit});
    ASSERT_TRUE(commitUpdateReached.waitFor(_opCtx.get(), Seconds(60)));
    pushToBuffer({laterInsert});
    ASSERT_FALSE(later.reached.waitFor(_opCtx.get(), Milliseconds(200)));
    ASSERT_EQ(replCoord->getMyLastAppliedOpTime(), prepare.getOpTime());
    ASSERT_TRUE(manager->isSessionSplit(*sessionInfo.getSessionId(), *sessionInfo.getTxnNumber()));
    releaseTxnTableWrites();
    waitForPublication(laterInsert);
    finishApplier();
    ASSERT_FALSE(manager->isSessionSplit(*sessionInfo.getSessionId(), *sessionInfo.getTxnNumber()));
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << laterId)});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(laterInsert);
}

void PipelinedOplogApplierRunTest::assertSerializedSplitResolution(bool abort) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    auto nextSessionInfo = sessionInfo;
    nextSessionInfo.setTxnNumber(2);
    const auto firstId = idRoutedTo(0);
    const auto secondId = idRoutedTo(0, firstId + 1);
    const auto firstOtherId = idRoutedTo(1, secondId + 1);
    const auto secondOtherId = idRoutedTo(1, firstOtherId + 1);
    const auto heldId = idRoutedTo(2, secondOtherId + 1);
    auto& held = watchWriteOf(heldId, true);
    auto& second = watchWriteOf(secondId, false);
    auto prepare =
        txnApplyOpsOp({innerInsertOp(kNss, uuid, firstId), innerInsertOp(kNss, uuid, firstOtherId)},
                      sessionInfo,
                      OpTime(),
                      ApplyOpsType::kPrepare);
    auto heldInsert = insertOp(kNss, BSON("_id" << heldId));
    auto resolve = abort ? abortPreparedTxnOp(sessionInfo, prepare.getOpTime())
                         : commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    auto nextPrepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, secondId), innerInsertOp(kNss, uuid, secondOtherId)},
        nextSessionInfo,
        OpTime(),
        ApplyOpsType::kPrepare);
    auto nextCommit = commitPreparedTxnOp(nextSessionInfo, nextPrepare.getOpTime());
    auto* manager = ReplicationCoordinator::get(serviceContext)->getSplitPrepareSessionManager();
    auto* pool = InternalSessionPool::get(serviceContext);
    const auto systemUid = makeSystemLogicalSessionId().getUid();
    ASSERT_EQ(pool->numSessionsForUser_forTest(systemUid), 0U);

    pushToBuffer({prepare});
    startApplier();
    waitForPublication(prepare);
    Notification<void> resolutionUpdateReached;
    auto onUpdate = _opObserver->onUpdateFn;
    _opObserver->onUpdateFn = [&, onUpdate](OperationContext* opCtx,
                                            const OplogUpdateEntryArgs& args) {
        onUpdate(opCtx, args);
        if (args.coll->ns() == NamespaceString::kSessionTransactionsTableNamespace) {
            resolutionUpdateReached.set();
            _txnTableGate.release.get();
        }
    };
    ON_BLOCK_EXIT([&, onUpdate] {
        releaseGatesAndShutdownApplier();
        _opObserver->onUpdateFn = onUpdate;
    });
    pushToBuffer({heldInsert});
    waitForGate(held);
    {
        FailPointEnableBlock drain("hangBeforePipelinedApplierDrain");
        pushToBuffer({resolve});
        drain.wait();
        ASSERT_TRUE(manager->isSessionSplit(*sessionInfo.getSessionId(), 1));
        assertTxnTable(sessionInfo, prepare, DurableTxnStateEnum::kPrepared, prepare.getOpTime());
    }
    ASSERT_FALSE(resolutionUpdateReached.waitFor(_opCtx.get(), Milliseconds(200)));
    held.release.set();
    ASSERT_TRUE(resolutionUpdateReached.waitFor(_opCtx.get(), Seconds(60)));
    waitForPublication(heldInsert);
    {
        FailPointEnableBlock publish("hangBeforePipelinedApplierPublish");
        releaseTxnTableWrites();
        publish.wait();
        pushToBuffer({nextPrepare});
        ASSERT_FALSE(second.reached.waitFor(_opCtx.get(), Milliseconds(200)));
        ASSERT_TRUE(manager->isSessionSplit(*sessionInfo.getSessionId(), 1));
        ASSERT_EQ(pool->numSessionsForUser_forTest(systemUid), 0U);
        _opObserver->onUpdateFn = onUpdate;
    }
    waitForGate(second);
    waitForPublication(nextPrepare);
    ASSERT_TRUE(manager->isSessionSplit(*nextSessionInfo.getSessionId(), 2));
    assertTxnTable(
        nextSessionInfo, nextPrepare, DurableTxnStateEnum::kPrepared, nextPrepare.getOpTime());
    // The next prepare reuses the old generation's two released sessions.
    ASSERT_EQ(pool->numSessionsForUser_forTest(systemUid), 0U);
    pushToBuffer({nextCommit});
    waitForPublication(nextCommit);
    finishApplier();
    ASSERT_FALSE(manager->isSessionSplit(*nextSessionInfo.getSessionId(), 2));
    std::vector<BSONObj> expected{
        BSON("_id" << secondId), BSON("_id" << secondOtherId), BSON("_id" << heldId)};
    if (!abort) {
        expected.push_back(BSON("_id" << firstId));
        expected.push_back(BSON("_id" << firstOtherId));
    }
    assertCollectionContainsExactly(kNss, std::move(expected));
    assertTxnTable(nextSessionInfo, nextCommit, DurableTxnStateEnum::kCommitted);
    assertPublished(nextCommit);
    ASSERT_EQ(pool->numSessionsForUser_forTest(systemUid), 2U);
}

TEST_F(PipelinedOplogApplierRunTest, SplitCommitDrainsBeforeNextPrepareOnSameSession) {
    assertSerializedSplitResolution(false);
}

TEST_F(PipelinedOplogApplierRunTest, SplitAbortDrainsBeforeNextPrepareOnSameSession) {
    assertSerializedSplitResolution(true);
}

DEATH_TEST_REGEX_F(PipelinedOplogApplierRunDeathTest,
                   FassertsWhenSplitResolutionIsInterruptedAtShutdown,
                   "13322100.*injected global shutdown") {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    pushToBuffer({prepare});
    startApplier();
    waitForPublication(prepare);
    auto onUpdate = _opObserver->onUpdateFn;
    _opObserver->onUpdateFn = [onUpdate](OperationContext* opCtx,
                                         const OplogUpdateEntryArgs& args) {
        onUpdate(opCtx, args);
        if (args.coll->ns() == NamespaceString::kSessionTransactionsTableNamespace) {
            uasserted(ErrorCodes::InterruptedAtShutdown, "injected global shutdown");
        }
    };
    ON_BLOCK_EXIT([&, onUpdate] {
        releaseGatesAndShutdownApplier();
        _opObserver->onUpdateFn = onUpdate;
    });
    pushToBuffer({commit});
    waitForPublication(commit);
    finishApplier();
}

TEST_F(PipelinedOplogApplierRunTest, StepUpDrainWaitsForSerializedSplitResolutionPublication) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    auto* mock =
        static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(serviceContext));
    auto* manager = mock->getSplitPrepareSessionManager();
    pushToBuffer({prepare});
    startApplier();
    waitForPublication(prepare);
    {
        FailPointEnableBlock publish("hangBeforePipelinedApplierPublish");
        pushToBuffer({commit});
        publish.wait();
        ASSERT_TRUE(manager->isSessionSplit(*sessionInfo.getSessionId(), 1));
        mock->setOplogSyncState(ReplicationCoordinator::OplogSyncState::ApplierDraining);
        ASSERT_FALSE(
            mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Milliseconds(500)));
    }
    ASSERT_TRUE(mock->applierDrainCompleteNotification().waitFor(_opCtx.get(), Seconds(60)));
    ASSERT_FALSE(manager->isSessionSplit(*sessionInfo.getSessionId(), 1));
    finishApplier();
    assertPublished(commit);
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
}

TEST_F(PipelinedOplogApplierRunTest, SplitPrepareStartsWhileAnEarlierWorkerIsHeld) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    const auto heldId = idRoutedTo(0);
    const auto prepareId = idRoutedTo(1, heldId + 1);
    auto& held = watchWriteOf(heldId, true);
    auto& prepared = watchWriteOf(prepareId, false);
    auto heldInsert = insertOp(kNss, BSON("_id" << heldId));
    auto prepare = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, prepareId)}, sessionInfo, OpTime(), ApplyOpsType::kPrepare);
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    pushToBuffer({heldInsert});
    startApplier();
    waitForGate(held);
    pushToBuffer({prepare});
    waitForGate(prepared);
    auto writes = writesTo(kNss);
    ASSERT_EQ(writes.size(), 2U);
    ASSERT_NE(writes[0].workerIdx, writes[1].workerIdx);
    ASSERT_LT(ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime(),
              heldInsert.getOpTime());
    held.release.set();
    pushToBuffer({commit});
    waitForPublication(commit);
    finishApplier();
    assertPublished(commit);
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId), BSON("_id" << prepareId)});
}

// A multi-entry prepare drains everything in flight: a write from an earlier batch held
// mid-application blocks the boundary batch from starting, and the boundary batch applies only
// after the held batch finishes and publishes.
TEST_F(PipelinedOplogApplierRunTest, MultiEntryPrepareDrainsInFlightWorkBeforeApplying) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);

    auto partial = txnApplyOpsOp({}, sessionInfo, OpTime(), ApplyOpsType::kPartial);
    writeToOplog(partial);
    // A data write from an earlier batch, held mid-application on its worker.
    const auto heldId = idRoutedTo(0);
    const auto prepareId = idRoutedTo(1, heldId + 1);
    auto heldInsert = insertOp(kNss, BSON("_id" << heldId));
    auto& heldGate = watchWriteOf(heldId, /*hold=*/true);
    auto& prepareGate = watchWriteOf(prepareId, /*hold=*/false);

    auto prepare = txnApplyOpsOp({innerInsertOp(kNss, uuid, prepareId)},
                                 sessionInfo,
                                 partial.getOpTime(),
                                 ApplyOpsType::kPrepare);
    auto commit = commitPreparedTxnOp(sessionInfo, prepare.getOpTime());
    pushToBuffer({heldInsert});
    startApplier();
    waitForGate(heldGate);
    ASSERT_LT(replCoord->getMyLastAppliedOpTime(), heldInsert.getOpTime());

    // While the held batch is mid-application, the boundary batch has not started: the prepare's
    // write has not been made.
    {
        FailPointEnableBlock drain("hangBeforePipelinedApplierDrain");
        pushToBuffer({prepare});
        drain.wait();
        ASSERT_FALSE(prepareGate.reached);
        ASSERT_EQ(writesTo(kNss).size(), 1U);
        ASSERT_BSONOBJ_EQ(writesTo(kNss)[0].doc, BSON("_id" << heldId));
    }

    heldGate.release.set();
    pushToBuffer({commit});
    waitForPublication(commit);
    finishApplier();

    auto writes = writesTo(kNss);
    ASSERT_EQ(writes.size(), 2U);
    ASSERT_NE(writes[0].workerIdx, writes[1].workerIdx);
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId), BSON("_id" << prepareId)});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(commit);
}

// A retryable write followed by a transaction on the same session: the transaction's session
// updates replace the retryable write's, leaving the record committed at the transaction's
// terminal optime rather than stalled at the retryable write's.
TEST_F(PipelinedOplogApplierRunTest, UpdatesTheTxnTableForARetryableWriteFollowedByATransaction) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(3);

    auto retryable = retryableWriteOp({innerInsertOp(kNss, uuid, 1)}, sessionInfo);
    sessionInfo.setTxnNumber(4);
    auto partial = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 2)}, sessionInfo, OpTime(), ApplyOpsType::kPartial);
    auto terminal = txnApplyOpsOp({}, sessionInfo, partial.getOpTime(), ApplyOpsType::kTerminal);
    writeToOplog(partial);

    applyThroughBuffer({retryable, partial, terminal});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 1), BSON("_id" << 2)});
    assertTxnTable(sessionInfo, terminal, DurableTxnStateEnum::kCommitted);
    assertPublished(terminal);
}

// A batch publishes only once its derived config.transactions session update is applied: the
// retryable write's data lands on another worker and finishes first, but lastApplied must not
// advance past the write while its session update is still outstanding.
TEST_F(PipelinedOplogApplierRunTest, PublishesABatchOnlyAfterItsDerivedSessionUpdateIsApplied) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);

    // A data _id whose worker is not the one owning this session's record.
    auto dataId = idNotRoutedTo(txnTableWorkerFor(*sessionInfo.getSessionId()));
    auto& dataGate = watchWriteOf(dataId, false /* hold */);

    auto retryable = retryableWriteOp({innerInsertOp(kNss, uuid, dataId)}, sessionInfo);

    holdTxnTableWrites();
    pushToBuffer({retryable});
    startApplier();
    waitForGate(_txnTableGate);
    waitForGate(dataGate);

    // The data write has been made, but the batch cannot publish without its session update.
    ASSERT_EQ(writesTo(kNss).size(), 1U);
    ASSERT_LT(replCoord->getMyLastAppliedOpTime(), retryable.getOpTime());

    releaseTxnTableWrites();
    finishApplier();

    assertCollectionContainsExactly(kNss, {BSON("_id" << dataId)});
    assertTxnTable(sessionInfo, retryable);
    assertPublished(retryable);
}

// Session updates for one session apply in oplog order: every derived config.transactions update
// routes to the same worker by hash of the session id, and that worker drains its queue in FIFO
// order. Holding the first update mid-write proves the second cannot overtake it, since each
// batch flushes its own update (one entry per batch).
TEST_F(PipelinedOplogApplierRunTest, AppliesSessionUpdatesForOneSessionInOplogOrder) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(5);
    auto* replCoord = ReplicationCoordinator::get(serviceContext);

    // Split the two retryable writes into their own batches, so each flushes its own session
    // update rather than coalescing the session's updates into one. Put the data writes on
    // workers other than the one owning this session's record, since the held session update
    // would otherwise hold its own batch's data write behind it.
    setServerParameter("replBatchLimitOperations", 1);
    const auto sessionWorker = txnTableWorkerFor(*sessionInfo.getSessionId());
    const auto dataId0 = idNotRoutedTo(sessionWorker);
    const auto dataId1 = idNotRoutedTo(sessionWorker, dataId0 + 1);

    auto retryable1 = retryableWriteOp({innerInsertOp(kNss, uuid, dataId0)}, sessionInfo);
    sessionInfo.setTxnNumber(6);
    auto retryable2 = retryableWriteOp({innerInsertOp(kNss, uuid, dataId1)}, sessionInfo);
    auto& dataGate0 = watchWriteOf(dataId0, false /* hold */);
    auto& dataGate1 = watchWriteOf(dataId1, false /* hold */);

    // Hold the first session update to open a window to allow the second to overtake it
    // on the worker (this shouldn't happen).
    holdTxnTableWrites();
    pushToBuffer({retryable1, retryable2});
    startApplier();
    waitForGate(_txnTableGate);
    waitForGate(dataGate0);
    waitForGate(dataGate1);

    // Both data writes are applied, but neither batch can publish past the held session update.
    ASSERT_EQ(writesTo(kNss).size(), 2U);
    ASSERT_LT(replCoord->getMyLastAppliedOpTime(), retryable2.getOpTime());

    releaseTxnTableWrites();
    finishApplier();

    assertCollectionContainsExactly(kNss, {BSON("_id" << dataId0), BSON("_id" << dataId1)});
    // Both session updates were applied by one worker, in oplog order by transaction number.
    auto updates = writesTo(NamespaceString::kSessionTransactionsTableNamespace);
    ASSERT_EQ(updates.size(), 2U);
    ASSERT_EQ(updates[0].workerIdx, updates[1].workerIdx);
    ASSERT_EQ(updates[0].doc["txnNum"].safeNumberLong(), 5);
    ASSERT_EQ(updates[1].doc["txnNum"].safeNumberLong(), 6);
    assertTxnTable(sessionInfo, retryable2);
    assertPublished(retryable2);
}

// An unprepared transaction committing no operations: the terminal entry still derives the
// session update and publishes, with no data writes in the batch.
TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesAnEmptyUnpreparedTransactionCommit) {
    createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto commit = singleEntryTxnCommitOp({}, sessionInfo);
    applyThroughBuffer({commit});

    assertCollectionContainsExactly(kNss, {});
    assertTxnTable(sessionInfo, commit, DurableTxnStateEnum::kCommitted);
    assertPublished(commit);
}

// A transaction with a DDL command takes the drain-dispatch-drain path.
TEST_F(PipelinedOplogApplierRunTest, SerializesTheBatchOfATransactionContainingADDLCommand) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    // Hold a pipelined insert that precedes the transaction, and hold the create inside it.
    auto& held = watchWriteOf(10, true /* hold */);
    const int kCreateGateId = -1;
    auto& createGate = watchWriteOf(kCreateGateId, true /* hold */);
    _opObserver->onCreateCollectionFn =
        [&](auto*, const auto&, const auto&, const auto&, const auto&, auto) {
            createGate.reached.set();
            createGate.release.get();
        };
    // Gate (no hold) to learn when the batch following the transaction is applied.
    auto& insGate = watchWriteOf(100, false /* hold */);

    // The transaction inserts into kNss and creates kOtherNss. Entries are built in oplog order:
    // the held pipelined insert precedes the transaction, which precedes the following batch.
    auto heldIns = insertOp(kNss, BSON("_id" << 10));
    auto commitWithDdl = singleEntryTxnCommitOp(
        {innerInsertOp(kNss, uuid, 0), innerCreateOp(kOtherNss, UUID::gen())}, sessionInfo);
    auto ins100 = insertOp(kOtherNss, BSON("_id" << 100));
    auto ins101 = insertOp(kOtherNss, BSON("_id" << 101));

    pushToBuffer({heldIns});
    startApplier();
    waitForGate(held);

    // The transaction's batch is serialized behind the held pipelined batch, so the DDL inside
    // it must not run while the insert is still in flight.
    pushToBuffer({commitWithDdl, ins100, ins101});
    ASSERT_FALSE(createGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));
    ASSERT_FALSE(collectionExists(_opCtx.get(), kOtherNss));

    // Releasing the insert lets the pipeline drain; the transaction's batch dispatches and a
    // worker reaches the create, which is held inside the observer.
    held.release.set();
    waitForGate(createGate);

    // The batch following the transaction must not apply until the transaction's batch has
    // applied and published.
    ASSERT_FALSE(insGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));
    ASSERT_TRUE(writesTo(kOtherNss).empty());

    createGate.release.set();
    finishApplier();

    ASSERT_TRUE(collectionExists(_opCtx.get(), kOtherNss));
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 10)});
    assertCollectionContainsExactly(kOtherNss, {BSON("_id" << 100), BSON("_id" << 101)});
    assertTxnTable(sessionInfo, commitWithDdl, DurableTxnStateEnum::kCommitted);
    assertPublished(ins101);
}

// The terminal entry of a transaction oplog chain applies serialized, with the same
// drain-dispatch-drain barrier: a held pipelined batch blocks the terminal's dispatch, and the
// batch after the terminal waits for the reassembled chain to apply and publish. The chain's
// partial entries pipeline: they apply no data and only advance the session record.
TEST_F(PipelinedOplogApplierRunTest, SerializesTheTerminalBatchOfATransactionOplogChain) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto partial1 = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 0)}, sessionInfo, OpTime(), ApplyOpsType::kPartial);
    auto partial2 = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 1)}, sessionInfo, partial1.getOpTime(), ApplyOpsType::kPartial);

    // The partial entries apply no data and leave the session record in-progress. They share a
    // pipelined batch with a CRUD neighbor, which applies alongside them.
    auto neighbor = insertOp(kNss, BSON("_id" << 3));
    applyThroughBuffer({partial1, partial2, neighbor});
    assertCollectionContainsExactly(kNss, {BSON("_id" << 3)});
    assertTxnTable(sessionInfo, partial1, DurableTxnStateEnum::kInProgress, partial1.getOpTime());
    assertPublished(neighbor);

    // The pipelined applier does not itself persist fetched entries, so simulate the fetch path's
    // oplog writes here: the terminal's chain walk re-reads the partials from the local oplog.
    writeToOplog(partial1);
    writeToOplog(partial2);

    // Hold a pipelined insert preceding the terminal, and the terminal's own inner insert.
    auto& held = watchWriteOf(10, true /* hold */);
    auto& chainDataGate = watchWriteOf(2, true /* hold */);
    auto& insGate = watchWriteOf(100, false /* hold */);

    // Built in oplog order: the held pipelined insert precedes the terminal, which precedes the
    // following batch.
    auto heldIns = insertOp(kNss, BSON("_id" << 10));
    auto terminal = txnApplyOpsOp(
        {innerInsertOp(kNss, uuid, 2)}, sessionInfo, partial2.getOpTime(), ApplyOpsType::kTerminal);
    auto ins100 = insertOp(kNss, BSON("_id" << 100));
    auto ins101 = insertOp(kNss, BSON("_id" << 101));

    pushToBuffer({heldIns});
    startApplier();
    waitForGate(held);

    // The terminal's batch is serialized behind the held pipelined batch, so none of the chain's
    // data may apply yet.
    pushToBuffer({terminal, ins100, ins101});
    ASSERT_FALSE(chainDataGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));

    // Releasing the insert lets the pipeline drain; the terminal's batch dispatches, reassembles
    // the chain from the oplog, and a worker is held on the terminal's own insert.
    held.release.set();
    waitForGate(chainDataGate);

    // The batch after the terminal must not apply until the reassembled chain has applied and
    // published.
    ASSERT_FALSE(insGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));

    chainDataGate.release.set();
    finishApplier();

    assertCollectionContainsExactly(kNss,
                                    {BSON("_id" << 0),
                                     BSON("_id" << 1),
                                     BSON("_id" << 2),
                                     BSON("_id" << 3),
                                     BSON("_id" << 10),
                                     BSON("_id" << 100),
                                     BSON("_id" << 101)});
    assertTxnTable(sessionInfo, terminal, DurableTxnStateEnum::kCommitted);
    assertPublished(ins101);
}

// A retryable write whose single atomically-applied applyOps entry packs multiple operations:
// the inner ops expand and route to different workers by hash, and the batch publishes once they
// and the derived session update have all applied.
TEST_F(PipelinedOplogApplierRunTest, AppliesAndPublishesAMultiOperationRetryableWriteBatch) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    // Inner ops deliberately routed to two different workers.
    const auto idA = idRoutedTo(0);
    const auto idB = idRoutedTo(1);
    auto retryable = retryableWriteOp(
        {innerInsertOp(kNss, uuid, idA), innerInsertOp(kNss, uuid, idB)}, sessionInfo);

    applyThroughBuffer({retryable});

    // Both inner ops applied, each by its own worker.
    auto writes = writesTo(kNss);
    ASSERT_EQ(writes.size(), 2U);
    ASSERT_NE(writes[0].workerIdx, writes[1].workerIdx);
    assertCollectionContainsExactly(kNss, {BSON("_id" << idA), BSON("_id" << idB)});
    assertTxnTable(sessionInfo, retryable);
    assertPublished(retryable);
}

// A multi-statement retryable write logged directly: one oplog entry per statement, chained by
// prevWriteOpTimeInTransaction. The applier does not consume that chain - each entry is a plain
// CRUD op routed by hash - and the statements' session updates coalesce into a single
// config.transactions update at the last statement's optime.
TEST_F(PipelinedOplogApplierRunTest,
       AppliesAndPublishesAMultiStatementDirectlyLoggedRetryableWrite) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);
    const auto lsid = *sessionInfo.getSessionId();
    const auto txnNumber = *sessionInfo.getTxnNumber();

    // Three statements with distinct stmtIds; every entry after the first carries the previous
    // statement's optime.
    auto stmt0 = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        nextOpTime(), kNss, uuid, BSON("_id" << 0), lsid, txnNumber, {0}, OpTime());
    auto stmt1 = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        nextOpTime(), kNss, uuid, BSON("_id" << 1), lsid, txnNumber, {1}, stmt0.getOpTime());
    auto stmt2 = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        nextOpTime(), kNss, uuid, BSON("_id" << 2), lsid, txnNumber, {2}, stmt1.getOpTime());

    applyThroughBuffer({stmt0, stmt1, stmt2});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)});
    // The three statements coalesce into one session update, at the LAST statement's optime.
    ASSERT_EQ(writesTo(NamespaceString::kSessionTransactionsTableNamespace).size(), 1U);
    assertTxnTable(sessionInfo, stmt2);
    assertPublished(stmt2);
}

// A retryable write split across multiple applyOps entries that apply separately (the
// batched-writes format): each entry stands alone - the prevOpTime chain between entries is not
// walked - so the entries pipeline like any other CRUD. The inner ops carry their own stmtIds,
// and the entries' session updates coalesce to the last entry.
TEST_F(PipelinedOplogApplierRunTest,
       AppliesAndPublishesARetryableWriteSplitAcrossSeparatelyAppliedEntries) {
    auto uuid = createTxnCollections();
    auto sessionInfo = makeSessionInfo(1);

    auto entry1 = separatelyAppliedRetryableOp(
        {innerInsertOpWithStmtId(kNss, uuid, 0, 0), innerInsertOpWithStmtId(kNss, uuid, 1, 1)},
        sessionInfo,
        OpTime() /* prevOpTime: null on the batch's first entry */);
    auto entry2 = separatelyAppliedRetryableOp(
        {innerInsertOpWithStmtId(kNss, uuid, 2, 2)}, sessionInfo, entry1.getOpTime());

    applyThroughBuffer({entry1, entry2});

    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)});
    ASSERT_EQ(writesTo(NamespaceString::kSessionTransactionsTableNamespace).size(), 1U);
    assertTxnTable(sessionInfo, entry2);
    assertPublished(entry2);
}

TEST_F(PipelinedWorkItemTest, OpsAppliedByWorkersCounterIncrementsPerAppliedOp) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t poaBefore =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsAppliedByWorkers);
    const int64_t classicBefore = getReplApplyOpsCount();

    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto options = secondaryOptions();

    // Two work items totaling 5 ops. The counter should grow by exactly 5 on the happy path.
    WorkerMultikeyPathInfo firstMultikey;
    ASSERT_OK(applyWorkItem(_opCtx.get(),
                            options,
                            makeItem({insertOp(kNss, BSON("_id" << 0)),
                                      insertOp(kNss, BSON("_id" << 1)),
                                      updateOp(kNss, BSON("_id" << 0), BSON("a" << 1))})
                                .item,
                            &firstMultikey));
    WorkerMultikeyPathInfo secondMultikey;
    ASSERT_OK(applyWorkItem(
        _opCtx.get(),
        options,
        makeItem({insertOp(kNss, BSON("_id" << 2)), deleteOp(kNss, BSON("_id" << 1))}).item,
        &secondMultikey));

    const int64_t poaAfter =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsAppliedByWorkers);
    const int64_t classicAfter = getReplApplyOpsCount();
    ASSERT_EQ(poaAfter - poaBefore, 5);
    ASSERT_EQ(classicAfter - classicBefore, 5);
}

TEST_F(PipelinedOplogApplierRunTest, OpsDispatchedCounterCountsEveryOpInEveryBatch) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);

    createCollectionWithUuid(_opCtx.get(), kNss);
    // Small batches so the loop pulls and dispatches several of them.
    setServerParameter("replBatchLimitOperations", 8);

    constexpr int kNumOps = 25;
    std::vector<OplogEntry> ops;
    ops.reserve(kNumOps);
    for (int i = 0; i < kNumOps; ++i) {
        ops.push_back(insertOp(kNss, BSON("_id" << i)));
    }
    applyThroughBuffer(ops);

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);
    ASSERT_EQ(after - before, kNumOps);
}

TEST_F(PipelinedOplogApplierRunTest, OpsDispatchedCounterCountsInnerOpsOfApplyOps) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);

    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);

    // Two applyOps entries (one holding 3 inner ops, another holding 4), plus one plain insert:
    // 3 + 4 + 1 = 8
    applyThroughBuffer({
        applyOpsInsertingOp(kNss, uuid, {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)}),
        applyOpsInsertingOp(
            kNss, uuid, {BSON("_id" << 3), BSON("_id" << 4), BSON("_id" << 5), BSON("_id" << 6)}),
        insertOp(kNss, BSON("_id" << 7)),
    });

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);
    ASSERT_EQ(after - before, 8);
}

// The opsDispatched counter counts the single-key ops that a packed container op expands to,
// not the packed op itself.
TEST_F(PipelinedOplogApplierRunTest, OpsDispatchedCounterCountsExpandedContainerOps) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);

    auto ident = createBytesContainer();
    auto value = BSONBinData("V", 1, BinDataGeneral);

    // A packed insert of 3 keys and a single-key delete:
    // 3 + 1 = 4 single-key ops enqueued.
    applyThroughBuffer(
        {containerOp(
             ident, OpTypeEnum::kContainerInsert, packedInsertOf({"K1", "K2", "K3"}, value)),
         containerOp(ident, OpTypeEnum::kContainerDelete, BSON("k" << bytesKey("K2")))});

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);
    ASSERT_EQ(after - before, 4);
}

// A packed container op nested inside an applyOps entry is expanded to its single-key ops before
// routing; the opsDispatched counter must count the fully-expanded ops, not the applyOps entry or
// the packed container op that lives inside it.
TEST_F(PipelinedOplogApplierRunTest, OpsDispatchedCounterCountsExpandedContainerOpsInsideApplyOps) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);

    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    auto ident = createBytesContainer();
    auto value = BSONBinData("V", 1, BinDataGeneral);

    // The applyOps holds one plain insert plus a packed container insert of 3 keys, which expands
    // to 4 dispatched ops.
    applyThroughBuffer({applyOpsOp(
        {MutableOplogEntry::makeInsertOperation(kNss, uuid, BSON("_id" << 0), BSON("_id" << 0)),
         containerReplOp(
             ident, OpTypeEnum::kContainerInsert, packedInsertOf({"K1", "K2", "K3"}, value))})});

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);
    ASSERT_EQ(after - before, 4);
}

// A packed container op that expands to zero single-key ops (an empty key list) does not contribute
// to the opsDispatched counter.
TEST_F(PipelinedOplogApplierRunTest, OpsDispatchedCounterIgnoresEmptyPackedContainerOp) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);

    auto ident = createBytesContainer();
    auto value = BSONBinData("V", 1, BinDataGeneral);

    applyThroughBuffer(
        {containerOp(ident, OpTypeEnum::kContainerInsert, packedInsertOf({}, value))});

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsDispatched);
    ASSERT_EQ(after - before, 0);
}

// Checks that an applyOps batch counts its own op and its derived ops once each against the cap.
TEST_F(PipelinedOplogApplierRunTest, InflightOpCapCountsExpandedApplyOpsOnce) {
    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 1);
    // The applyOps entry and its five inner inserts leave room for one more op.
    setServerParameter("pipelinedApplierMaxInflightOps", 7LL);

    // Route the five inner inserts to worker 1. Holding the first one keeps the applyOps batch
    // in flight, so its ops stay counted against the cap.
    std::vector<BSONObj> innerDocs;
    int nextId = 0;
    while (innerDocs.size() < 5) {
        nextId = idRoutedTo(1, nextId);
        innerDocs.push_back(BSON("_id" << nextId));
        ++nextId;
    }
    const int heldId = innerDocs.front()["_id"].Int();
    // Route the admitted insert to worker 2 and the blocked insert to worker 3.
    const int admittedId = idRoutedTo(2, nextId);
    const int blockedId = idRoutedTo(3, admittedId + 1);

    auto expandedOp = applyOpsInsertingOp(kNss, uuid, innerDocs);
    auto admittedOp = insertOp(kNss, BSON("_id" << admittedId));
    auto blockedOp = insertOp(kNss, BSON("_id" << blockedId));
    auto& heldGate = watchWriteOf(heldId, /*hold=*/true);
    auto& admittedGate = watchWriteOf(admittedId, /*hold=*/false);
    auto& blockedGate = watchWriteOf(blockedId, /*hold=*/false);
    pushToBuffer({expandedOp, admittedOp, blockedOp});
    startApplier();
    waitForGate(heldGate);

    // The applyOps batch contributes six ops, so the admitted insert fills the cap at seven.
    ASSERT_TRUE(admittedGate.reached.waitFor(_opCtx.get(), Seconds(10)));
    // The count is now at the cap, so the blocked insert doesn't dispatch yet.
    ASSERT_FALSE(blockedGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));

    // Raising the cap to eight lets the blocked insert through.
    pipelinedApplierMaxInflightOps.store(8);
    ASSERT_TRUE(blockedGate.reached.waitFor(_opCtx.get(), Seconds(10)));
    // Release the held worker so the front batch completes and the applier can finish.
    heldGate.release.set();
    finishApplier();
    assertPublished(blockedOp);
}

// A zero-work batch still holds memory until it is popped, so behind a held front batch it must
// count toward both the op cap and the byte cap.
TEST_F(PipelinedOplogApplierRunTest, InflightCapCountsZeroWorkBatchBehindHeldFrontBatch) {
    createCollectionWithUuid(_opCtx.get(), kNss);
    // One op per batch, so each op is its own batch.
    setServerParameter("replBatchLimitOperations", 1);
    // Set once here so the guards restore the defaults at teardown. The loop below changes the
    // values directly.
    setServerParameter("pipelinedApplierMaxInflightOps", 256LL);
    setServerParameter("pipelinedApplierMaxInflightBytes", 1LL << 30);

    // Each pass is {maxOps, extraBytes}. The byte cap includes the held op and zero-work batch.
    // The first pass tests the op cap, so its byte cap is left effectively unlimited.
    int startFrom = 0;
    for (const auto& [maxOps, extraBytes] :
         {std::pair<long long, long long>{2, 1LL << 30}, std::pair<long long, long long>{256, 0}}) {
        // Gates are keyed by _id and can't be reused across passes, so route fresh ids each time.
        // The held op goes to worker 0. The free op goes to worker 2 so it doesn't share a worker
        // with the held op.
        const int heldId = idRoutedTo(0, startFrom);
        const int freeId = idRoutedTo(2, heldId + 1);
        startFrom = freeId + 1;

        auto heldOp = insertOp(kNss, BSON("_id" << heldId));
        // A packed container insert with no keys dispatches no work to any worker.
        auto zeroWorkOp = containerOp(createBytesContainer(),
                                      OpTypeEnum::kContainerInsert,
                                      packedInsertOf({}, BSONBinData("V", 1, BinDataGeneral)));
        pipelinedApplierMaxInflightOps.store(maxOps);
        pipelinedApplierMaxInflightBytes.store(static_cast<long long>(heldOp.getRawObjSizeBytes()) +
                                               zeroWorkOp.getRawObjSizeBytes() + extraBytes);
        auto freeOp = insertOp(kNss, BSON("_id" << freeId));
        // Hold the worker running the held op, so the front batch stays in flight. Mark the free
        // op's gate without holding it, so the test can see when it is dispatched.
        auto& heldGate = watchWriteOf(heldId, /*hold=*/true);
        auto& freeGate = watchWriteOf(freeId, /*hold=*/false);
        pushToBuffer({heldOp, zeroWorkOp, freeOp});
        startApplier();
        waitForGate(heldGate);

        // The held op and zero-work batch fill the cap, so the dispatcher
        // must not send the free op yet.
        ASSERT_FALSE(freeGate.reached.waitFor(_opCtx.get(), Milliseconds(500)));
        // Releasing the held worker completes the front batch. That pops it and frees capacity,
        // so the free op can dispatch.
        heldGate.release.set();
        waitForGate(freeGate);
        finishApplier();
        assertPublished(freeOp);
    }
}

TEST_F(PipelinedOplogApplierRunTest, LastAppliedAdvancementsCounterCountsPublishedBatches) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before = capturer.readInt64Counter(
        otel::metrics::MetricNames::kPipelinedApplyLastAppliedAdvancements);

    createCollectionWithUuid(_opCtx.get(), kNss);
    // 25 single-op entries with a batch limit of 8 are published as four batches: 8, 8, 8, 1.
    setServerParameter("replBatchLimitOperations", 8);

    constexpr int kNumOps = 25;
    std::vector<OplogEntry> ops;
    ops.reserve(kNumOps);
    for (int i = 0; i < kNumOps; ++i) {
        ops.push_back(insertOp(kNss, BSON("_id" << i)));
    }
    applyThroughBuffer(ops);

    const int64_t after = capturer.readInt64Counter(
        otel::metrics::MetricNames::kPipelinedApplyLastAppliedAdvancements);
    ASSERT_EQ(after - before, 4);
}

TEST_F(PipelinedOplogApplierRunTest, BatchPublishMicrosHistogramRecordsEachPublishedBatch) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;

    createCollectionWithUuid(_opCtx.get(), kNss);
    auto& gate = watchWriteOf(0, /*hold=*/true);
    pushToBuffer({insertOp(kNss, BSON("_id" << 0))});
    startApplier();
    waitForGate(gate);
    // The batch was constructed before the gate was reached, so it is in flight for at least this
    // long before it is popped and its publish delta is recorded.
    constexpr auto kHoldMillis = Milliseconds(100);
    sleepFor(kHoldMillis);
    gate.release.set();
    finishApplier();

    const auto histogram =
        capturer.readInt64Histogram(otel::metrics::MetricNames::kPipelinedApplyBatchPublishMicros);
    ASSERT_EQ(histogram.count, 1U);
    ASSERT_GTE(histogram.sum, durationCount<Microseconds>(kHoldMillis));
}

TEST_F(PipelinedOplogApplierRunTest, ParallelOpUpdatesEachParallelPipelineTimer) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    const std::vector<otel::metrics::MetricName> timers = {
        otel::metrics::MetricNames::kPipelinedApplyBatcherWaitMicros,
        otel::metrics::MetricNames::kPipelinedApplyDispatchMicros,
        otel::metrics::MetricNames::kPipelinedApplyWorkerApplyMicros,
        otel::metrics::MetricNames::kPipelinedApplyAdvancerPublishMicros,
        otel::metrics::MetricNames::kPipelinedApplyAdvancerMultikeyMicros,
    };
    otel::metrics::OtelMetricsCapturer capturer;
    std::vector<int64_t> before;
    for (const auto& timer : timers) {
        before.push_back(capturer.readInt64Counter(timer));
    }

    createCollectionWithIndex(_opCtx.get(), kNss, BSON("a" << 1));
    applyThroughBuffer({insertOp(kNss, BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2)))});
    assertIndexMultikey(_opCtx.get(), kNss, "idx", true, MultikeyPaths({{0U}}));

    for (size_t i = 0; i < timers.size(); ++i) {
        const auto delta = capturer.readInt64Counter(timers[i]) - before[i];
        if (timers[i].getName() ==
            otel::metrics::MetricNames::kPipelinedApplyBatcherWaitMicros.getName()) {
            EXPECT_GE(delta, 0) << timers[i].getName();
        } else {
            EXPECT_GT(delta, 0) << timers[i].getName();
        }
    }
}

// A serialized batch drains before and after it is applied, so the serialized and drain timers
// must both advance.
TEST_F(PipelinedOplogApplierRunTest, SerializedOpUpdatesSerializedApplyAndDrainTimers) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t serializedBefore =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplySerializedApplyMicros);
    const int64_t drainBefore =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyDrainMicros);

    auto createOp = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kNss);
    applyThroughBuffer({createOp});

    const int64_t serializedAfter =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplySerializedApplyMicros);
    const int64_t drainAfter =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyDrainMicros);
    ASSERT_GT(serializedAfter - serializedBefore, 0);
    ASSERT_GT(drainAfter - drainBefore, 0);
}

TEST_F(PipelinedOplogApplierRunTest, AdvancerWaitWhileBatchInFlightUpdatesPublishWaitTimer) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyPublishWaitMicros);

    createCollectionWithUuid(_opCtx.get(), kNss);
    auto& gate = watchWriteOf(0, /*hold=*/true);
    pushToBuffer({insertOp(kNss, BSON("_id" << 0))});
    startApplier();
    waitForGate(gate);

    const auto deadline = Date_t::now() + Seconds(60);
    const auto minWaitMicros = Microseconds(Milliseconds(100)).count();
    while (capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyPublishWaitMicros) -
               before <=
           minWaitMicros) {
        ASSERT_LT(Date_t::now(), deadline);
        sleepFor(Milliseconds(10));
    }

    gate.release.set();
    finishApplier();
}

TEST_F(PipelinedOplogApplierRunTest, BackpressureUpdatesBackpressureMicrosTimer) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    setServerParameter("pipelinedApplierMaxInflightOps", 1LL);
    setServerParameter("replBatchLimitOperations", 1);
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyBackpressureMicros);

    createCollectionWithUuid(_opCtx.get(), kNss);
    auto& gate = watchWriteOf(0, /*hold=*/true);
    pushToBuffer({insertOp(kNss, BSON("_id" << 0))});
    startApplier();
    waitForGate(gate);

    // The first batch reaches the limit, so the second batch waits before dispatch.
    {
        FailPointEnableBlock beforeCapacityWait("hangBeforePipelinedApplierCapacityWait");
        pushToBuffer({insertOp(kNss, BSON("_id" << 1))});
        waitForCapacityFailPoint(beforeCapacityWait);
        sleepFor(Milliseconds(2));
    }
    gate.release.set();
    finishApplier();

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyBackpressureMicros);
    ASSERT_GT(after - before, 0);
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0), BSON("_id" << 1)});
}

TEST_F(PipelinedOplogApplierRunTest, ShutdownWhileAtOpCapacityStillAppliesBufferedWork) {
    setServerParameter("pipelinedApplierMaxInflightOps", 1LL);
    setServerParameter("replBatchLimitOperations", 1);
    createCollectionWithUuid(_opCtx.get(), kNss);
    const auto heldId = idRoutedTo(0);
    const auto nextId = idRoutedTo(1);
    auto& held = watchWriteOf(heldId, /*hold=*/true);
    auto& next = watchWriteOf(nextId, /*hold=*/false);
    pushToBuffer({insertOp(kNss, BSON("_id" << heldId))});
    startApplier();
    waitForGate(held);
    {
        FailPointEnableBlock capacityWait("hangBeforePipelinedApplierCapacityWait");
        pushToBuffer({insertOp(kNss, BSON("_id" << nextId))});
        waitForCapacityFailPoint(capacityWait);
        shutdownApplier();
        ASSERT_FALSE(next.reached);
    }
    held.release.set();
    finishApplier();
    ASSERT_TRUE(next.reached);
    assertCollectionContainsExactly(kNss, {BSON("_id" << heldId), BSON("_id" << nextId)});
}

TEST_F(PipelinedOplogApplierRunTest, OversizedBatchBlocksSerializedDispatchUntilCapacityClears) {
    setServerParameter("pipelinedApplierMaxInflightBytes", 1);
    setServerParameter("replBatchLimitOperations", 1);
    createCollectionWithUuid(_opCtx.get(), kNss);
    auto& held = watchWriteOf(0, /*hold=*/true);
    const auto first = insertOp(kNss, BSON("_id" << 0));
    const auto serialized = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), kOtherNss);
    pushToBuffer({first});
    startApplier();
    waitForGate(held);
    {
        FailPointEnableBlock capacityWait("hangBeforePipelinedApplierCapacityWait");
        pushToBuffer({serialized});
        waitForCapacityFailPoint(capacityWait);
    }
    held.release.set();
    finishApplier();
    ASSERT_EQ(ReplicationCoordinator::get(serviceContext)->getMyLastAppliedOpTime(),
              serialized.getOpTime());
    assertCollectionContainsExactly(kNss, {BSON("_id" << 0)});
}

TEST_F(PipelinedOplogApplierRunTest, OpsReceivedCounterCountsEveryOpInEveryBatch) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsReceived);

    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 8);

    std::vector<OplogEntry> ops;
    for (int i = 0; i < 25; ++i) {
        ops.push_back(insertOp(kNss, BSON("_id" << i)));
    }
    applyThroughBuffer(ops);

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsReceived);
    ASSERT_EQ(after - before, 25);
}

TEST_F(PipelinedOplogApplierRunTest, OpsReceivedCounterCountsApplyOpsEntryAsOneOp) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsReceived);

    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    applyThroughBuffer({applyOpsInsertingOp(kNss, uuid, {BSON("_id" << 0), BSON("_id" << 1)})});

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyOpsReceived);
    ASSERT_EQ(after - before, 1);
}

TEST_F(PipelinedOplogApplierRunTest, ReceivedBytesAppliedOnlyAdvancesOnPublish) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const auto readReceivedBytes = [&] {
        return capturer.readInt64Counter(
            otel::metrics::MetricNames::kPipelinedApplyReceivedBytesApplied);
    };
    const int64_t before = readReceivedBytes();

    createCollectionWithUuid(_opCtx.get(), kNss);
    auto op = insertOp(kNss, BSON("_id" << 0));
    {
        FailPointEnableBlock publishing("hangBeforePipelinedApplierPublish");
        pushToBuffer({op});
        startApplier();
        publishing.wait();
        ASSERT_EQ(readReceivedBytes(), before);
    }
    finishApplier();
    assertPublished(op);
    ASSERT_EQ(readReceivedBytes() - before, static_cast<int64_t>(op.getRawObjSizeBytes()));
}

TEST_F(PipelinedOplogApplierRunTest, ReceivedBytesAppliedCountsEveryOpInEveryBatch) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyReceivedBytesApplied);

    createCollectionWithUuid(_opCtx.get(), kNss);
    setServerParameter("replBatchLimitOperations", 8);

    std::vector<OplogEntry> ops;
    int64_t expectedBytes = 0;
    for (int i = 0; i < 25; ++i) {
        auto op = insertOp(kNss, BSON("_id" << i));
        expectedBytes += op.getRawObjSizeBytes();
        ops.push_back(std::move(op));
    }
    applyThroughBuffer(ops);

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyReceivedBytesApplied);
    ASSERT_EQ(after - before, expectedBytes);
}

TEST_F(PipelinedOplogApplierRunTest, ReceivedBytesAppliedCountsApplyOpsEntryNotItsInnerOps) {
    if (!otel::metrics::OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    otel::metrics::OtelMetricsCapturer capturer;
    const int64_t before =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyReceivedBytesApplied);

    auto uuid = createCollectionWithUuid(_opCtx.get(), kNss);
    auto applyOps = applyOpsInsertingOp(kNss, uuid, {BSON("_id" << 0), BSON("_id" << 1)});
    applyThroughBuffer({applyOps});

    const int64_t after =
        capturer.readInt64Counter(otel::metrics::MetricNames::kPipelinedApplyReceivedBytesApplied);
    ASSERT_EQ(after - before, applyOps.getRawObjSizeBytes());
}

}  // namespace
}  // namespace mongo::repl
